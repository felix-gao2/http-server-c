#include "router.h"
#include "check.h"

#include <string.h>

static struct slice last_param;
static int handler_calls;

/* Bound to "/widgets/{id}": knows from its own route that params[0] is
 * the id. */
static void widget_handler(const struct http_request *req, const struct slice *params,
                            struct http_response *resp, void *ctx) {
    (void)req;
    (void)ctx;
    handler_calls++;
    last_param = params[0];
    resp->status = 200;
}

static void ok_handler(const struct http_request *req, const struct slice *params,
                        struct http_response *resp, void *ctx) {
    (void)req;
    (void)params;
    (void)ctx;
    handler_calls++;
    resp->status = 200;
}

static int make_req(const char *raw, struct http_request *req) {
    const char *marker = strstr(raw, "\r\n\r\n");
    size_t head_len = marker ? (size_t)(marker - raw) : strlen(raw);
    return http_parse_head(raw, head_len, req);
}

int main(void) {
    struct router r;
    router_init(&r);
    router_add(&r, "GET", "/widgets/{id}", widget_handler);
    router_add(&r, "GET", "/items", ok_handler);
    router_add(&r, "POST", "/items", ok_handler);

    struct http_request req;
    struct http_response resp;

    /* exact literal match */
    CHECK(make_req("GET /items HTTP/1.1\r\nHost: x\r\n\r\n", &req) == 0);
    http_response_init(&resp);
    handler_calls = 0;
    router_dispatch(&r, &req, &resp, NULL);
    CHECK(resp.status == 200);
    CHECK(handler_calls == 1);
    http_response_free(&resp);

    /* a parameterized segment is captured and handed to the handler */
    CHECK(make_req("GET /widgets/42 HTTP/1.1\r\nHost: x\r\n\r\n", &req) == 0);
    http_response_init(&resp);
    router_dispatch(&r, &req, &resp, NULL);
    CHECK(resp.status == 200);
    CHECK(last_param.len == 2 && memcmp(last_param.p, "42", 2) == 0);
    http_response_free(&resp);

    /* matching path, wrong method: 405 lists every method that path does support */
    CHECK(make_req("DELETE /items HTTP/1.1\r\nHost: x\r\n\r\n", &req) == 0);
    http_response_init(&resp);
    router_dispatch(&r, &req, &resp, NULL);
    CHECK(resp.status == 405);
    CHECK(strcmp(resp.allow, "GET, POST") == 0);
    http_response_free(&resp);

    /* no pattern matches the path at all: 404, no Allow header */
    CHECK(make_req("GET /nope HTTP/1.1\r\nHost: x\r\n\r\n", &req) == 0);
    http_response_init(&resp);
    router_dispatch(&r, &req, &resp, NULL);
    CHECK(resp.status == 404);
    CHECK(resp.allow[0] == '\0');
    http_response_free(&resp);

    /* a parameterized pattern still requires the right segment count */
    CHECK(make_req("GET /widgets HTTP/1.1\r\nHost: x\r\n\r\n", &req) == 0);
    http_response_init(&resp);
    router_dispatch(&r, &req, &resp, NULL);
    CHECK(resp.status == 404);
    http_response_free(&resp);

    CHECK(make_req("GET /widgets/42/extra HTTP/1.1\r\nHost: x\r\n\r\n", &req) == 0);
    http_response_init(&resp);
    router_dispatch(&r, &req, &resp, NULL);
    CHECK(resp.status == 404);
    http_response_free(&resp);

    /* a trailing slash is just an empty segment, dropped, not a mismatch */
    CHECK(make_req("GET /items/ HTTP/1.1\r\nHost: x\r\n\r\n", &req) == 0);
    http_response_init(&resp);
    router_dispatch(&r, &req, &resp, NULL);
    CHECK(resp.status == 200);
    http_response_free(&resp);

    CHECK_EXIT();
}
