#include "json.h"
#include "check.h"

#include <string.h>

static int parses_ok(const char *s) {
    struct json_value *v;
    int rc = json_parse(s, strlen(s), &v);
    if (rc == 0) {
        json_free(v);
    }
    return rc == 0;
}

static int rejects(const char *s) {
    return !parses_ok(s);
}

int main(void) {
    /* literals */
    CHECK(parses_ok("null"));
    CHECK(parses_ok("true"));
    CHECK(parses_ok("false"));
    CHECK(rejects("nul"));
    CHECK(rejects("True"));
    CHECK(rejects(""));
    CHECK(rejects("   "));

    /* whitespace around the value is fine, anything else after it is not */
    CHECK(parses_ok("  null  "));
    CHECK(rejects("null null"));
    CHECK(rejects("null x"));

    /* numbers */
    CHECK(parses_ok("0"));
    CHECK(parses_ok("-0"));
    CHECK(parses_ok("123"));
    CHECK(parses_ok("-123"));
    CHECK(parses_ok("1.5"));
    CHECK(parses_ok("1.5e10"));
    CHECK(parses_ok("1.5E+10"));
    CHECK(parses_ok("1e-10"));
    CHECK(rejects("01"));
    CHECK(rejects("1."));
    CHECK(rejects(".5"));
    CHECK(rejects("+1"));
    CHECK(rejects("1e"));
    CHECK(rejects("1e+"));
    CHECK(rejects("-"));
    CHECK(rejects("--1"));
    CHECK(rejects("1e9999999999999999999999999"));

    {
        struct json_value *v;
        CHECK(json_parse("42", 2, &v) == 0);
        CHECK(v->type == JSON_NUMBER);
        CHECK(v->u.number == 42.0);
        json_free(v);
    }

    /* strings */
    CHECK(parses_ok("\"\""));
    CHECK(parses_ok("\"hello\""));
    CHECK(parses_ok("\"with \\\"escapes\\\" and \\\\ and \\/ and \\n\\t\""));
    CHECK(parses_ok("\"\\u0041\""));   /* -> "A" */
    CHECK(parses_ok("\"\\u0000\""));   /* embedded NUL is legal */
    CHECK(parses_ok("\"\\ud83d\\ude00\"")); /* a surrogate pair -> an emoji */
    CHECK(rejects("\"\\ud83d\""));     /* lone high surrogate */
    CHECK(rejects("\"\\udc00\""));     /* lone low surrogate */
    CHECK(rejects("\"\\ud83d\\u0041\"")); /* high surrogate, then a non-surrogate */
    CHECK(rejects("\"\\q\""));         /* unknown escape */
    CHECK(rejects("\"unterminated"));
    CHECK(rejects("\"raw\x01control\"")); /* unescaped control char */
    CHECK(rejects("\"bad utf8 \xff\""));
    CHECK(rejects("\"overlong \xc0\x80\""));

    {
        struct json_value *v;
        CHECK(json_parse("\"\\u0041\"", 8, &v) == 0);
        CHECK(v->type == JSON_STRING);
        CHECK(v->u.string.len == 1 && v->u.string.data[0] == 'A');
        json_free(v);

        CHECK(json_parse("\"a\\u0000b\"", 10, &v) == 0);
        CHECK(v->u.string.len == 3);
        CHECK(memcmp(v->u.string.data, "a\0b", 3) == 0);
        json_free(v);
    }

    /* arrays */
    CHECK(parses_ok("[]"));
    CHECK(parses_ok("[1,2,3]"));
    CHECK(parses_ok("[ 1 , 2 , 3 ]"));
    CHECK(parses_ok("[1,[2,[3,[4]]]]"));
    CHECK(rejects("["));
    CHECK(rejects("[1,]"));
    CHECK(rejects("[,1]"));
    CHECK(rejects("[1 2]"));

    {
        struct json_value *v;
        CHECK(json_parse("[1,2,3]", 7, &v) == 0);
        CHECK(v->type == JSON_ARRAY);
        CHECK(v->u.array.n == 3);
        CHECK(v->u.array.items[0]->u.number == 1.0);
        CHECK(v->u.array.items[2]->u.number == 3.0);
        json_free(v);
    }

    /* objects */
    CHECK(parses_ok("{}"));
    CHECK(parses_ok("{\"a\":1}"));
    CHECK(parses_ok("{ \"a\" : 1 , \"b\" : 2 }"));
    CHECK(parses_ok("{\"a\":{\"b\":{\"c\":1}}}"));
    CHECK(rejects("{"));
    CHECK(rejects("{\"a\":1,}"));
    CHECK(rejects("{a:1}"));   /* key must be a string */
    CHECK(rejects("{\"a\" 1}")); /* missing ':' */
    CHECK(rejects("{\"a\":1 \"b\":2}")); /* missing ',' */

    {
        struct json_value *v;
        CHECK(json_parse("{\"title\":\"x\",\"n\":3}", 19, &v) == 0);
        CHECK(v->type == JSON_OBJECT);
        struct json_value *title = json_object_get(v, "title");
        CHECK(title && title->type == JSON_STRING);
        CHECK(title->u.string.len == 1 && title->u.string.data[0] == 'x');
        CHECK(json_object_get(v, "missing") == NULL);
        json_free(v);
    }

    /* nesting cap: build "[[[...]]]" at exactly and one past the limit */
    {
        char deep[2 * (JSON_MAX_DEPTH + 10) + 1];
        size_t n = 0;
        for (int i = 0; i < JSON_MAX_DEPTH; i++) {
            deep[n++] = '[';
        }
        deep[n++] = '1';
        for (int i = 0; i < JSON_MAX_DEPTH; i++) {
            deep[n++] = ']';
        }
        deep[n] = '\0';
        CHECK(parses_ok(deep));

        char too_deep[2 * (JSON_MAX_DEPTH + 10) + 1];
        n = 0;
        for (int i = 0; i < JSON_MAX_DEPTH + 2; i++) {
            too_deep[n++] = '[';
        }
        too_deep[n++] = '1';
        for (int i = 0; i < JSON_MAX_DEPTH + 2; i++) {
            too_deep[n++] = ']';
        }
        too_deep[n] = '\0';
        CHECK(rejects(too_deep));
    }

    CHECK_EXIT();
}
