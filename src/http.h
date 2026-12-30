#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>

#include "buf.h"

#define HTTP_MAX_HEADERS 64
#define HTTP_MAX_HEAD_SIZE 8192        /* request line + headers; over this is 431 */
#define HTTP_MAX_BODY_SIZE (1u << 20)  /* 1 MiB; over this is 413 */
#define HTTP_READ_TIMEOUT_MS 10000     /* default overall deadline for one request; over this is 408 */

/* Points into someone else's bytes; never owns or copies them. */
struct slice {
    const char *p;
    size_t len;
};

struct http_header {
    struct slice name;
    struct slice value;
};

struct http_request {
    char *raw; /* owns the full head + body bytes */
    size_t raw_len;

    struct slice method;
    struct slice path;  /* decoded is out of scope; this is the raw path */
    struct slice query; /* everything after '?', empty slice if none */
    int minor;          /* 0 for HTTP/1.0, 1 for HTTP/1.1 */

    struct http_header headers[HTTP_MAX_HEADERS];
    size_t nheaders;

    const char *body; /* points into raw; NULL if there is no body */
    size_t body_len;
};

struct http_response {
    int status;
    const char *reason;  /* NULL picks the standard reason phrase for status */
    char location[128];  /* empty string means no Location header */
    char allow[64];      /* empty string means no Allow header, e.g. "GET, POST" */
    struct buf body;      /* response body bytes; caller owns and must free */
};

/* Parses the request line and headers out of `head` (the bytes up to but
 * not including the blank line that ends them). Pure: makes no syscalls,
 * every slice in `req` points into `head`. Returns 0 on success, or an
 * HTTP status code to send back (400 or 431) on failure. */
int http_parse_head(const char *head, size_t head_len, struct http_request *req);

/* Case-insensitive header lookup. Returns NULL if `name` isn't present. */
const struct http_header *http_get_header(const struct http_request *req, const char *name);

void http_response_init(struct http_response *resp);
void http_response_free(struct http_response *resp);

/* Serializes the status line, standard headers and body into `out`.
 * Returns 0 on success, -1 on allocation failure. */
int http_write_response(const struct http_response *resp, int minor, struct buf *out);

/* Reads one full request (head and body) from `fd` into `req`, which owns
 * the memory it allocates, within `timeout_ms` of the first byte not
 * arriving (see HTTP_READ_TIMEOUT_MS for the usual default). On success
 * returns 0. On a protocol problem, returns the HTTP status to send back
 * and close the connection (400, 408, 413, 431 or 501) -- `req` is not
 * populated and must not be freed. On a hard I/O error (the peer is
 * gone), returns -1 and sends nothing. */
int http_read_request(int fd, int timeout_ms, struct http_request *req);

void http_request_free(struct http_request *req);

/* Loops send() until all `n` bytes are sent or a hard error occurs.
 * Returns 0 on success, -1 on failure. A SIGPIPE from a reset peer is
 * suppressed with MSG_NOSIGNAL, not left to kill the process. */
int send_all(int fd, const void *data, size_t n);

#endif
