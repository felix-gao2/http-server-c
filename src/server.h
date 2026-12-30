#ifndef SERVER_H
#define SERVER_H

struct server_config {
    const char *bind_addr;
    int port;
};

/* Creates, binds and listens on a non-blocking TCP socket. Returns the
 * fd, or -1 on error (after printing why to stderr). */
int server_listen(const struct server_config *cfg);

/* Single-threaded accept loop: one connection at a time, start to finish.
 * The thread pool replaces this in a later milestone. Polls `listen_fd`
 * alongside `stop_fd`; a byte becoming readable on `stop_fd` (written by
 * a signal handler) ends the loop. `ctx` is handed to every route
 * handler, e.g. the notes store. */
void server_run(int listen_fd, int stop_fd, void *ctx);

#endif
