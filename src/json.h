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

/* Builders for constructing a tree to hand to json_write, e.g. an API
 * response. json_new_string copies data[0..len); the caller's bytes don't
 * need to outlive the call. Each returns NULL on allocation failure. */
struct json_value *json_new_null(void);
struct json_value *json_new_bool(int b);
struct json_value *json_new_number(double n);
struct json_value *json_new_string(const char *data, size_t len);
struct json_value *json_new_array(void);
struct json_value *json_new_object(void);

/* Appends item to an array made with json_new_array(); item is now owned
 * by arr. Returns 0 on success, -1 on allocation failure, in which case
 * item is still the caller's to free. */
int json_array_append(struct json_value *arr, struct json_value *item);

/* Sets key on an object made with json_new_object(), copying key; item is
 * now owned by obj. Returns 0 on success, -1 on allocation failure, in
 * which case item is still the caller's to free. */
int json_object_set(struct json_value *obj, const char *key, struct json_value *item);

#endif
