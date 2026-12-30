#include "http.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define RECV_CHUNK 4096

static int slice_eq_ci(struct slice s, const char *name) {
    size_t n = strlen(name);
    if (s.len != n) {
        return 0;
    }
    return strncasecmp(s.p, name, n) == 0;
}

static int is_space_or_tab(char c) {
    return c == ' ' || c == '\t';
}

static struct slice trim_ows(const char *p, size_t len) {
    while (len > 0 && is_space_or_tab(p[0])) {
        p++;
        len--;
    }
    while (len > 0 && is_space_or_tab(p[len - 1])) {
        len--;
    }
    struct slice s = {p, len};
    return s;
}

/* Finds the next "\r\n" at or after `start`, within [0, len). Returns its
 * offset, or (size_t)-1 if there isn't one. */
static size_t find_crlf(const char *buf, size_t len, size_t start) {
    for (size_t i = start; i + 1 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n') {
            return i;
        }
    }
    return (size_t)-1;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static const char *status_reason(int status) {
    switch (status) {
    case 100: return "Continue";
    case 200: return "OK";
    case 201: return "Created";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    default: return "Unknown";
    }
}

const struct http_header *http_get_header(const struct http_request *req, const char *name) {
    for (size_t i = 0; i < req->nheaders; i++) {
        if (slice_eq_ci(req->headers[i].name, name)) {
            return &req->headers[i];
        }
    }
    return NULL;
}

int http_parse_head(const char *head, size_t head_len, struct http_request *req) {
    req->nheaders = 0;
    req->minor = -1;

    size_t line_end = find_crlf(head, head_len, 0);
    if (line_end == (size_t)-1) {
        line_end = head_len; /* bare request line, no headers */
    }

    const char *line = head;
    size_t line_len = line_end;

    size_t sp1 = (size_t)-1;
    for (size_t i = 0; i < line_len; i++) {
        if (line[i] == ' ') {
            sp1 = i;
            break;
        }
    }
    if (sp1 == (size_t)-1 || sp1 == 0) {
        return 400;
    }

    size_t sp2 = (size_t)-1;
    for (size_t i = sp1 + 1; i < line_len; i++) {
        if (line[i] == ' ') {
            sp2 = i;
            break;
        }
    }
    if (sp2 == (size_t)-1 || sp2 == sp1 + 1) {
        return 400;
    }

    req->method.p = line;
    req->method.len = sp1;

    const char *target = line + sp1 + 1;
    size_t target_len = sp2 - sp1 - 1;

    const char *version = line + sp2 + 1;
    size_t version_len = line_len - sp2 - 1;

    if (version_len == 8 && memcmp(version, "HTTP/1.1", 8) == 0) {
        req->minor = 1;
    } else if (version_len == 8 && memcmp(version, "HTTP/1.0", 8) == 0) {
        req->minor = 0;
    } else {
        return 400;
    }

    size_t qmark = (size_t)-1;
    for (size_t i = 0; i < target_len; i++) {
        if (target[i] == '?') {
            qmark = i;
            break;
        }
    }
    if (qmark == (size_t)-1) {
        req->path.p = target;
        req->path.len = target_len;
        req->query.p = target + target_len;
        req->query.len = 0;
    } else {
        req->path.p = target;
        req->path.len = qmark;
        req->query.p = target + qmark + 1;
        req->query.len = target_len - qmark - 1;
    }
    if (req->path.len == 0 || req->path.p[0] != '/') {
        return 400;
    }

    size_t pos = line_end + 2;
    while (pos < head_len) {
        size_t end = find_crlf(head, head_len, pos);
        if (end == (size_t)-1) {
            end = head_len;
        }
        if (end == pos) {
            return 400; /* stray blank line inside the head */
        }

        size_t colon = (size_t)-1;
        for (size_t i = pos; i < end; i++) {
            if (head[i] == ':') {
                colon = i;
                break;
            }
        }
        if (colon == (size_t)-1 || colon == pos) {
            return 400;
        }
        if (is_space_or_tab(head[colon - 1])) {
            return 400; /* no whitespace before the colon (request smuggling) */
        }

        if (req->nheaders >= HTTP_MAX_HEADERS) {
            return 431;
        }
        req->headers[req->nheaders].name.p = head + pos;
        req->headers[req->nheaders].name.len = colon - pos;
        req->headers[req->nheaders].value = trim_ows(head + colon + 1, end - colon - 1);
        req->nheaders++;

        pos = end + 2;
    }

    if (req->minor == 1 && http_get_header(req, "Host") == NULL) {
        return 400;
    }

    return 0;
}

