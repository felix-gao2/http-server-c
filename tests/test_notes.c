#include "notes.h"
#include "db.h"
#include "json.h"
#include "check.h"

#include <stdio.h>
#include <string.h>

#define TEST_DB_PATH "/tmp/http-server-c-test-notes.sqlite3"

static void remove_db_files(void) {
    remove(TEST_DB_PATH);
    remove(TEST_DB_PATH "-wal");
    remove(TEST_DB_PATH "-shm");
}

static int make_req(const char *raw, const char *body, size_t body_len, struct http_request *req) {
    const char *marker = strstr(raw, "\r\n\r\n");
    size_t head_len = marker ? (size_t)(marker - raw) : strlen(raw);
    if (http_parse_head(raw, head_len, req) != 0) {
        return -1;
    }
    req->body = body;
    req->body_len = body_len;
    return 0;
}

static int body_is(const struct http_response *resp, const char *expected) {
    size_t n = strlen(expected);
    return resp->body.len == n && memcmp(resp->body.data, expected, n) == 0;
}

/* Parses resp's body as a note object and checks id/title/body match,
 * without pinning down created_at's exact value. */
static void check_note(const struct http_response *resp, sqlite3_int64 expect_id,
                        const char *expect_title, const char *expect_body) {
    struct json_value *v;
    CHECK(json_parse(resp->body.data, resp->body.len, &v) == 0);
    if (!v) {
        return;
    }
    struct json_value *id = json_object_get(v, "id");
    struct json_value *title = json_object_get(v, "title");
    struct json_value *body = json_object_get(v, "body");
    struct json_value *created = json_object_get(v, "created_at");
    CHECK(id && id->type == JSON_NUMBER && id->u.number == (double)expect_id);
    size_t tlen = strlen(expect_title);
    CHECK(title && title->type == JSON_STRING && title->u.string.len == tlen &&
          memcmp(title->u.string.data, expect_title, tlen) == 0);
    size_t blen = strlen(expect_body);
    CHECK(body && body->type == JSON_STRING && body->u.string.len == blen &&
          memcmp(body->u.string.data, expect_body, blen) == 0);
    CHECK(created && created->type == JSON_STRING && created->u.string.len > 0);
    json_free(v);
}

