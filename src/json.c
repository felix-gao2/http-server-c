#include "json.h"

#include "buf.h"

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct json_parser {
    const char *data;
    size_t len;
    size_t pos;
};

static struct json_value *parse_value(struct json_parser *p, int depth);

static struct json_value *alloc_value(enum json_type type) {
    struct json_value *v = calloc(1, sizeof(*v));
    if (!v) {
        return NULL;
    }
    v->type = type;
    return v;
}

static void skip_ws(struct json_parser *p) {
    while (p->pos < p->len) {
        char c = p->data[p->pos];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
            break;
        }
        p->pos++;
    }
}

static int p_peek(struct json_parser *p, char *c) {
    if (p->pos >= p->len) {
        return 0;
    }
    *c = p->data[p->pos];
    return 1;
}

static int array_push(struct json_value *arr, struct json_value *item) {
    if (arr->u.array.n == arr->u.array.cap) {
        size_t new_cap = arr->u.array.cap ? arr->u.array.cap * 2 : 4;
        struct json_value **items = realloc(arr->u.array.items, new_cap * sizeof(*items));
        if (!items) {
            return -1;
        }
        arr->u.array.items = items;
        arr->u.array.cap = new_cap;
    }
    arr->u.array.items[arr->u.array.n++] = item;
    return 0;
}

/* Takes ownership of `key` (malloc'd by the caller) on success. */
static int object_push(struct json_value *obj, char *key, size_t key_len, struct json_value *item) {
    if (obj->u.object.n == obj->u.object.cap) {
        size_t new_cap = obj->u.object.cap ? obj->u.object.cap * 2 : 4;
        struct json_member *members = realloc(obj->u.object.members, new_cap * sizeof(*members));
        if (!members) {
            return -1;
        }
        obj->u.object.members = members;
        obj->u.object.cap = new_cap;
    }
    struct json_member *m = &obj->u.object.members[obj->u.object.n++];
    m->key = key;
    m->key_len = key_len;
    m->value = item;
    return 0;
}

void json_free(struct json_value *v) {
    if (!v) {
        return;
    }
    switch (v->type) {
        case JSON_STRING:
            free(v->u.string.data);
            break;
        case JSON_ARRAY:
            for (size_t i = 0; i < v->u.array.n; i++) {
                json_free(v->u.array.items[i]);
            }
            free(v->u.array.items);
            break;
        case JSON_OBJECT:
            for (size_t i = 0; i < v->u.object.n; i++) {
                free(v->u.object.members[i].key);
                json_free(v->u.object.members[i].value);
            }
            free(v->u.object.members);
            break;
        case JSON_NULL:
        case JSON_BOOL:
        case JSON_NUMBER:
            break;
    }
    free(v);
}

struct json_value *json_object_get(const struct json_value *v, const char *key) {
    size_t n = strlen(key);
    for (size_t i = 0; i < v->u.object.n; i++) {
        const struct json_member *m = &v->u.object.members[i];
        if (m->key_len == n && memcmp(m->key, key, n) == 0) {
            return m->value;
        }
    }
    return NULL;
}

/* --- UTF-8 --- */

/* Returns the length of the sequence starting with leading byte `b`, or 0
 * if `b` can't start a valid UTF-8 sequence. */
static int utf8_seq_len(unsigned char b) {
    if ((b & 0x80) == 0x00) {
        return 1;
    }
    if ((b & 0xE0) == 0xC0) {
        return 2;
    }
    if ((b & 0xF0) == 0xE0) {
        return 3;
    }
    if ((b & 0xF8) == 0xF0) {
        return 4;
    }
    return 0;
}

/* Validates and decodes one UTF-8 sequence at s[pos], per the Unicode
 * well-formedness table (rejects overlong encodings, encoded surrogates and
 * values past U+10FFFF). Returns the sequence length on success and sets
 * *cp, or 0 if s[pos..) is not valid UTF-8. */
