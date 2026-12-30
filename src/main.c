#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "db.h"
#include "notes.h"
#include "server.h"

/* The write end of the self-pipe server_run polls alongside the listen
 * socket. A signal handler can't safely touch anything but a global, so
 * this is set once before the handler is installed and never again. */
static int g_stop_write_fd = -1;

static void on_stop_signal(int signum) {
    (void)signum;
    char byte = 0;
    ssize_t written = write(g_stop_write_fd, &byte, 1);
    (void)written; /* best effort; a second signal finding the pipe full still wakes the poll */
}

struct config {
    char bind_addr[64];
    int port;
    char db_path[256];
    int threads;
    int queue_cap;
    int read_timeout_ms;
};

static void usage(const char *prog) {
    fprintf(stderr,
            "usage: %s [-b addr] [-p port] [-d db_path] [-t threads] [-q queue_cap] [-r read_timeout_ms]\n"
            "  -b  bind address (default 127.0.0.1)\n"
            "  -p  port, 1-65535 (default 8080)\n"
            "  -d  sqlite database path (default notes.db)\n"
            "  -t  worker threads, 1-128 (default 4)\n"
            "  -q  max queued connections, 1-4096 (default 64)\n"
            "  -r  request read timeout in ms, 100-600000 (default 10000)\n",
            prog);
}

/* Parses a base-10 integer, rejecting empty strings, trailing junk and
 * anything outside [lo, hi]. Returns 0 on success. */
static int parse_int(const char *s, long lo, long hi, long *out) {
    if (!s || !*s) {
        return -1;
    }
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        return -1;
    }
    if (v < lo || v > hi) {
        return -1;
    }
    *out = v;
    return 0;
}

int main(int argc, char **argv) {
    struct config cfg;
    snprintf(cfg.bind_addr, sizeof(cfg.bind_addr), "%s", "127.0.0.1");
    cfg.port = 8080;
    snprintf(cfg.db_path, sizeof(cfg.db_path), "%s", "notes.db");
    cfg.threads = 4;
    cfg.queue_cap = 64;
    cfg.read_timeout_ms = HTTP_READ_TIMEOUT_MS;

    int opt;
    long v;
    while ((opt = getopt(argc, argv, "b:p:d:t:q:r:h")) != -1) {
        switch (opt) {
        case 'b':
            snprintf(cfg.bind_addr, sizeof(cfg.bind_addr), "%s", optarg);
            break;
        case 'p':
            if (parse_int(optarg, 1, 65535, &v) != 0) {
                fprintf(stderr, "%s: bad port '%s'\n", argv[0], optarg);
                usage(argv[0]);
                return 1;
            }
            cfg.port = (int)v;
            break;
        case 'd':
            snprintf(cfg.db_path, sizeof(cfg.db_path), "%s", optarg);
            break;
        case 't':
            if (parse_int(optarg, 1, 128, &v) != 0) {
                fprintf(stderr, "%s: bad thread count '%s'\n", argv[0], optarg);
                usage(argv[0]);
                return 1;
            }
            cfg.threads = (int)v;
            break;
        case 'q':
            if (parse_int(optarg, 1, 4096, &v) != 0) {
                fprintf(stderr, "%s: bad queue size '%s'\n", argv[0], optarg);
                usage(argv[0]);
                return 1;
            }
            cfg.queue_cap = (int)v;
            break;
        case 'r':
            if (parse_int(optarg, 100, 600000, &v) != 0) {
                fprintf(stderr, "%s: bad read timeout '%s'\n", argv[0], optarg);
                usage(argv[0]);
                return 1;
            }
            cfg.read_timeout_ms = (int)v;
            break;
        case 'h':
            usage(argv[0]);
            return 0;
        default:
            usage(argv[0]);
            return 1;
        }
    }

    if (optind < argc) {
        fprintf(stderr, "%s: unexpected argument '%s'\n", argv[0], argv[optind]);
        usage(argv[0]);
        return 1;
    }

    int stop_pipe[2];
    if (pipe(stop_pipe) != 0) {
        perror("pipe");
        return 1;
    }
    if (fcntl(stop_pipe[0], F_SETFL, O_NONBLOCK) != 0 ||
        fcntl(stop_pipe[1], F_SETFL, O_NONBLOCK) != 0) {
        perror("fcntl");
        close(stop_pipe[0]);
        close(stop_pipe[1]);
        return 1;
    }
    g_stop_write_fd = stop_pipe[1];

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN); /* a client that resets the connection must not kill us */

    struct server_config scfg = {
        .bind_addr = cfg.bind_addr,
        .port = cfg.port,
        .threads = cfg.threads,
        .queue_cap = cfg.queue_cap,
        .read_timeout_ms = cfg.read_timeout_ms,
    };
    int listen_fd = server_listen(&scfg);
    if (listen_fd < 0) {
        close(stop_pipe[0]);
        close(stop_pipe[1]);
        return 1;
    }

    /* Creates the schema (idempotent) on its own short-lived connection,
     * so the long-lived ones below never race it. */
    sqlite3 *schema_db;
    if (db_open(cfg.db_path, &schema_db) != 0 || db_init_schema(schema_db) != 0) {
        close(listen_fd);
        return 1;
    }
    sqlite3_close(schema_db);

    if (!sqlite3_threadsafe()) {
        fprintf(stderr, "%s: sqlite3 was built without thread support\n", argv[0]);
        close(listen_fd);
        close(stop_pipe[0]);
        close(stop_pipe[1]);
        return 1;
    }

    /* One connection per worker thread: no lock around SQLite, no two
     * threads ever stepping the same prepared statement. */
    struct notes_store *stores = calloc((size_t)cfg.threads, sizeof(*stores));
    if (!stores) {
        perror("calloc");
        close(listen_fd);
        close(stop_pipe[0]);
        close(stop_pipe[1]);
        return 1;
    }
    int opened = 0;
    for (; opened < cfg.threads; opened++) {
        if (notes_store_open(cfg.db_path, &stores[opened]) != 0) {
            break;
        }
    }
    if (opened < cfg.threads) {
        for (int i = 0; i < opened; i++) {
            notes_store_close(&stores[i]);
        }
        free(stores);
        close(listen_fd);
        close(stop_pipe[0]);
        close(stop_pipe[1]);
        return 1;
    }

    printf("http-server-c: listening on %s:%d (db=%s; threads=%d, queue=%d)\n",
           cfg.bind_addr, cfg.port, cfg.db_path, cfg.threads, cfg.queue_cap);

    server_run(listen_fd, stop_pipe[0], &scfg, stores);

    for (int i = 0; i < cfg.threads; i++) {
        notes_store_close(&stores[i]);
    }
    free(stores);
    close(stop_pipe[0]);
    close(stop_pipe[1]);
    close(listen_fd);
    printf("http-server-c: stopped\n");
    return 0;
}