int main(void) {
    remove_db_files();
    sqlite3 *schema_db;
    CHECK(db_open(TEST_DB_PATH, &schema_db) == 0);
    CHECK(db_init_schema(schema_db) == 0);
    sqlite3_close(schema_db);

    struct notes_store store;
    CHECK(notes_store_open(TEST_DB_PATH, &store) == 0);

    struct http_request req;
    struct http_response resp;

    /* list on an empty table */
    CHECK(make_req("GET /api/notes HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
    http_response_init(&resp);
    notes_list(&req, NULL, &resp, &store);
    CHECK(resp.status == 200);
    CHECK(body_is(&resp, "{\"notes\":[]}"));
    http_response_free(&resp);

    /* create note 1 */
    static const char *create1 = "{\"title\":\"buy milk\",\"body\":\"2%\"}";
    CHECK(make_req("POST /api/notes HTTP/1.1\r\nHost: x\r\n\r\n", create1, strlen(create1), &req) == 0);
    http_response_init(&resp);
    notes_create(&req, NULL, &resp, &store);
    CHECK(resp.status == 201);
    CHECK(strcmp(resp.location, "/api/notes/1") == 0);
    check_note(&resp, 1, "buy milk", "2%");
    http_response_free(&resp);

    /* create note 2 */
    static const char *create2 = "{\"title\":\"second\",\"body\":\"b2\"}";
    CHECK(make_req("POST /api/notes HTTP/1.1\r\nHost: x\r\n\r\n", create2, strlen(create2), &req) == 0);
    http_response_init(&resp);
    notes_create(&req, NULL, &resp, &store);
    CHECK(resp.status == 201);
    CHECK(strcmp(resp.location, "/api/notes/2") == 0);
    check_note(&resp, 2, "second", "b2");
    http_response_free(&resp);

    /* list now has both, ordered by id */
    CHECK(make_req("GET /api/notes HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
    http_response_init(&resp);
    notes_list(&req, NULL, &resp, &store);
    CHECK(resp.status == 200);
    {
        struct json_value *v;
        CHECK(json_parse(resp.body.data, resp.body.len, &v) == 0);
        struct json_value *notes = json_object_get(v, "notes");
        CHECK(notes && notes->type == JSON_ARRAY && notes->u.array.n == 2);
        CHECK(json_object_get(notes->u.array.items[0], "id")->u.number == 1.0);
        CHECK(json_object_get(notes->u.array.items[1], "id")->u.number == 2.0);
        json_free(v);
    }
    http_response_free(&resp);

    /* get an existing note */
    {
        struct slice params[1] = {{"1", 1}};
        CHECK(make_req("GET /api/notes/1 HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
        http_response_init(&resp);
        notes_get(&req, params, &resp, &store);
        CHECK(resp.status == 200);
        check_note(&resp, 1, "buy milk", "2%");
        http_response_free(&resp);
    }

    /* get a missing note */
    {
        struct slice params[1] = {{"999", 3}};
        CHECK(make_req("GET /api/notes/999 HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
        http_response_init(&resp);
        notes_get(&req, params, &resp, &store);
        CHECK(resp.status == 404);
        http_response_free(&resp);
    }

    /* get with a non-numeric id */
    {
        struct slice params[1] = {{"abc", 3}};
        CHECK(make_req("GET /api/notes/abc HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
        http_response_init(&resp);
        notes_get(&req, params, &resp, &store);
        CHECK(resp.status == 404);
        http_response_free(&resp);
    }

    /* update an existing note */
    {
        struct slice params[1] = {{"1", 1}};
        static const char *update_body = "{\"title\":\"buy oat milk\",\"body\":\"2% -> oat\"}";
        CHECK(make_req("PUT /api/notes/1 HTTP/1.1\r\nHost: x\r\n\r\n", update_body,
                        strlen(update_body), &req) == 0);
        http_response_init(&resp);
        notes_update(&req, params, &resp, &store);
        CHECK(resp.status == 200);
        check_note(&resp, 1, "buy oat milk", "2% -> oat");
        http_response_free(&resp);

        /* persisted: a fresh get sees the update */
        CHECK(make_req("GET /api/notes/1 HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
        http_response_init(&resp);
        notes_get(&req, params, &resp, &store);
        check_note(&resp, 1, "buy oat milk", "2% -> oat");
        http_response_free(&resp);
    }

    /* update a missing note */
    {
        struct slice params[1] = {{"999", 3}};
        static const char *update_body = "{\"title\":\"x\",\"body\":\"y\"}";
        CHECK(make_req("PUT /api/notes/999 HTTP/1.1\r\nHost: x\r\n\r\n", update_body,
                        strlen(update_body), &req) == 0);
        http_response_init(&resp);
        notes_update(&req, params, &resp, &store);
        CHECK(resp.status == 404);
        http_response_free(&resp);
    }

    /* validation: bad JSON, missing/unknown/duplicate fields, title length bounds */
    {
        struct slice params[1] = {{"1", 1}};
        static const char *cases[] = {
            "not json",
            "{\"title\":\"a\"}",                             /* missing body */
            "{\"body\":\"a\"}",                               /* missing title */
            "{\"title\":\"a\",\"body\":\"b\",\"extra\":1}",   /* unknown key */
            "{\"title\":\"a\",\"title\":\"b\",\"body\":\"c\"}", /* duplicate title */
            "{\"title\":1,\"body\":\"b\"}",                   /* title not a string */
            "{\"title\":\"\",\"body\":\"b\"}",                 /* title too short */
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            CHECK(make_req("POST /api/notes HTTP/1.1\r\nHost: x\r\n\r\n", cases[i], strlen(cases[i]),
                            &req) == 0);
            http_response_init(&resp);
            notes_create(&req, NULL, &resp, &store);
            CHECK(resp.status == 400);
            http_response_free(&resp);

            CHECK(make_req("PUT /api/notes/1 HTTP/1.1\r\nHost: x\r\n\r\n", cases[i], strlen(cases[i]),
                            &req) == 0);
            http_response_init(&resp);
            notes_update(&req, params, &resp, &store);
            CHECK(resp.status == 400);
            http_response_free(&resp);
        }

        /* a 200-byte title is the boundary and is accepted */
        char long_title_json[260];
        int n = snprintf(long_title_json, sizeof(long_title_json), "{\"title\":\"");
        memset(long_title_json + n, 'a', 200);
        n += 200;
        n += snprintf(long_title_json + n, sizeof(long_title_json) - (size_t)n, "\",\"body\":\"b\"}");
        CHECK(make_req("POST /api/notes HTTP/1.1\r\nHost: x\r\n\r\n", long_title_json, (size_t)n,
                        &req) == 0);
        http_response_init(&resp);
        notes_create(&req, NULL, &resp, &store);
        CHECK(resp.status == 201);
        http_response_free(&resp);

        /* a 201-byte title is rejected */
        char too_long_json[262];
        n = snprintf(too_long_json, sizeof(too_long_json), "{\"title\":\"");
        memset(too_long_json + n, 'a', 201);
        n += 201;
        n += snprintf(too_long_json + n, sizeof(too_long_json) - (size_t)n, "\",\"body\":\"b\"}");
        CHECK(make_req("POST /api/notes HTTP/1.1\r\nHost: x\r\n\r\n", too_long_json, (size_t)n,
                        &req) == 0);
        http_response_init(&resp);
        notes_create(&req, NULL, &resp, &store);
        CHECK(resp.status == 400);
        http_response_free(&resp);
    }

    /* delete an existing note, then it's gone */
    {
        struct slice params[1] = {{"1", 1}};
        CHECK(make_req("DELETE /api/notes/1 HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
        http_response_init(&resp);
        notes_delete(&req, params, &resp, &store);
        CHECK(resp.status == 204);
        http_response_free(&resp);

        CHECK(make_req("GET /api/notes/1 HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
        http_response_init(&resp);
        notes_get(&req, params, &resp, &store);
        CHECK(resp.status == 404);
        http_response_free(&resp);

        /* deleting it again reports not found, not a crash */
        CHECK(make_req("DELETE /api/notes/1 HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
        http_response_init(&resp);
        notes_delete(&req, params, &resp, &store);
        CHECK(resp.status == 404);
        http_response_free(&resp);
    }

    /* a second connection holding the write lock makes writes answer 503,
     * while reads (served from the WAL) are unaffected */
    {
        sqlite3 *locker;
        CHECK(sqlite3_open(TEST_DB_PATH, &locker) == SQLITE_OK);
        CHECK(sqlite3_exec(locker, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_busy_timeout(store.db, 0); /* fail immediately instead of waiting out 5s */

        static const char *create3 = "{\"title\":\"locked\",\"body\":\"nope\"}";
        CHECK(make_req("POST /api/notes HTTP/1.1\r\nHost: x\r\n\r\n", create3, strlen(create3), &req) == 0);
        http_response_init(&resp);
        notes_create(&req, NULL, &resp, &store);
        CHECK(resp.status == 503);
        http_response_free(&resp);

        struct slice params[1] = {{"2", 1}};
        static const char *update_body = "{\"title\":\"x\",\"body\":\"y\"}";
        CHECK(make_req("PUT /api/notes/2 HTTP/1.1\r\nHost: x\r\n\r\n", update_body, strlen(update_body),
                        &req) == 0);
        http_response_init(&resp);
        notes_update(&req, params, &resp, &store);
        CHECK(resp.status == 503);
        http_response_free(&resp);

        CHECK(make_req("DELETE /api/notes/2 HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
        http_response_init(&resp);
        notes_delete(&req, params, &resp, &store);
        CHECK(resp.status == 503);
        http_response_free(&resp);

        /* reads aren't blocked by the writer under WAL */
        CHECK(make_req("GET /api/notes/2 HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
        http_response_init(&resp);
        notes_get(&req, params, &resp, &store);
        CHECK(resp.status == 200);
        check_note(&resp, 2, "second", "b2");
        http_response_free(&resp);

        CHECK(make_req("GET /api/notes HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
        http_response_init(&resp);
        notes_list(&req, NULL, &resp, &store);
        CHECK(resp.status == 200);
        http_response_free(&resp);

        CHECK(sqlite3_exec(locker, "ROLLBACK", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(locker);

        /* the lock is gone: a write succeeds again */
        CHECK(make_req("POST /api/notes HTTP/1.1\r\nHost: x\r\n\r\n", create3, strlen(create3), &req) == 0);
        http_response_init(&resp);
        notes_create(&req, NULL, &resp, &store);
        CHECK(resp.status == 201);
        http_response_free(&resp);
    }

    notes_store_close(&store);

    /* restart persistence: reopen the store, the surviving note is still there */
    CHECK(notes_store_open(TEST_DB_PATH, &store) == 0);
    CHECK(make_req("GET /api/notes/2 HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0, &req) == 0);
    {
        struct slice params[1] = {{"2", 1}};
        http_response_init(&resp);
        notes_get(&req, params, &resp, &store);
        CHECK(resp.status == 200);
        check_note(&resp, 2, "second", "b2");
        http_response_free(&resp);
    }
    notes_store_close(&store);

    remove_db_files();
    CHECK_EXIT();
}
