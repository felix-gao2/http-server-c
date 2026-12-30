#include "buf.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void buf_init(struct buf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void buf_free(struct buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

int buf_reserve(struct buf *b, size_t extra) {
    if (extra > SIZE_MAX - b->len) {
        return -1;
    }
    size_t need = b->len + extra;
    if (need <= b->cap) {
        return 0;
    }

    size_t new_cap = b->cap ? b->cap : 64;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = need;
            break;
        }
        new_cap *= 2;
    }

    char *p = realloc(b->data, new_cap);
    if (!p) {
        return -1;
    }
    b->data = p;
    b->cap = new_cap;
    return 0;
}

int buf_append(struct buf *b, const void *data, size_t n) {
    if (n == 0) {
        return 0;
    }
    if (buf_reserve(b, n) != 0) {
        return -1;
    }
    memcpy(b->data + b->len, data, n);
    b->len += n;
    return 0;
}

int buf_append_byte(struct buf *b, char c) {
    return buf_append(b, &c, 1);
}

int buf_append_str(struct buf *b, const char *s) {
    return buf_append(b, s, strlen(s));
}