static int utf8_decode(const unsigned char *s, size_t len, size_t pos, uint32_t *cp) {
    if (pos >= len) {
        return 0;
    }
    unsigned char b0 = s[pos];
    int n = utf8_seq_len(b0);
    if (n == 0 || pos + (size_t)n > len) {
        return 0;
    }

    unsigned char lo1 = 0x80, hi1 = 0xBF;
    if (n == 2 && b0 < 0xC2) {
        return 0; /* C0, C1 are always overlong */
    }
    if (n == 3) {
        if (b0 == 0xE0) {
            lo1 = 0xA0;
        } else if (b0 == 0xED) {
            hi1 = 0x9F; /* excludes the D800-DFFF surrogate range */
        }
    } else if (n == 4) {
        if (b0 == 0xF0) {
            lo1 = 0x90;
        } else if (b0 == 0xF4) {
            hi1 = 0x8F; /* caps at U+10FFFF */
        } else if (b0 > 0xF4) {
            return 0;
        }
    }

    uint32_t c;
    switch (n) {
        case 1:
            c = b0;
            break;
        case 2:
            c = (uint32_t)(b0 & 0x1F);
            break;
        case 3:
            c = (uint32_t)(b0 & 0x0F);
            break;
        default:
            c = (uint32_t)(b0 & 0x07);
            break;
    }

    for (int i = 1; i < n; i++) {
        unsigned char b = s[pos + (size_t)i];
        unsigned char lo = (i == 1) ? lo1 : 0x80;
        unsigned char hi = (i == 1) ? hi1 : 0xBF;
        if (b < lo || b > hi) {
            return 0;
        }
        c = (c << 6) | (uint32_t)(b & 0x3F);
    }

    *cp = c;
    return n;
}