void http_response_init(struct http_response *resp) {
    resp->status = 200;
    resp->reason = NULL;
    resp->location[0] = '\0';
    resp->allow[0] = '\0';
    buf_init(&resp->body);
}

void http_response_free(struct http_response *resp) {
    buf_free(&resp->body);
}

int http_write_response(const struct http_response *resp, int minor, struct buf *out) {
    char line[64];
    int n = snprintf(line, sizeof(line), "HTTP/1.%d %d %s\r\n", minor < 0 ? 1 : minor,
                      resp->status, resp->reason ? resp->reason : status_reason(resp->status));
    if (n < 0 || buf_append(out, line, (size_t)n) != 0) {
        return -1;
    }

    if (buf_append_str(out, "Connection: close\r\n") != 0) {
        return -1;
    }

    if (resp->location[0] != '\0') {
        if (buf_append_str(out, "Location: ") != 0 || buf_append_str(out, resp->location) != 0 ||
            buf_append_str(out, "\r\n") != 0) {
            return -1;
        }
    }
    if (resp->allow[0] != '\0') {
        if (buf_append_str(out, "Allow: ") != 0 || buf_append_str(out, resp->allow) != 0 ||
            buf_append_str(out, "\r\n") != 0) {
            return -1;
        }
    }

    if (resp->body.len > 0 || resp->status != 204) {
        if (buf_append_str(out, "Content-Type: application/json\r\n") != 0) {
            return -1;
        }
        char clen[48];
        n = snprintf(clen, sizeof(clen), "Content-Length: %zu\r\n", resp->body.len);
        if (n < 0 || buf_append(out, clen, (size_t)n) != 0) {
            return -1;
        }
    }

    if (buf_append_str(out, "\r\n") != 0) {
        return -1;
    }

    if (resp->body.len > 0 && buf_append(out, resp->body.data, resp->body.len) != 0) {
        return -1;
    }
    return 0;
}

