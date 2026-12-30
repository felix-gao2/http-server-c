#!/usr/bin/env python3
"""Integration tests: real server process, real TCP sockets.

Stdlib only (socket, subprocess, unittest), per the project rules. Each
test case starts its own server on an ephemeral port so tests never
interfere with each other.
"""
import os
import signal
import socket
import subprocess
import time
import unittest

BINARY = os.path.join(os.path.dirname(__file__), "..", "build", "http-server")


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class ServerCase(unittest.TestCase):
    def start_server(self, extra_args=None):
        self.port = free_port()
        args = [BINARY, "-b", "127.0.0.1", "-p", str(self.port)]
        if extra_args:
            args += extra_args
        self.proc = subprocess.Popen(
            args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
        )
        self.addCleanup(self.stop_server)
        self._wait_until_listening()

    def stop_server(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.proc.stdout.close()
        self.proc.stderr.close()

    def _wait_until_listening(self, timeout=2.0):
        deadline = time.monotonic() + timeout
        last_err = None
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                self.fail(
                    f"server exited early (rc={self.proc.returncode}): "
                    f"{self.proc.stderr.read()}"
                )
            try:
                with socket.create_connection(("127.0.0.1", self.port), timeout=0.2):
                    return
            except OSError as e:
                last_err = e
                time.sleep(0.02)
        self.fail(f"server never started listening on port {self.port}: {last_err}")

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


class TestShutdown(ServerCase):
    def test_sigint_stops_cleanly(self):
        self.start_server()
        resp = self.raw_request(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")
        self.assertIn(b"HTTP/1.1 200", resp)

        self.proc.send_signal(signal.SIGINT)
        rc = self.proc.wait(timeout=5)
        self.assertEqual(rc, 0)


if __name__ == "__main__":
    unittest.main()
