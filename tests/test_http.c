#include "http.h"
#include "check.h"

#include <pthread.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* Splits `raw` at its "\r\n\r\n" (or takes the whole string if there isn't
 * one) and parses the head, the way http_read_request would after finding
 * that marker itself. */
static int parse(const char *raw, struct http_request *req) {
    const char *marker = strstr(raw, "\r\n\r\n");
    size_t head_len = marker ? (size_t)(marker - raw) : strlen(raw);
    return http_parse_head(raw, head_len, req);
}

static void send_all_blocking(int fd, const char *p, size_t len) {
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n <= 0) {
            return;
        }
        p += n;
        len -= (size_t)n;
    }
}

/* Fills `buf` with a head of exactly `head_len` bytes (not counting the
 * terminator) followed by "\r\n\r\n", so `buf` must be at least
 * head_len + 4 bytes. */
static void build_head(char *buf, size_t head_len) {
    const char *prefix = "GET / HTTP/1.1\r\nHost: x\r\nX-Pad: ";
    size_t prefix_len = strlen(prefix);
    memcpy(buf, prefix, prefix_len);
    memset(buf + prefix_len, 'a', head_len - prefix_len);
    memcpy(buf + head_len, "\r\n\r\n", 4);
}

struct delayed_write {
    int fd;
    const char *data;
    size_t first_len;
    size_t total_len;
};

/* Sends `first_len` bytes, pauses so a reader's first recv() can't possibly
 * have picked up more, then sends the rest. Without the real pause, a fast
 * machine can let both writes land in the socket buffer before the reader's
 * first recv(), coalescing them and testing nothing. */
static void *delayed_writer(void *arg) {
    struct delayed_write *dw = arg;
    send_all_blocking(dw->fd, dw->data, dw->first_len);
    struct timespec ts = {0, 100000000};
    nanosleep(&ts, NULL);
    send_all_blocking(dw->fd, dw->data + dw->first_len, dw->total_len - dw->first_len);
    close(dw->fd);
    return NULL;
}

