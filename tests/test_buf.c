#include "buf.h"
#include "check.h"

#include <string.h>

int main(void) {
    struct buf b;
    buf_init(&b);
    CHECK(b.len == 0);
    CHECK(b.cap == 0);
    CHECK(b.data == NULL);

    CHECK(buf_append_str(&b, "hello") == 0);
    CHECK(b.len == 5);
    CHECK(memcmp(b.data, "hello", 5) == 0);

    CHECK(buf_append_byte(&b, '!') == 0);
    CHECK(b.len == 6);
    CHECK(b.data[5] == '!');

    /* force growth past the initial capacity */
    for (int i = 0; i < 1000; i++) {
        CHECK(buf_append_str(&b, "x") == 0);
    }
    CHECK(b.len == 1006);
    CHECK(b.cap >= b.len);
    CHECK(memcmp(b.data, "hello!", 6) == 0);

    buf_free(&b);
    CHECK(b.data == NULL);
    CHECK(b.len == 0);
    CHECK(b.cap == 0);

    /* appending zero bytes is a no-op, and works on a fresh buffer */
    struct buf c;
    buf_init(&c);
    CHECK(buf_append(&c, "", 0) == 0);
    CHECK(c.len == 0);
    CHECK(c.data == NULL);
    buf_free(&c);

    CHECK_EXIT();
}
