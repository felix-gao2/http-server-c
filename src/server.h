#ifndef SERVER_H
#define SERVER_H

#include "notes.h"

struct server_config {
    const char *bind_addr;
    int port;
    int threads;         /* worker threads in the pool */
    int queue_cap;       /* max accepted connections waiting for a worker */
    int read_timeout_ms; /* overall deadline for reading one request */
};

/* Creates, binds and listens on a non-blocking TCP socket. Returns the
 * fd, or -1 on error (after printing why to stderr). */
int server_listen(const struct server_config *cfg);

/* Runs the accept loop on a pool of cfg->threads worker threads sharing a
 * queue of cfg->queue_cap pending connections. `stores` must have
 * cfg->threads elements, each already open -- worker i always handles its
 * connections on stores[i], never sharing it with another thread. Polls
 * `listen_fd` alongside `stop_fd`; a byte becoming readable on `stop_fd`
 * (written by a signal handler) stops accepting, drains every connection
 * already queued or in flight, and returns. */
void server_run(int listen_fd, int stop_fd, const struct server_config *cfg,
                 struct notes_store *stores);

#endif