/* A legal 8192-byte head, delivered in one burst, is accepted. */
static void test_head_at_limit_one_burst(void) {
    int fds[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

    char head[HTTP_MAX_HEAD_SIZE + 4];
    build_head(head, HTTP_MAX_HEAD_SIZE);
    send_all_blocking(fds[1], head, sizeof(head));
    close(fds[1]);

    struct http_request req;
    CHECK(http_read_request(fds[0], 2000, &req) == 0);
    http_request_free(&req);
    close(fds[0]);
}

/* A head one byte over 8192, delivered in one burst, gets 431. */
static void test_head_over_limit_one_burst(void) {
    int fds[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

    char head[HTTP_MAX_HEAD_SIZE + 1 + 4];
    build_head(head, HTTP_MAX_HEAD_SIZE + 1);
    send_all_blocking(fds[1], head, sizeof(head));
    close(fds[1]);

    struct http_request req;
    CHECK(http_read_request(fds[0], 2000, &req) == 431);
    close(fds[0]);
}

/* A legal 8192-byte head, split so the first recv() alone already carries
 * one byte past HTTP_MAX_HEAD_SIZE and the terminator finishes 100ms later,
 * is still accepted. */
static void test_head_at_limit_split_delivery(void) {
    int fds[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

    char head[HTTP_MAX_HEAD_SIZE + 4];
    build_head(head, HTTP_MAX_HEAD_SIZE);

    struct delayed_write dw = {fds[1], head, HTTP_MAX_HEAD_SIZE + 1, sizeof(head)};
    pthread_t writer;
    CHECK(pthread_create(&writer, NULL, delayed_writer, &dw) == 0);

    struct http_request req;
    CHECK(http_read_request(fds[0], 2000, &req) == 0);
    http_request_free(&req);
    close(fds[0]);
    pthread_join(writer, NULL);
}

/* A duplicate Content-Length header is a 400. */
static void test_duplicate_content_length(void) {
    int fds[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    static const char *text =
        "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nX";
    send_all_blocking(fds[1], text, strlen(text));
    close(fds[1]);

    struct http_request req;
    CHECK(http_read_request(fds[0], 2000, &req) == 400);
    close(fds[0]);
}

/* An empty Content-Length value is a 400. */
static void test_empty_content_length(void) {
    int fds[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    static const char *text = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: \r\n\r\n";
    send_all_blocking(fds[1], text, strlen(text));
    close(fds[1]);

    struct http_request req;
    CHECK(http_read_request(fds[0], 2000, &req) == 400);
    close(fds[0]);
}

/* A non-digit Content-Length value is a 400. */
static void test_non_digit_content_length(void) {
    int fds[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    static const char *text = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1a\r\n\r\n";
    send_all_blocking(fds[1], text, strlen(text));
    close(fds[1]);

    struct http_request req;
    CHECK(http_read_request(fds[0], 2000, &req) == 400);
    close(fds[0]);
}

/* A Content-Length over the 1 MiB body cap is a 413. */
static void test_content_length_too_large(void) {
    int fds[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    static const char *text = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1048577\r\n\r\n";
    send_all_blocking(fds[1], text, strlen(text));
    close(fds[1]);

    struct http_request req;
    CHECK(http_read_request(fds[0], 2000, &req) == 413);
    close(fds[0]);
}

/* A Transfer-Encoding header is a 501, whatever it says. */
static void test_transfer_encoding_rejected(void) {
    int fds[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    static const char *text = "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";
    send_all_blocking(fds[1], text, strlen(text));
    close(fds[1]);

    struct http_request req;
    CHECK(http_read_request(fds[0], 2000, &req) == 501);
    close(fds[0]);
}

struct continue_ctx {
    int fd;
    ssize_t continue_len;
    char continue_buf[64];
};

/* Plays the client side of Expect: 100-continue: sends the head, records
 * whatever comes back before the server has the body, then sends the body.
 * No CHECK() runs on this thread -- everything it observes is read back on
 * the main thread after pthread_join, which is the only ordering a sanitizer
 * can see between the two threads. */
static void *continue_client(void *arg) {
    struct continue_ctx *cc = arg;
    static const char *head =
        "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n";
    send_all_blocking(cc->fd, head, strlen(head));
    cc->continue_len = recv(cc->fd, cc->continue_buf, sizeof(cc->continue_buf), 0);
    send_all_blocking(cc->fd, "hello", 5);
    close(cc->fd);
    return NULL;
}

/* Expect: 100-continue with a body: the interim response arrives before the
 * body is sent, and the body still comes through afterward, the way curl
 * expects it to. */
static void test_expect_continue_then_body(void) {
    int fds[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

    struct continue_ctx cc = {fds[1], 0, {0}};
    pthread_t client;
    CHECK(pthread_create(&client, NULL, continue_client, &cc) == 0);

    struct http_request req;
    CHECK(http_read_request(fds[0], 2000, &req) == 0);
    close(fds[0]);
    pthread_join(client, NULL);

    CHECK(cc.continue_len == 25 && memcmp(cc.continue_buf, "HTTP/1.1 100 Continue\r\n\r\n", 25) == 0);
    CHECK(req.body_len == 5 && memcmp(req.body, "hello", 5) == 0);
    http_request_free(&req);
}

int main(void) {
    struct http_request req;

    CHECK(parse("GET /health HTTP/1.1\r\nHost: x\r\n\r\n", &req) == 0);
    CHECK(req.method.len == 3 && memcmp(req.method.p, "GET", 3) == 0);
    CHECK(req.path.len == 7 && memcmp(req.path.p, "/health", 7) == 0);
    CHECK(req.minor == 1);
    CHECK(req.nheaders == 1);
    const struct http_header *h = http_get_header(&req, "host"); /* case-insensitive */
    CHECK(h != NULL);
    CHECK(h->value.len == 1 && h->value.p[0] == 'x');
    CHECK(http_get_header(&req, "X-Missing") == NULL);

    /* query string split on the first '?' */
    CHECK(parse("GET /api/notes?limit=5 HTTP/1.1\r\nHost: x\r\n\r\n", &req) == 0);
    CHECK(req.path.len == 10 && memcmp(req.path.p, "/api/notes", 10) == 0);
    CHECK(req.query.len == 7 && memcmp(req.query.p, "limit=5", 7) == 0);

    /* no query string at all */
    CHECK(parse("GET /api/notes HTTP/1.1\r\nHost: x\r\n\r\n", &req) == 0);
    CHECK(req.query.len == 0);

    /* HTTP/1.0 doesn't require a Host header */
    CHECK(parse("GET / HTTP/1.0\r\n\r\n", &req) == 0);
    CHECK(req.minor == 0);
    CHECK(req.nheaders == 0);

    /* missing Host on 1.1 is a 400 */
    CHECK(parse("GET / HTTP/1.1\r\n\r\n", &req) == 400);

    /* malformed request lines */
    CHECK(parse("GET /\r\n\r\n", &req) == 400);          /* no version */
    CHECK(parse("GET HTTP/1.1\r\n\r\n", &req) == 400);   /* only one space */
    CHECK(parse("GET /x HTTP/2.0\r\n\r\n", &req) == 400);/* bad version */
    CHECK(parse("GET x HTTP/1.1\r\n\r\n", &req) == 400); /* target doesn't start with / */

    /* malformed headers */
    CHECK(parse("GET / HTTP/1.1\r\nHost x\r\n\r\n", &req) == 400);   /* no colon */
    CHECK(parse("GET / HTTP/1.1\r\nHost : x\r\n\r\n", &req) == 400); /* space before colon */
    CHECK(parse("GET / HTTP/1.1\r\n: x\r\n\r\n", &req) == 400);      /* empty name */

    /* header value whitespace is trimmed, header order doesn't matter */
    CHECK(parse("GET / HTTP/1.0\r\nX:   spaced out   \r\nY: 1\r\n\r\n", &req) == 0);
    CHECK(req.nheaders == 2);
    const struct http_header *x = http_get_header(&req, "X");
    CHECK(x != NULL && x->value.len == 10 && memcmp(x->value.p, "spaced out", 10) == 0);

    /* response writer */
    struct http_response resp;
    http_response_init(&resp);
    resp.status = 201;
    strcpy(resp.location, "/api/notes/1");
    CHECK(buf_append_str(&resp.body, "{\"id\":1}") == 0);

    struct buf out;
    buf_init(&out);
    CHECK(http_write_response(&resp, 1, &out) == 0);
    CHECK(buf_append_byte(&out, '\0') == 0); /* so strstr below has a terminator to find */
    CHECK(strstr(out.data, "HTTP/1.1 201 Created\r\n") == out.data);
    CHECK(strstr(out.data, "Location: /api/notes/1\r\n") != NULL);
    CHECK(strstr(out.data, "Content-Length: 8\r\n") != NULL);
    CHECK(strstr(out.data, "\r\n\r\n{\"id\":1}") != NULL);
    buf_free(&out);
    http_response_free(&resp);

    /* a 204 has no body and no Content-Length */
    struct http_response r204;
    http_response_init(&r204);
    r204.status = 204;

    struct buf out2;
    buf_init(&out2);
    CHECK(http_write_response(&r204, 1, &out2) == 0);
    CHECK(buf_append_byte(&out2, '\0') == 0);
    CHECK(strstr(out2.data, "HTTP/1.1 204 No Content\r\n") == out2.data);
    CHECK(strstr(out2.data, "Content-Length:") == NULL);
    buf_free(&out2);
    http_response_free(&r204);

    /* a 404 with no Location or Allow set omits both headers */
    struct http_response r404;
    http_response_init(&r404);
    r404.status = 404;
    CHECK(buf_append_str(&r404.body, "{\"error\":\"not found\"}") == 0);

    struct buf out3;
    buf_init(&out3);
    CHECK(http_write_response(&r404, 1, &out3) == 0);
    CHECK(buf_append_byte(&out3, '\0') == 0);
    CHECK(strstr(out3.data, "HTTP/1.1 404 Not Found\r\n") == out3.data);
    CHECK(strstr(out3.data, "Location:") == NULL);
    CHECK(strstr(out3.data, "Allow:") == NULL);
    buf_free(&out3);
    http_response_free(&r404);

    test_head_at_limit_one_burst();
    test_head_over_limit_one_burst();
    test_head_at_limit_split_delivery();

    test_duplicate_content_length();
    test_empty_content_length();
    test_non_digit_content_length();
    test_content_length_too_large();
    test_transfer_encoding_rejected();
    test_expect_continue_then_body();

    CHECK_EXIT();
}
