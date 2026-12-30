#ifndef CHECK_H
#define CHECK_H

/* A tiny test helper, no libraries beyond libc. Each test file is its own
 * standalone executable with its own main(), so the statics below are
 * file-scoped and never collide across tests. */

#include <stdio.h>

static int check_total = 0;
static int check_failed = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        check_total++;                                                    \
        if (!(cond)) {                                                    \
            check_failed++;                                               \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                  \
    } while (0)

#define CHECK_EXIT()                                                      \
    do {                                                                  \
        fprintf(stderr, "%s: %d/%d checks passed\n", __FILE__,            \
                check_total - check_failed, check_total);                 \
        return check_failed ? 1 : 0;                                      \
    } while (0)

#endif
