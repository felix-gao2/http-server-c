#include "router.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int slice_eq_str(struct slice s, const char *str) {
    size_t n = strlen(str);
    return s.len == n && memcmp(s.p, str, n) == 0;
}

/* Splits `path` on '/', dropping empty segments -- so "/", "", "/a/" and
 * "/a//b" all behave sensibly. Returns 0 on success, -1 if there are more
 * than `max_segs` segments (never matches anything we'd register, so the
 * caller treats that the same as "no route matched"). */
static int split_path(const char *path, size_t path_len, struct slice *segs, size_t max_segs,
                       size_t *nsegs) {
    *nsegs = 0;
    size_t i = 0;
    while (i < path_len) {
        if (path[i] == '/') {
            i++;
            continue;
        }
        size_t start = i;
        while (i < path_len && path[i] != '/') {
            i++;
        }
        if (*nsegs >= max_segs) {
            return -1;
        }
        segs[*nsegs].p = path + start;
        segs[*nsegs].len = i - start;
        (*nsegs)++;
    }
    return 0;
}

static int is_param_segment(struct slice s) {
    return s.len >= 2 && s.p[0] == '{' && s.p[s.len - 1] == '}';
}

/* Segment-by-segment match of a request path against a pattern, capturing
 * `{name}` segments into `params` in pattern order. Returns 1 on a match,
 * 0 otherwise (including a segment-count mismatch). */
static int path_matches(const struct slice *psegs, size_t pcount, const struct slice *rsegs,
                         size_t rcount, struct slice *params, size_t max_params,
                         size_t *nparams) {
    if (pcount != rcount) {
        return 0;
    }
    *nparams = 0;
    for (size_t i = 0; i < pcount; i++) {
        if (is_param_segment(psegs[i])) {
            if (*nparams >= max_params) {
                return 0; /* a registered pattern with too many {params}; never matches */
            }
            params[*nparams] = rsegs[i];
            (*nparams)++;
        } else if (psegs[i].len != rsegs[i].len ||
                   memcmp(psegs[i].p, rsegs[i].p, psegs[i].len) != 0) {
            return 0;
        }
    }
    return 1;
}

void router_init(struct router *r) {
    r->nroutes = 0;
}

void router_add(struct router *r, const char *method, const char *pattern, http_handler handler) {
    assert(r->nroutes < ROUTER_MAX_ROUTES);
    r->routes[r->nroutes].method = method;
    r->routes[r->nroutes].pattern = pattern;
    r->routes[r->nroutes].handler = handler;
    r->nroutes++;
}

void router_dispatch(const struct router *r, const struct http_request *req,
                      struct http_response *resp, void *ctx) {
    struct slice rsegs[ROUTER_MAX_SEGMENTS];
    size_t rcount;
    if (split_path(req->path.p, req->path.len, rsegs, ROUTER_MAX_SEGMENTS, &rcount) != 0) {
        resp->status = 404;
        buf_append_str(&resp->body, "{\"error\":\"not found\"}");
        return;
    }

    char allowed[64];
    size_t allowed_len = 0;
    int path_matched_any = 0;

    for (size_t i = 0; i < r->nroutes; i++) {
        const struct router_route *route = &r->routes[i];

        struct slice psegs[ROUTER_MAX_SEGMENTS];
        size_t pcount;
        if (split_path(route->pattern, strlen(route->pattern), psegs, ROUTER_MAX_SEGMENTS,
                        &pcount) != 0) {
            continue; /* a malformed registered pattern; can't match, skip it */
        }

        struct slice params[ROUTER_MAX_PARAMS];
        size_t nparams;
        if (!path_matches(psegs, pcount, rsegs, rcount, params, ROUTER_MAX_PARAMS, &nparams)) {
            continue;
        }
        path_matched_any = 1;

        if (slice_eq_str(req->method, route->method)) {
            route->handler(req, params, resp, ctx);
            return;
        }

        size_t mlen = strlen(route->method);
        size_t sep_len = allowed_len > 0 ? 2 : 0; /* ", " between entries */
        if (allowed_len + sep_len + mlen < sizeof(allowed)) {
            if (sep_len > 0) {
                memcpy(allowed + allowed_len, ", ", 2);
                allowed_len += 2;
            }
            memcpy(allowed + allowed_len, route->method, mlen);
            allowed_len += mlen;
        }
    }

    if (path_matched_any) {
        resp->status = 405;
        allowed[allowed_len] = '\0';
        snprintf(resp->allow, sizeof(resp->allow), "%s", allowed);
        buf_append_str(&resp->body, "{\"error\":\"method not allowed\"}");
        return;
    }

    resp->status = 404;
    buf_append_str(&resp->body, "{\"error\":\"not found\"}");
}
