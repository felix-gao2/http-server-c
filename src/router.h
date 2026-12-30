#ifndef ROUTER_H
#define ROUTER_H

#include <stddef.h>

#include "http.h"

#define ROUTER_MAX_ROUTES 32
#define ROUTER_MAX_SEGMENTS 8
#define ROUTER_MAX_PARAMS 4

/* `params` holds one slice per `{name}` segment in the matched route's
 * pattern, in the order they appear in the pattern -- a handler knows its
 * own pattern, so it knows how many to expect and what each one means.
 * `ctx` is whatever the caller passed to router_dispatch, e.g. a worker's
 * database connection. */
typedef void (*http_handler)(const struct http_request *req, const struct slice *params,
                              struct http_response *resp, void *ctx);

struct router_route {
    const char *method;  /* e.g. "GET"; compared case-sensitively */
    const char *pattern;  /* e.g. "/api/notes/{id}" */
    http_handler handler;
};

struct router {
    struct router_route routes[ROUTER_MAX_ROUTES];
    size_t nroutes;
};

void router_init(struct router *r);

/* Registers a route. `method` and `pattern` must outlive the router --
 * pass string literals. Routing is set up once at startup from our own
 * code, so a mistake here (too many routes) is a programming error, not
 * something to recover from at runtime: it aborts via assert(). */
void router_add(struct router *r, const char *method, const char *pattern, http_handler handler);

/* Finds the route whose pattern matches req->path and whose method
 * matches req->method, and calls its handler. If a pattern matches but no
 * route for that method does, fills `resp` with 405 and an Allow header
 * listing every method that pattern does support. If no pattern matches
 * at all, fills `resp` with 404. */
void router_dispatch(const struct router *r, const struct http_request *req,
                      struct http_response *resp, void *ctx);

#endif
