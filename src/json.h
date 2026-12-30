#ifndef JSON_H
#define JSON_H

#include <stddef.h>

#include "buf.h"

#define JSON_MAX_DEPTH 64

enum json_type { JSON_NULL, JSON_BOOL, JSON_NUMBER, JSON_STRING, JSON_ARRAY, JSON_OBJECT };

struct json_value;

struct json_member {
    char *key;
    size_t key_len;
    struct json_value *value;
};

struct json_value {
    enum json_type type;
    union {
        int boolean;
        double number;
        struct {
            char *data; /* decoded UTF-8 bytes; not null-terminated, carries its own length */
            size_t len;
        } string;
        struct {
            struct json_value **items;
            size_t n;
            size_t cap;
        } array;
        struct {
            struct json_member *members;
            size_t n;
            size_t cap;
        } object;
    } u;
};

/* Parses one JSON value from data[0..len). Strict RFC 8259: rejects leading
 * zeros, a bare '+', ".5", "1." and non-finite/overflowing numbers; requires
 * raw string bytes to be valid UTF-8; decodes \uXXXX escapes including
 * surrogate pairs and rejects lone surrogates; caps object/array nesting at
 * JSON_MAX_DEPTH; and rejects anything but whitespace after the value.
 * Returns 0 and sets *out to a malloc'd tree the caller must json_free(),
 * or -1 on any violation, leaving *out untouched. */
int json_parse(const char *data, size_t len, struct json_value **out);

void json_free(struct json_value *v);

/* Serializes v into out, escaping '"', '\\' and control characters as
 * \u00XX and printing integral numbers without a trailing ".0". Returns 0
 * on success, -1 on allocation failure. */
int json_write(const struct json_value *v, struct buf *out);

/* Returns the first member of object v named key, or NULL. v must be
 * JSON_OBJECT. */
struct json_value *json_object_get(const struct json_value *v, const char *key);

#endif
