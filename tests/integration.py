#!/usr/bin/env python3
"""Integration tests: real server process, real TCP sockets.

Stdlib only (socket, subprocess, unittest), per the project rules. Each
test case starts its own server on an ephemeral port so tests never
interfere with each other.
"""
import json
import os
import signal
import socket
import subprocess
import threading
import time
import unittest

BINARY = os.environ.get(
    "HTTP_SERVER_BIN", os.path.join(os.path.dirname(__file__), "..", "build", "http-server")
)


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class ServerCase(unittest.TestCase):
    def start_server(self, extra_args=None, db_path=None):
        self.port = free_port()
        # SQLite locking misbehaves over the WSL/Windows filesystem
        # boundary, so the test database lives under /tmp, never the repo.
        self.db_path = db_path or f"/tmp/http-server-c-test-{self.port}.sqlite3"
        args = [BINARY, "-b", "127.0.0.1", "-p", str(self.port), "-d", self.db_path]
        if extra_args:
            args += extra_args
        self.proc = subprocess.Popen(
            args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
        )
        self.addCleanup(self.stop_server)
        self._wait_until_ready()

    def stop_server(self):
        if self.proc.poll() is None:
            self.proc.terminate()
        try:
            _, stderr = self.proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            _, stderr = self.proc.communicate()
        self.proc.stdout.close()
        self.proc.stderr.close()
        for suffix in ("", "-wal", "-shm"):
            try:
                os.remove(self.db_path + suffix)
            except FileNotFoundError:
                pass
        # Catches what a plain exit code wouldn't: an ASan/UBSan abort (1),
        # a LeakSanitizer report (23) or a ThreadSanitizer race (66) during
        # this test's own run, surfaced here instead of silently passing.
        if self.proc.returncode != 0:
            self.fail(f"server exited with {self.proc.returncode}: {stderr}")

    def _wait_until_ready(self, timeout=5.0):
        # A bare connect can succeed from the kernel's listen backlog before
        # server_run's accept loop (and the pool behind it) is actually up,
        # which left a stray connection sitting unconsumed -- exactly the
        # kind of connection TestQueueFull's queue-depth math can't afford.
        # Waiting for a real /health response proves a worker is live.
        deadline = time.monotonic() + timeout
        last_err = None
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                self.fail(
                    f"server exited early (rc={self.proc.returncode}): "
                    f"{self.proc.stderr.read()}"
                )
            try:
                with socket.create_connection(("127.0.0.1", self.port), timeout=0.2) as s:
                    s.sendall(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")
                    resp = self._read_all(s)
                if resp.startswith(b"HTTP/1.1 200"):
                    return
                last_err = f"unexpected response: {resp!r}"
            except OSError as e:
                last_err = e
            time.sleep(0.02)
        self.fail(f"server never answered /health on port {self.port}: {last_err}")

    def raw_request(self, data, read_timeout=2.0):
        with socket.create_connection(("127.0.0.1", self.port), timeout=read_timeout) as s:
            s.sendall(data)
            return self._read_all(s)

    @staticmethod
    def _read_all(sock):
        chunks = []
        try:
            while True:
                chunk = sock.recv(4096)
                if not chunk:
                    break
                chunks.append(chunk)
        except socket.timeout:
            pass
        return b"".join(chunks)

    def request(self, method, path, body=None):
        body_bytes = body.encode() if isinstance(body, str) else (body or b"")
        head = f"{method} {path} HTTP/1.1\r\nHost: x\r\nContent-Length: {len(body_bytes)}\r\n\r\n"
        return self.raw_request(head.encode() + body_bytes)

    @staticmethod
    def status_of(resp):
        return int(resp.split(b"\r\n", 1)[0].split(b" ")[1])

    @staticmethod
    def body_of(resp):
        return resp.split(b"\r\n\r\n", 1)[1]

    @staticmethod
    def header_of(resp, name):
        head = resp.split(b"\r\n\r\n", 1)[0]
        needle = name.lower().encode()
        for line in head.split(b"\r\n")[1:]:
            k, _, v = line.partition(b":")
            if k.strip().lower() == needle:
                return v.strip().decode()
        return None


class TestHealth(ServerCase):
    def setUp(self):
        self.start_server()

    def test_get_health(self):
        resp = self.raw_request(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")
        self.assertIn(b"HTTP/1.1 200", resp)
        self.assertIn(b'"status":"ok"', resp)
        self.assertIn(b"Content-Length:", resp)

    def test_unknown_path_is_404(self):
        resp = self.raw_request(b"GET /nope HTTP/1.1\r\nHost: x\r\n\r\n")
        self.assertIn(b"HTTP/1.1 404", resp)

    def test_dotdot_path_is_404_not_a_crash(self):
        # There's no file serving, so '..' can't escape anywhere -- but the
        # old repo's server crashed on an unmatched path. This proves ours
        # survives and the next request still works.
        resp = self.raw_request(b"GET /../../etc/passwd HTTP/1.1\r\nHost: x\r\n\r\n")
        self.assertIn(b"HTTP/1.1 404", resp)
        resp2 = self.raw_request(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")
        self.assertIn(b"HTTP/1.1 200", resp2)

    def test_wrong_method_is_405_with_allow(self):
        resp = self.raw_request(
            b"POST /health HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\n\r\n"
        )
        self.assertIn(b"HTTP/1.1 405", resp)
        self.assertIn(b"Allow: GET", resp)

    def test_missing_host_on_1_1_is_400(self):
        resp = self.raw_request(b"GET /health HTTP/1.1\r\n\r\n")
        self.assertIn(b"HTTP/1.1 400", resp)

    def test_malformed_request_line_is_400(self):
        resp = self.raw_request(b"NOT A REQUEST\r\n\r\n")
        self.assertIn(b"HTTP/1.1 400", resp)

    def test_chunked_body_is_501(self):
        resp = self.raw_request(
            b"POST /health HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"
        )
        self.assertIn(b"HTTP/1.1 501", resp)

    def test_request_sent_one_byte_at_a_time(self):
        # The old server's single recv() treated whatever arrived as the
        # whole request. Ours must loop until it actually has everything.
        req = b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n"
        with socket.create_connection(("127.0.0.1", self.port), timeout=2.0) as s:
            for b in req:
                s.sendall(bytes([b]))
            resp = self._read_all(s)
        self.assertIn(b"HTTP/1.1 200", resp)

    def test_large_body_does_not_crash_server(self):
        # The old server overflowed a fixed buffer past ~1KB. /health
        # ignores the body, but reading 200KB in full, without dying,
        # proves the buffer grows instead of overflowing.
        body = b"x" * 200_000
        req = (
            b"POST /health HTTP/1.1\r\nHost: x\r\nContent-Length: "
            + str(len(body)).encode()
            + b"\r\n\r\n"
            + body
        )
        resp = self.raw_request(req)
        self.assertIn(b"HTTP/1.1 405", resp)  # /health only allows GET
        resp2 = self.raw_request(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")
        self.assertIn(b"HTTP/1.1 200", resp2)

    def test_header_order_and_case_do_not_matter(self):
        # The old server found Content-Length and the body by counting
        # header lines, so a different order broke it.
        req1 = b"POST /health HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello"
        req2 = b"POST /health HTTP/1.1\r\ncontent-length: 5\r\nHost: x\r\n\r\nhello"
        self.assertIn(b"HTTP/1.1 405", self.raw_request(req1))
        self.assertIn(b"HTTP/1.1 405", self.raw_request(req2))

    def test_client_disconnect_mid_response_does_not_kill_server(self):
        s = socket.create_connection(("127.0.0.1", self.port), timeout=2.0)
        s.sendall(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")
        s.close()  # gone before (or while) the response is sent
        time.sleep(0.1)
        self.assertIsNone(self.proc.poll(), "server process died")
        resp = self.raw_request(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")
        self.assertIn(b"HTTP/1.1 200", resp)


class TestLimits(ServerCase):
    def setUp(self):
        self.start_server()

    def test_oversized_head_is_431(self):
        # One byte over the 8 KiB head cap (src/http.c, HTTP_MAX_HEAD_SIZE).
        pad = b"a" * 8162
        req = b"GET / HTTP/1.1\r\nHost: x\r\nX-Pad: " + pad + b"\r\n\r\n"
        resp = self.raw_request(req)
        self.assertIn(b"HTTP/1.1 431", resp)

    def test_oversized_content_length_is_413(self):
        # One byte over the 1 MiB body cap (src/http.c, HTTP_MAX_BODY_SIZE).
        # The server must reject this from the headers alone, before
        # waiting for a body that's never sent.
        req = b"POST /health HTTP/1.1\r\nHost: x\r\nContent-Length: 1048577\r\n\r\n"
        resp = self.raw_request(req)
        self.assertIn(b"HTTP/1.1 413", resp)

    def test_bad_content_length_is_400(self):
        req = b"POST /health HTTP/1.1\r\nHost: x\r\nContent-Length: 1a\r\n\r\n"
        resp = self.raw_request(req)
        self.assertIn(b"HTTP/1.1 400", resp)

    def test_body_sent_after_100_continue_is_accepted(self):
        # Like curl with a body: wait for the interim response before
        # sending the body, and the request still completes normally.
        body = b'{"title":"t","body":"b"}'
        head = (
            b"POST /api/notes HTTP/1.1\r\nHost: x\r\n"
            b"Expect: 100-continue\r\n"
            b"Content-Length: " + str(len(body)).encode() + b"\r\n\r\n"
        )
        with socket.create_connection(("127.0.0.1", self.port), timeout=2.0) as s:
            s.sendall(head)
            interim = s.recv(4096)
            self.assertIn(b"HTTP/1.1 100 Continue", interim)
            s.sendall(body)
            resp = self._read_all(s)
        self.assertIn(b"HTTP/1.1 201", resp)

    def test_413_survives_client_still_sending_body(self):
        # The server must send its 413 and only then close -- not lose it
        # to a RST because the client was still uploading past the cap.
        body = b"x" * 2_000_000
        req = (
            b"POST /api/notes HTTP/1.1\r\nHost: x\r\n"
            b"Content-Length: " + str(len(body)).encode() + b"\r\n\r\n"
        )
        with socket.create_connection(("127.0.0.1", self.port), timeout=5.0) as s:
            s.sendall(req)
            s.sendall(body)
            resp = self._read_all(s)
        self.assertIn(b"HTTP/1.1 413", resp)


class TestShutdown(ServerCase):
    def test_sigint_stops_cleanly(self):
        self.start_server()
        resp = self.raw_request(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")
        self.assertIn(b"HTTP/1.1 200", resp)

        self.proc.send_signal(signal.SIGINT)
        rc = self.proc.wait(timeout=5)
        self.assertEqual(rc, 0)


class TestNotes(ServerCase):
    def setUp(self):
        self.start_server()

    def test_list_empty(self):
        resp = self.request("GET", "/api/notes")
        self.assertEqual(self.status_of(resp), 200)
        self.assertEqual(json.loads(self.body_of(resp)), {"notes": []})

    def test_create_then_get(self):
        resp = self.request("POST", "/api/notes", json.dumps({"title": "buy milk", "body": "2%"}))
        self.assertEqual(self.status_of(resp), 201)
        self.assertEqual(self.header_of(resp, "Location"), "/api/notes/1")
        created = json.loads(self.body_of(resp))
        self.assertEqual(created["title"], "buy milk")
        self.assertEqual(created["body"], "2%")
        self.assertIn("created_at", created)

        resp2 = self.request("GET", "/api/notes/1")
        self.assertEqual(self.status_of(resp2), 200)
        self.assertEqual(json.loads(self.body_of(resp2))["title"], "buy milk")

    def test_create_invalid_json_is_400(self):
        resp = self.request("POST", "/api/notes", "not json")
        self.assertEqual(self.status_of(resp), 400)

    def test_create_missing_field_is_400(self):
        resp = self.request("POST", "/api/notes", json.dumps({"title": "x"}))
        self.assertEqual(self.status_of(resp), 400)

    def test_get_missing_is_404(self):
        resp = self.request("GET", "/api/notes/999")
        self.assertEqual(self.status_of(resp), 404)

    def test_update_then_delete(self):
        self.request("POST", "/api/notes", json.dumps({"title": "a", "body": "b"}))

        resp = self.request("PUT", "/api/notes/1", json.dumps({"title": "a2", "body": "b2"}))
        self.assertEqual(self.status_of(resp), 200)
        self.assertEqual(json.loads(self.body_of(resp))["title"], "a2")

        resp2 = self.request("DELETE", "/api/notes/1")
        self.assertEqual(self.status_of(resp2), 204)

        resp3 = self.request("GET", "/api/notes/1")
        self.assertEqual(self.status_of(resp3), 404)

    def test_wrong_method_is_405(self):
        resp = self.request("DELETE", "/api/notes")
        self.assertEqual(self.status_of(resp), 405)

    def test_large_body_round_trips(self):
        big = "x" * 100_000
        resp = self.request("POST", "/api/notes", json.dumps({"title": "big", "body": big}))
        self.assertEqual(self.status_of(resp), 201)
        note_id = json.loads(self.body_of(resp))["id"]

        resp2 = self.request("GET", f"/api/notes/{note_id}")
        self.assertEqual(json.loads(self.body_of(resp2))["body"], big)


class TestNotesRestartPersistence(ServerCase):
    def test_note_survives_restart(self):
        self.start_server()
        resp = self.request("POST", "/api/notes", json.dumps({"title": "durable", "body": "x"}))
        self.assertEqual(self.status_of(resp), 201)

        self.proc.send_signal(signal.SIGINT)
        rc = self.proc.wait(timeout=5)
        self.assertEqual(rc, 0)

        self.proc.stdout.close()
        self.proc.stderr.close()

        # Restart on the same db file and port. Replacing self.proc means
        # the stop_server() already queued by start_server() tears down
        # this second process (and the shared db_path) at tearDown.
        args = [BINARY, "-b", "127.0.0.1", "-p", str(self.port), "-d", self.db_path]
        self.proc = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self._wait_until_ready()

        resp2 = self.request("GET", "/api/notes/1")
        self.assertEqual(self.status_of(resp2), 200)
        self.assertEqual(json.loads(self.body_of(resp2))["title"], "durable")


class TestTimeouts(ServerCase):
    def setUp(self):
        self.start_server(extra_args=["-r", "500"])

    def test_silent_client_gets_408(self):
        with socket.create_connection(("127.0.0.1", self.port), timeout=2.0) as s:
            resp = self._read_all(s)
        self.assertIn(b"HTTP/1.1 408", resp)

    def test_half_sent_head_gets_408(self):
        with socket.create_connection(("127.0.0.1", self.port), timeout=2.0) as s:
            s.sendall(b"GET /health HTTP/1.1\r\nHost: x\r\n")  # no blank line: stalls here
            resp = self._read_all(s)
        self.assertIn(b"HTTP/1.1 408", resp)


class TestIdleConnection(ServerCase):
    def setUp(self):
        self.start_server(extra_args=["-t", "2", "-r", "3000"])

    def test_idle_connection_does_not_block_others(self):
        idle = socket.create_connection(("127.0.0.1", self.port), timeout=5.0)
        try:
            # idle holds one of the two workers, sending nothing. The
            # other worker must still be free to answer right away.
            resp = self.raw_request(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n", read_timeout=1.0)
            self.assertIn(b"HTTP/1.1 200", resp)
        finally:
            idle.close()


class TestQueueFull(ServerCase):
    def setUp(self):
        self.start_server(extra_args=["-t", "1", "-q", "1", "-r", "3000"])

    def test_third_idle_client_gets_503(self):
        a = socket.create_connection(("127.0.0.1", self.port), timeout=5.0)
        time.sleep(0.2)  # let the one worker pick A up and block reading
        b = socket.create_connection(("127.0.0.1", self.port), timeout=5.0)
        time.sleep(0.2)  # B now fills the one-slot queue
        try:
            resp = self.raw_request(
                b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n", read_timeout=1.0
            )
            self.assertIn(b"HTTP/1.1 503", resp)
            self.assertIn(b'"error":"server busy"', resp)
        finally:
            a.close()
            b.close()


class TestShutdownDrains(ServerCase):
    def test_finishes_in_flight_and_queued_requests(self):
        self.start_server(extra_args=["-t", "1"])

        a = socket.create_connection(("127.0.0.1", self.port), timeout=5.0)
        a.sendall(b"GET /health HTTP/1.1\r\nHost: x\r\n")  # no blank line yet: stalls here
        time.sleep(0.2)  # let the one worker pick A up and block reading

        b = socket.create_connection(("127.0.0.1", self.port), timeout=5.0)
        b.sendall(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")  # full request: gets queued
        time.sleep(0.2)

        self.proc.send_signal(signal.SIGINT)
        time.sleep(0.2)  # shutdown is draining; A and B must still get served

        a.sendall(b"\r\n")  # finish A's head now
        resp_a = self._read_all(a)
        resp_b = self._read_all(b)
        a.close()
        b.close()

        rc = self.proc.wait(timeout=5)
        self.assertEqual(rc, 0)
        self.assertIn(b"HTTP/1.1 200", resp_a)
        self.assertIn(b"HTTP/1.1 200", resp_b)


class TestConcurrency(ServerCase):
    def setUp(self):
        self.start_server(extra_args=["-t", "4"])

    def test_50_parallel_creates_all_succeed(self):
        n = 50
        results = [None] * n

        def create(i):
            results[i] = self.request(
                "POST", "/api/notes", json.dumps({"title": f"note{i}", "body": "x"})
            )

        threads = [threading.Thread(target=create, args=(i,)) for i in range(n)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()

        ids = []
        for resp in results:
            self.assertEqual(self.status_of(resp), 201)
            ids.append(json.loads(self.body_of(resp))["id"])
        self.assertEqual(len(set(ids)), n)  # every worker's connection assigned a distinct id

        listed = self.request("GET", "/api/notes")
        self.assertEqual(self.status_of(listed), 200)
        self.assertEqual(len(json.loads(self.body_of(listed))["notes"]), n)


if __name__ == "__main__":
    unittest.main()