int send_all(int fd, const void *data, size_t n) {
    const char *p = data;
    size_t sent = 0;
    while (sent < n) {
        ssize_t r = send(fd, p + sent, n - sent, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (r == 0) {
            return -1;
        }
        sent += (size_t)r;
    }
    return 0;
}

/* Blocks until `fd` is readable or the deadline passes. Returns 1 if
 * readable, 0 on timeout, -1 on a hard error. */
static int wait_readable(int fd, long long deadline_ms) {
    for (;;) {
        long long remaining = deadline_ms - now_ms();
        if (remaining <= 0) {
            return 0;
        }
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        int pr = poll(&pfd, 1, (int)remaining);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        return pr == 0 ? 0 : 1;
    }
}

int http_read_request(int fd, int timeout_ms, struct http_request *req) {
    struct buf acc;
    buf_init(&acc);

    long long deadline = now_ms() + timeout_ms;
    char chunk[RECV_CHUNK];

    /* Phase 1: read until the blank line ending the head. */
    size_t head_end = (size_t)-1;
    for (;;) {
        for (size_t i = 0; i + 3 < acc.len; i++) {
            if (acc.data[i] == '\r' && acc.data[i + 1] == '\n' && acc.data[i + 2] == '\r' &&
                acc.data[i + 3] == '\n') {
                head_end = i;
                break;
            }
        }
        if (head_end != (size_t)-1) {
            break;
        }
        /* No terminator yet. Only give up once a legal-sized head (up to
         * HTTP_MAX_HEAD_SIZE bytes, plus the 4-byte terminator) could no
         * longer fit -- the terminator itself may still arrive split across
         * recv calls, so acc.len alone can briefly exceed HTTP_MAX_HEAD_SIZE
         * for a head that is actually within the limit. */
        if (acc.len >= HTTP_MAX_HEAD_SIZE + 4) {
            buf_free(&acc);
            return 431;
        }

        int r = wait_readable(fd, deadline);
        if (r < 0) {
            buf_free(&acc);
            return -1;
        }
        if (r == 0) {
            buf_free(&acc);
            return 408;
        }

        ssize_t got = recv(fd, chunk, sizeof(chunk), 0);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            buf_free(&acc);
            return -1;
        }
        if (got == 0) {
            buf_free(&acc); /* peer closed before sending a full head */
            return -1;
        }
        if (buf_append(&acc, chunk, (size_t)got) != 0) {
            buf_free(&acc);
            return 500;
        }
    }

    if (head_end > HTTP_MAX_HEAD_SIZE) {
        buf_free(&acc);
        return 431;
    }
    size_t head_len = head_end;

    /* Peek at Content-Length / Transfer-Encoding / Expect. This parse's
     * slices point into acc.data, which may still be reallocated as the
     * body is read below -- so everything needed from it is copied out as
     * plain values before this function returns or appends anything else. */
    struct http_request peek;
    int pstatus = http_parse_head(acc.data, head_len, &peek);
    if (pstatus != 0) {
        buf_free(&acc);
        return pstatus;
    }

    if (http_get_header(&peek, "Transfer-Encoding") != NULL) {
        buf_free(&acc);
        return 501;
    }

    size_t content_length = 0;
    int seen_content_length = 0;
    for (size_t i = 0; i < peek.nheaders; i++) {
        if (!slice_eq_ci(peek.headers[i].name, "Content-Length")) {
            continue;
        }
        if (seen_content_length) {
            buf_free(&acc);
            return 400; /* duplicate Content-Length */
        }
        seen_content_length = 1;

        struct slice v = peek.headers[i].value;
        if (v.len == 0) {
            buf_free(&acc);
            return 400;
        }
        content_length = 0;
        for (size_t j = 0; j < v.len; j++) {
            char c = v.p[j];
            if (c < '0' || c > '9') {
                buf_free(&acc);
                return 400;
            }
            content_length = content_length * 10 + (size_t)(c - '0');
            if (content_length > HTTP_MAX_BODY_SIZE) {
                buf_free(&acc);
                return 413;
            }
        }
    }

    int want_continue = 0;
    const struct http_header *expect = http_get_header(&peek, "Expect");
    if (expect != NULL && slice_eq_ci(expect->value, "100-continue")) {
        want_continue = 1;
    }

    if (want_continue && content_length > 0) {
        static const char continue_line[] = "HTTP/1.1 100 Continue\r\n\r\n";
        if (send_all(fd, continue_line, sizeof(continue_line) - 1) != 0) {
            buf_free(&acc);
            return -1;
        }
    }

    size_t body_start = head_len + 4;
    size_t have_body = acc.len > body_start ? acc.len - body_start : 0;

    while (have_body < content_length) {
        int r = wait_readable(fd, deadline);
        if (r < 0) {
            buf_free(&acc);
            return -1;
        }
        if (r == 0) {
            buf_free(&acc);
            return 408;
        }

        ssize_t got = recv(fd, chunk, sizeof(chunk), 0);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            buf_free(&acc);
            return -1;
        }
        if (got == 0) {
            buf_free(&acc);
            return -1;
        }
        if (buf_append(&acc, chunk, (size_t)got) != 0) {
            buf_free(&acc);
            return 500;
        }
        have_body += (size_t)got;
    }

    /* Final parse, on the buffer in its now-stable, final location: no
     * more appends happen, so these slices stay valid for req's lifetime. */
    int fstatus = http_parse_head(acc.data, head_len, req);
    if (fstatus != 0) {
        buf_free(&acc);
        return fstatus;
    }

    req->raw = acc.data;
    req->raw_len = acc.len;
    if (content_length > 0) {
        req->body = req->raw + body_start;
        req->body_len = content_length;
    } else {
        req->body = NULL;
        req->body_len = 0;
    }
    return 0;
}

void http_request_free(struct http_request *req) {
    free(req->raw);
    req->raw = NULL;
}
