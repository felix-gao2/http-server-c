#ifndef BUF_H
#define BUF_H

#include <stddef.h>

/* A growable byte buffer. Used by the HTTP and JSON code to build output
 * without knowing its final size up front. Not null-terminated; callers
 * that need a C string append a trailing '\0' themselves. */
struct buf {
    char *data;
    size_t len;
    size_t cap;
};

void buf_init(struct buf *b);
void buf_free(struct buf *b);

/* Ensure room for at least `extra` more bytes past the current length.
 * Returns 0 on success, -1 on allocation failure or overflow. */
int buf_reserve(struct buf *b, size_t extra);

int buf_append(struct buf *b, const void *data, size_t n);
int buf_append_byte(struct buf *b, char c);
int buf_append_str(struct buf *b, const char *s);

#endif
