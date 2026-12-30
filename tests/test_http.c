#include "http.h"
#include "check.h"

#include <string.h>

/* Splits `raw` at its "\r\n\r\n" (or takes the whole string if there isn't
 * one) and parses the head, the way http_read_request would after finding
 * that marker itself. */
static int parse(const char *raw, struct http_request *req) {
    const char *marker = strstr(raw, "\r\n\r\n");
    size_t head_len = marker ? (size_t)(marker - raw) : strlen(raw);
    return http_parse_head(raw, head_len, req);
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

    CHECK_EXIT();
}
