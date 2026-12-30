#include "json.h"
#include "check.h"

#include <stdint.h>
#include <string.h>

/* A tiny deterministic PRNG (xorshift32), not libc's rand(), so this test
 * mutates the exact same sequence of inputs on every run and every
 * platform -- a crash is always reproducible. */
static uint32_t rng_state = 0x1234abcdu;

static uint32_t next_rand(void) {
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

static const char *seeds[] = {
    "null",
    "true",
    "false",
    "0",
    "-123.456e-10",
    "\"hello world\"",
    "\"with \\\"escapes\\\" and \\u0041 and \\ud83d\\ude00\"",
    "[]",
    "[1,2,3]",
    "[1,[2,[3,[4,5]]]]",
    "{}",
    "{\"a\":1}",
    "{\"a\":[1,2,{\"b\":true}],\"c\":null}",
};

#define NUM_ITERS 20000
#define MAX_LEN 512

/* Feeds the parser ~20k byte-level mutations of a handful of valid JSON
 * seeds. There's no assertion on the result beyond "didn't crash, hang or
 * leak" -- that's the point: this backs the claim that json_parse handles
 * any input, not just the inputs the other tests thought to try. A
 * stronger version of the same claim is checked under AddressSanitizer in
 * milestone 7. */
int main(void) {
    char buf[MAX_LEN];

    for (int iter = 0; iter < NUM_ITERS; iter++) {
        const char *seed = seeds[next_rand() % (sizeof(seeds) / sizeof(seeds[0]))];
        size_t len = strlen(seed);
        if (len >= MAX_LEN) {
            len = MAX_LEN - 1;
        }
        memcpy(buf, seed, len);

        int nmutations = 1 + (int)(next_rand() % 5);
        for (int m = 0; m < nmutations && len > 0; m++) {
            size_t pos = next_rand() % len;
            unsigned op = next_rand() % 3;
            if (op == 0) {
                buf[pos] = (char)(next_rand() % 256);
            } else if (op == 1 && len < MAX_LEN - 1) {
                memmove(buf + pos + 1, buf + pos, len - pos);
                buf[pos] = (char)(next_rand() % 256);
                len++;
            } else if (len > 1) {
                memmove(buf + pos, buf + pos + 1, len - pos - 1);
                len--;
            }
        }

        struct json_value *v;
        if (json_parse(buf, len, &v) == 0) {
            json_free(v);
        }
    }

    CHECK(1);
    CHECK_EXIT();
}