static int utf8_encode(uint32_t cp, unsigned char out[4]) {
    if (cp <= 0x7F) {
        out[0] = (unsigned char)cp;
        return 1;
    }
    if (cp <= 0x7FF) {
        out[0] = (unsigned char)(0xC0 | (cp >> 6));
        out[1] = (unsigned char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp <= 0xFFFF) {
        out[0] = (unsigned char)(0xE0 | (cp >> 12));
        out[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (unsigned char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (unsigned char)(0xF0 | (cp >> 18));
    out[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (unsigned char)(0x80 | (cp & 0x3F));
    return 4;
}

/* --- strings --- */

static int hex_val(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static int parse_u4(struct json_parser *p, uint32_t *out) {
    if (p->pos + 4 > p->len) {
        return -1;
    }
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hex_val(p->data[p->pos + (size_t)i]);
        if (h < 0) {
            return -1;
        }
        v = (v << 4) | (uint32_t)h;
    }
    p->pos += 4;
    *out = v;
    return 0;
}

/* Expects p->pos at the opening '"'. On success, *out_data is a malloc'd
 * buffer of *out_len decoded bytes the caller owns; p->pos lands just past
 * the closing '"'. */
static int parse_string_raw(struct json_parser *p, char **out_data, size_t *out_len) {
    p->pos++; /* opening quote */

    struct buf out;
    buf_init(&out);

    for (;;) {
        char c;
        if (!p_peek(p, &c)) {
            buf_free(&out);
            return -1; /* unterminated string */
        }

        if (c == '"') {
            p->pos++;
            break;
        }

        if (c == '\\') {
            p->pos++;
            char esc;
            if (!p_peek(p, &esc)) {
                buf_free(&out);
                return -1;
            }
            switch (esc) {
                case '"':
                case '\\':
                case '/':
                    if (buf_append_byte(&out, esc) != 0) {
                        buf_free(&out);
                        return -1;
                    }
                    p->pos++;
                    break;
                case 'b':
                    if (buf_append_byte(&out, '\b') != 0) {
                        buf_free(&out);
                        return -1;
                    }
                    p->pos++;
                    break;
                case 'f':
                    if (buf_append_byte(&out, '\f') != 0) {
                        buf_free(&out);
                        return -1;
                    }
                    p->pos++;
                    break;
                case 'n':
                    if (buf_append_byte(&out, '\n') != 0) {
                        buf_free(&out);
                        return -1;
                    }
                    p->pos++;
                    break;
                case 'r':
                    if (buf_append_byte(&out, '\r') != 0) {
                        buf_free(&out);
                        return -1;
                    }
                    p->pos++;
                    break;
                case 't':
                    if (buf_append_byte(&out, '\t') != 0) {
                        buf_free(&out);
                        return -1;
                    }
                    p->pos++;
                    break;
                case 'u': {
                    p->pos++;
                    uint32_t cp;
                    if (parse_u4(p, &cp) != 0) {
                        buf_free(&out);
                        return -1;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (p->pos + 2 > p->len || p->data[p->pos] != '\\' ||
                            p->data[p->pos + 1] != 'u') {
                            buf_free(&out);
                            return -1; /* lone high surrogate */
                        }
                        p->pos += 2;
                        uint32_t lo;
                        if (parse_u4(p, &lo) != 0) {
                            buf_free(&out);
                            return -1;
                        }
                        if (lo < 0xDC00 || lo > 0xDFFF) {
                            buf_free(&out);
                            return -1; /* high surrogate without a matching low one */
                        }
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        buf_free(&out);
                        return -1; /* lone low surrogate */
                    }
                    unsigned char enc[4];
                    int n = utf8_encode(cp, enc);
                    if (buf_append(&out, enc, (size_t)n) != 0) {
                        buf_free(&out);
                        return -1;
                    }
                    break;
                }
                default:
                    buf_free(&out);
                    return -1; /* unknown escape */
            }
            continue;
        }

        if ((unsigned char)c < 0x20) {
            buf_free(&out);
            return -1; /* raw control character must be escaped */
        }

        uint32_t cp;
        int n = utf8_decode((const unsigned char *)p->data, p->len, p->pos, &cp);
        if (n == 0) {
            buf_free(&out);
            return -1;
        }
        if (buf_append(&out, p->data + p->pos, (size_t)n) != 0) {
            buf_free(&out);
            return -1;
        }
        p->pos += (size_t)n;
    }

    *out_data = out.data;
    *out_len = out.len;
    return 0;
}

static struct json_value *parse_string_value(struct json_parser *p) {
    char *data;
    size_t len;
    if (parse_string_raw(p, &data, &len) != 0) {
        return NULL;
    }
    struct json_value *v = alloc_value(JSON_STRING);
    if (!v) {
        free(data);
        return NULL;
    }
    v->u.string.data = data;
    v->u.string.len = len;
    return v;
}

/* --- numbers --- */

#define JSON_MAX_NUMBER_LEN 320

static int is_digit(char c) {
    return c >= '0' && c <= '9';
}

static struct json_value *parse_number(struct json_parser *p) {
    const char *d = p->data;
    size_t len = p->len;
    size_t start = p->pos;
    size_t i = start;

    if (i < len && d[i] == '-') {
        i++;
    }

    if (i >= len || !is_digit(d[i])) {
        return NULL;
    }
    if (d[i] == '0') {
        i++;
    } else {
        while (i < len && is_digit(d[i])) {
            i++;
        }
    }

    if (i < len && d[i] == '.') {
        if (i + 1 >= len || !is_digit(d[i + 1])) {
            return NULL;
        }
        i += 2;
        while (i < len && is_digit(d[i])) {
            i++;
        }
    }

    if (i < len && (d[i] == 'e' || d[i] == 'E')) {
        size_t j = i + 1;
        if (j < len && (d[j] == '+' || d[j] == '-')) {
            j++;
        }
        if (j >= len || !is_digit(d[j])) {
            return NULL;
        }
        i = j + 1;
        while (i < len && is_digit(d[i])) {
            i++;
        }
    }

    size_t numlen = i - start;
    if (numlen == 0 || numlen >= JSON_MAX_NUMBER_LEN) {
        return NULL;
    }

    char tmp[JSON_MAX_NUMBER_LEN];
    memcpy(tmp, d + start, numlen);
    tmp[numlen] = '\0';

    errno = 0;
    char *end;
    double val = strtod(tmp, &end);
    if (end != tmp + numlen || errno == ERANGE || !isfinite(val)) {
        return NULL;
    }

    struct json_value *v = alloc_value(JSON_NUMBER);
    if (!v) {
        return NULL;
    }
    v->u.number = val;
    p->pos = i;
    return v;
}

/* --- literals, arrays, objects --- */

static struct json_value *parse_literal(struct json_parser *p, const char *lit, enum json_type type,
                                         int bool_val) {
    size_t n = strlen(lit);
    if (p->pos + n > p->len || memcmp(p->data + p->pos, lit, n) != 0) {
        return NULL;
    }
    struct json_value *v = alloc_value(type);
    if (!v) {
        return NULL;
    }
    if (type == JSON_BOOL) {
        v->u.boolean = bool_val;
    }
    p->pos += n;
    return v;
}

static struct json_value *parse_array(struct json_parser *p, int depth) {
    if (depth > JSON_MAX_DEPTH) {
        return NULL;
    }
    p->pos++; /* '[' */
    struct json_value *v = alloc_value(JSON_ARRAY);
    if (!v) {
        return NULL;
    }

    skip_ws(p);
    char c;
    if (p_peek(p, &c) && c == ']') {
        p->pos++;
        return v;
    }

    for (;;) {
        struct json_value *item = parse_value(p, depth + 1);
        if (!item) {
            json_free(v);
            return NULL;
        }
        if (array_push(v, item) != 0) {
            json_free(item);
            json_free(v);
            return NULL;
        }

        skip_ws(p);
        if (!p_peek(p, &c)) {
            json_free(v);
            return NULL;
        }
        if (c == ',') {
            p->pos++;
            skip_ws(p);
            continue;
        }
        if (c == ']') {
            p->pos++;
            break;
        }
        json_free(v);
        return NULL;
    }
    return v;
}

static struct json_value *parse_object(struct json_parser *p, int depth) {
    if (depth > JSON_MAX_DEPTH) {
        return NULL;
    }
    p->pos++; /* '{' */
    struct json_value *v = alloc_value(JSON_OBJECT);
    if (!v) {
        return NULL;
    }

    skip_ws(p);
    char c;
    if (p_peek(p, &c) && c == '}') {
        p->pos++;
        return v;
    }

    for (;;) {
        skip_ws(p);
        if (!p_peek(p, &c) || c != '"') {
            json_free(v);
            return NULL;
        }
        char *key;
        size_t key_len;
        if (parse_string_raw(p, &key, &key_len) != 0) {
            json_free(v);
            return NULL;
        }

        skip_ws(p);
        if (!p_peek(p, &c) || c != ':') {
            free(key);
            json_free(v);
            return NULL;
        }
        p->pos++;

        struct json_value *item = parse_value(p, depth + 1);
        if (!item) {
            free(key);
            json_free(v);
            return NULL;
        }

        if (object_push(v, key, key_len, item) != 0) {
            free(key);
            json_free(item);
            json_free(v);
            return NULL;
        }

        skip_ws(p);
        if (!p_peek(p, &c)) {
            json_free(v);
            return NULL;
        }
        if (c == ',') {
            p->pos++;
            continue;
        }
        if (c == '}') {
            p->pos++;
            break;
        }
        json_free(v);
        return NULL;
    }
    return v;
}

static struct json_value *parse_value(struct json_parser *p, int depth) {
    skip_ws(p);
    char c;
    if (!p_peek(p, &c)) {
        return NULL;
    }
    switch (c) {
        case '"':
            return parse_string_value(p);
        case '{':
            return parse_object(p, depth);
        case '[':
            return parse_array(p, depth);
        case 't':
            return parse_literal(p, "true", JSON_BOOL, 1);
        case 'f':
            return parse_literal(p, "false", JSON_BOOL, 0);
        case 'n':
            return parse_literal(p, "null", JSON_NULL, 0);
        default:
            if (c == '-' || is_digit(c)) {
                return parse_number(p);
            }
            return NULL;
    }
}

int json_parse(const char *data, size_t len, struct json_value **out) {
    struct json_parser p = {data, len, 0};
    struct json_value *v = parse_value(&p, 0);
    if (!v) {
        return -1;
    }
    skip_ws(&p);
    if (p.pos != p.len) {
        json_free(v);
        return -1;
    }
    *out = v;
    return 0;
}

static int write_string_escaped(const char *s, size_t len, struct buf *out) {
    if (buf_append_byte(out, '"') != 0) {
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            char esc[2] = {'\\', (char)c};
            if (buf_append(out, esc, 2) != 0) {
                return -1;
            }
        } else if (c < 0x20) {
            char esc[7];
            snprintf(esc, sizeof(esc), "\\u%04x", c);
            if (buf_append_str(out, esc) != 0) {
                return -1;
            }
        } else {
            if (buf_append_byte(out, (char)c) != 0) {
                return -1;
            }
        }
    }
    return buf_append_byte(out, '"');
}

/* Prints the shortest decimal that reads back to exactly `v`, falling back
 * to 17 significant digits (always enough to round-trip a double) if
 * nothing shorter does. Integral values print without a trailing ".0". */
static int write_number(double v, struct buf *out) {
    char tmp[64];
    if (v == (double)(long long)v && fabs(v) < 1e15) {
        snprintf(tmp, sizeof(tmp), "%lld", (long long)v);
    } else {
        for (int prec = 1; prec <= 17; prec++) {
            snprintf(tmp, sizeof(tmp), "%.*g", prec, v);
            if (strtod(tmp, NULL) == v) {
                break;
            }
        }
    }
    return buf_append_str(out, tmp);
}

/* --- builders --- */

struct json_value *json_new_null(void) {
    return alloc_value(JSON_NULL);
}

struct json_value *json_new_bool(int b) {
    struct json_value *v = alloc_value(JSON_BOOL);
    if (v) {
        v->u.boolean = b ? 1 : 0;
    }
    return v;
}

struct json_value *json_new_number(double n) {
    struct json_value *v = alloc_value(JSON_NUMBER);
    if (v) {
        v->u.number = n;
    }
    return v;
}

struct json_value *json_new_string(const char *data, size_t len) {
    struct json_value *v = alloc_value(JSON_STRING);
    if (!v) {
        return NULL;
    }
    char *copy = malloc(len ? len : 1);
    if (!copy) {
        free(v);
        return NULL;
    }
    if (len) {
        memcpy(copy, data, len);
    }
    v->u.string.data = copy;
    v->u.string.len = len;
    return v;
}

struct json_value *json_new_array(void) {
    return alloc_value(JSON_ARRAY);
}

struct json_value *json_new_object(void) {
    return alloc_value(JSON_OBJECT);
}

int json_array_append(struct json_value *arr, struct json_value *item) {
    return array_push(arr, item);
}

int json_object_set(struct json_value *obj, const char *key, struct json_value *item) {
    size_t key_len = strlen(key);
    char *copy = malloc(key_len ? key_len : 1);
    if (!copy) {
        return -1;
    }
    if (key_len) {
        memcpy(copy, key, key_len);
    }
    if (object_push(obj, copy, key_len, item) != 0) {
        free(copy);
        return -1;
    }
    return 0;
}

/* --- writer --- */

int json_write(const struct json_value *v, struct buf *out) {
    switch (v->type) {
        case JSON_NULL:
            return buf_append_str(out, "null");
        case JSON_BOOL:
            return buf_append_str(out, v->u.boolean ? "true" : "false");
        case JSON_NUMBER:
            return write_number(v->u.number, out);
        case JSON_STRING:
            return write_string_escaped(v->u.string.data, v->u.string.len, out);
        case JSON_ARRAY:
            if (buf_append_byte(out, '[') != 0) {
                return -1;
            }
            for (size_t i = 0; i < v->u.array.n; i++) {
                if (i > 0 && buf_append_byte(out, ',') != 0) {
                    return -1;
                }
                if (json_write(v->u.array.items[i], out) != 0) {
                    return -1;
                }
            }
            return buf_append_byte(out, ']');
        case JSON_OBJECT:
            if (buf_append_byte(out, '{') != 0) {
                return -1;
            }
            for (size_t i = 0; i < v->u.object.n; i++) {
                if (i > 0 && buf_append_byte(out, ',') != 0) {
                    return -1;
                }
                const struct json_member *m = &v->u.object.members[i];
                if (write_string_escaped(m->key, m->key_len, out) != 0) {
                    return -1;
                }
                if (buf_append_byte(out, ':') != 0) {
                    return -1;
                }
                if (json_write(m->value, out) != 0) {
                    return -1;
                }
            }
            return buf_append_byte(out, '}');
    }
    return -1;
}
