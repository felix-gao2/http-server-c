#ifndef SERVER_H
#define SERVER_H

#include <signal.h>

struct server_config {
    const char *bind_addr;
    int port;
};

/* Creates, binds and listens on a TCP socket. Returns the fd, or -1 on
 * error (after printing why to stderr). */
int server_listen(const struct server_config *cfg);

/* Single-threaded accept loop: one connection at a time, start to finish.
 * The thread pool replaces this in a later milestone. Runs until `*stop`
 * is non-zero; a signal handler sets it and, because it's installed
 * without SA_RESTART, accept() wakes up with EINTR so the loop notices.
 * `ctx` is handed to every route handler, e.g. the notes store. */
void server_run(int listen_fd, volatile sig_atomic_t *stop, void *ctx);

#endif
