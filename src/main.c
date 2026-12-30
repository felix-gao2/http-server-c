#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct config {
    char bind_addr[64];
    int port;
    char db_path[256];
    int threads;
    int queue_cap;
};

static void usage(const char *prog) {
    fprintf(stderr,
            "usage: %s [-b addr] [-p port] [-d db_path] [-t threads] [-q queue_cap]\n"
            "  -b  bind address (default 127.0.0.1)\n"
            "  -p  port, 1-65535 (default 8080)\n"
            "  -d  sqlite database path (default notes.db)\n"
            "  -t  worker threads, 1-128 (default 4)\n"
            "  -q  max queued connections, 1-4096 (default 64)\n",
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

    int opt;
    long v;
    while ((opt = getopt(argc, argv, "b:p:d:t:q:h")) != -1) {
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

    printf("http-server-c: bind=%s port=%d db=%s threads=%d queue=%d\n",
           cfg.bind_addr, cfg.port, cfg.db_path, cfg.threads, cfg.queue_cap);
    printf("not yet listening -- the accept loop lands in milestone 2\n");
    return 0;
}
