#include "server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "buf.h"
#include "http.h"
#include "notes.h"
#include "pool.h"
#include "router.h"

#define LISTEN_BACKLOG 128

int server_listen(const struct server_config *cfg) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }

    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0) {
        perror("setsockopt(SO_REUSEADDR)");
        close(fd);
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)cfg->port);
    if (inet_pton(AF_INET, cfg->bind_addr, &addr.sin_addr) != 1) {
        fprintf(stderr, "bad bind address '%s'\n", cfg->bind_addr);
        close(fd);
        return -1;
    }

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("bind");
        close(fd);
        return -1;
    }

    if (listen(fd, LISTEN_BACKLOG) != 0) {
        perror("listen");
        close(fd);
        return -1;
    }

    return fd;
}

static void health_handler(const struct http_request *req, const struct slice *params,
                            struct http_response *resp, void *ctx) {
    (void)req;
    (void)params;
    (void)ctx;
    resp->status = 200;
    buf_append_str(&resp->body, "{\"status\":\"ok\"}");
}

static void build_router(struct router *r) {
    router_init(r);
    router_add(r, "GET", "/health", health_handler);
    router_add(r, "GET", "/api/notes", notes_list);
    router_add(r, "POST", "/api/notes", notes_create);
    router_add(r, "GET", "/api/notes/{id}", notes_get);
    router_add(r, "PUT", "/api/notes/{id}", notes_update);
    router_add(r, "DELETE", "/api/notes/{id}", notes_delete);
}

#define LINGER_DRAIN_MS 1000

/* Closes without letting an early response (e.g. a 413 sent before the
 * client finishes uploading) race a TCP RST: shutting the write side down
 * and draining the client's remaining input first gives those bytes
 * somewhere to land instead of resetting the connection. Blocks for up to
 * LINGER_DRAIN_MS, so it's only safe off the accept loop -- a worker
 * thread can afford to wait, the accept loop must never block. */
static void lingering_close(int fd) {
    shutdown(fd, SHUT_WR);

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    char discard[4096];
    for (;;) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000
                         + (now.tv_nsec - start.tv_nsec) / 1000000;
        long remaining_ms = LINGER_DRAIN_MS - elapsed_ms;
        if (remaining_ms <= 0) {
            break;
        }
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        if (poll(&pfd, 1, (int)remaining_ms) <= 0) {
            break; /* timeout or error */
        }
        ssize_t r = recv(fd, discard, sizeof(discard), 0);
        if (r <= 0) {
            break; /* EOF or error */
        }
    }
    close(fd);
}

/* Non-blocking variant for the accept loop itself (send_busy_response),
 * which must never stall waiting on a client. Best-effort and bounded. */
static void lingering_close_nonblocking(int fd) {
    shutdown(fd, SHUT_WR);
    char discard[256];
    for (int i = 0; i < 4; i++) {
        ssize_t r = recv(fd, discard, sizeof(discard), MSG_DONTWAIT);
        if (r <= 0) {
            break;
        }
    }
    close(fd);
}

static void handle_connection(int fd, const struct router *r, void *ctx, int read_timeout_ms) {
    struct http_request req;
    int status = http_read_request(fd, read_timeout_ms, &req);

    if (status == -1) {
        close(fd); /* the client is gone; there's no one to send to */
        return;
    }

    struct http_response resp;
    http_response_init(&resp);
    int minor = 1;

    if (status != 0) {
        resp.status = status;
        buf_append_str(&resp.body, "{\"error\":\"bad request\"}");
    } else {
        minor = req.minor;
        router_dispatch(r, &req, &resp, ctx);
        http_request_free(&req);
    }

    struct buf out;
    buf_init(&out);
    if (http_write_response(&resp, minor, &out) == 0) {
        send_all(fd, out.data, out.len);
    }
    buf_free(&out);
    http_response_free(&resp);

    lingering_close(fd);
}

/* What each worker thread gets handed for its whole lifetime: the
 * (shared, read-only after startup) router and that worker's own store. */
struct worker_ctx {
    const struct router *router;
    struct notes_store *store;
    int read_timeout_ms;
};

static void run_job(int fd, void *ctx_) {
    struct worker_ctx *ctx = ctx_;
    handle_connection(fd, ctx->router, ctx->store, ctx->read_timeout_ms);
}

/* Sent from the main thread itself, never a worker -- the queue being
 * full means every worker is busy, so this has to stay cheap enough to
 * not stall the accept loop. */
static void send_busy_response(int fd) {
    struct http_response resp;
    http_response_init(&resp);
    resp.status = 503;
    buf_append_str(&resp.body, "{\"error\":\"server busy\"}");

    struct buf out;
    buf_init(&out);
    if (http_write_response(&resp, 1, &out) == 0) {
        send_all(fd, out.data, out.len);
    }
    buf_free(&out);
    http_response_free(&resp);

    lingering_close_nonblocking(fd);
}

void server_run(int listen_fd, int stop_fd, const struct server_config *cfg,
                 struct notes_store *stores) {
    struct router r;
    build_router(&r);

    struct worker_ctx *wctxs = calloc((size_t)cfg->threads, sizeof(*wctxs));
    void **ctx_ptrs = calloc((size_t)cfg->threads, sizeof(*ctx_ptrs));
    if (!wctxs || !ctx_ptrs) {
        perror("calloc");
        free(wctxs);
        free(ctx_ptrs);
        return;
    }
    for (int i = 0; i < cfg->threads; i++) {
        wctxs[i].router = &r;
        wctxs[i].store = &stores[i];
        wctxs[i].read_timeout_ms = cfg->read_timeout_ms;
        ctx_ptrs[i] = &wctxs[i];
    }

    struct pool *p = pool_create((size_t)cfg->threads, (size_t)cfg->queue_cap, run_job, ctx_ptrs);
    if (!p) {
        free(wctxs);
        free(ctx_ptrs);
        return;
    }

    struct pollfd pfds[2] = {
        {.fd = listen_fd, .events = POLLIN, .revents = 0},
        {.fd = stop_fd, .events = POLLIN, .revents = 0},
    };

    for (;;) {
        int pr = poll(pfds, 2, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll");
            continue;
        }
        if (pfds[1].revents & POLLIN) {
            break; /* the stop pipe has a byte: shutting down */
        }
        if (!(pfds[0].revents & POLLIN)) {
            continue;
        }

        /* listen_fd is non-blocking, so this drains every connection
         * poll just told us about without risking a block on the next
         * one that never arrives. */
        for (;;) {
            struct sockaddr_in peer;
            socklen_t peer_len = sizeof(peer);
            int fd = accept(listen_fd, (struct sockaddr *)&peer, &peer_len);
            if (fd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                if (errno == EINTR) {
                    continue;
                }
                perror("accept");
                break;
            }
            if (pool_try_submit(p, fd) != 0) {
                send_busy_response(fd);
            }
        }
    }

    pool_shutdown(p); /* drains queued work, joins every worker */
    free(wctxs);
    free(ctx_ptrs);
}
