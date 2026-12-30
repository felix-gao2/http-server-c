#include "notes.h"

#include "db.h"
#include "json.h"

#include <stdio.h>
#include <string.h>

static void respond_error(struct http_response *resp, int status, const char *msg) {
    resp->status = status;
    buf_append_str(&resp->body, "{\"error\":\"");
    buf_append_str(&resp->body, msg);
    buf_append_str(&resp->body, "\"}");
}

/* SQLITE_BUSY/SQLITE_LOCKED after our busy_timeout means another
 * connection is still holding the write lock -- the client's problem to
 * retry, not ours, so it gets 503 instead of 500. */
static void respond_db_error(struct http_response *resp, int rc) {
    if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
        respond_error(resp, 503, "server busy");
    } else {
        respond_error(resp, 500, "internal error");
    }
}

/* A positive int64 made entirely of digits, else the id can't exist and
 * the caller should answer 404. Capped at 18 digits so the multiply-add
 * below can never overflow a signed 64-bit int. */
static int parse_id(struct slice s, sqlite3_int64 *out) {
    if (s.len == 0 || s.len > 18) {
        return -1;
    }
    sqlite3_int64 v = 0;
    for (size_t i = 0; i < s.len; i++) {
        char c = s.p[i];
        if (c < '0' || c > '9') {
            return -1;
        }
        v = v * 10 + (c - '0');
    }
    if (v <= 0) {
        return -1;
    }
    *out = v;
    return 0;
}

/* `body` must be a JSON object with exactly two members, a string
 * "title" (1-200 bytes) and a string "body" -- no unknown or duplicate
 * keys. On success, *title and *body point into body's own string data
 * (valid as long as body is). */
static int validate_note_fields(const struct json_value *body, struct slice *title,
                                  struct slice *note_body) {
    if (body->type != JSON_OBJECT || body->u.object.n != 2) {
        return -1;
    }
    int have_title = 0, have_body = 0;
    for (size_t i = 0; i < body->u.object.n; i++) {
        const struct json_member *m = &body->u.object.members[i];
        if (!have_title && m->key_len == 5 && memcmp(m->key, "title", 5) == 0) {
            if (m->value->type != JSON_STRING || m->value->u.string.len < 1 ||
                m->value->u.string.len > 200) {
                return -1;
            }
            title->p = m->value->u.string.data;
            title->len = m->value->u.string.len;
            have_title = 1;
        } else if (!have_body && m->key_len == 4 && memcmp(m->key, "body", 4) == 0) {
            if (m->value->type != JSON_STRING) {
                return -1;
            }
            note_body->p = m->value->u.string.data;
            note_body->len = m->value->u.string.len;
            have_body = 1;
        } else {
            return -1; /* unknown key, or one we've already seen once */
        }
    }
    return (have_title && have_body) ? 0 : -1;
}

static struct json_value *note_to_json(sqlite3_int64 id, const char *title, size_t title_len,
                                        const char *body, size_t body_len, const char *created_at) {
    struct json_value *obj = json_new_object();
    if (!obj) {
        return NULL;
    }

    struct json_value *v = json_new_number((double)id);
    if (!v || json_object_set(obj, "id", v) != 0) {
        json_free(v);
        json_free(obj);
        return NULL;
    }
    v = json_new_string(title, title_len);
    if (!v || json_object_set(obj, "title", v) != 0) {
        json_free(v);
        json_free(obj);
        return NULL;
    }
    v = json_new_string(body, body_len);
    if (!v || json_object_set(obj, "body", v) != 0) {
        json_free(v);
        json_free(obj);
        return NULL;
    }
    v = json_new_string(created_at, strlen(created_at));
    if (!v || json_object_set(obj, "created_at", v) != 0) {
        json_free(v);
        json_free(obj);
        return NULL;
    }
    return obj;
}

/* Steps `stmt` once and, if it landed on a row, builds that row's note
 * JSON. Sets *rc_out to the sqlite3_step result; the caller is still
 * responsible for sqlite3_reset/clear_bindings. */
static struct json_value *step_note(sqlite3_stmt *stmt, int *rc_out) {
    int rc = sqlite3_step(stmt);
    *rc_out = rc;
    if (rc != SQLITE_ROW) {
        return NULL;
    }
    return note_to_json(sqlite3_column_int64(stmt, 0), (const char *)sqlite3_column_text(stmt, 1),
                         (size_t)sqlite3_column_bytes(stmt, 1),
                         (const char *)sqlite3_column_text(stmt, 2),
                         (size_t)sqlite3_column_bytes(stmt, 2),
                         (const char *)sqlite3_column_text(stmt, 3));
}

int notes_store_open(const char *path, struct notes_store *store) {
    memset(store, 0, sizeof(*store));
    if (db_open(path, &store->db) != 0) {
        return -1;
    }

    static const char *insert_sql = "INSERT INTO notes (title, body) VALUES (?, ?);";
    static const char *select_one_sql = "SELECT id, title, body, created_at FROM notes WHERE id = ?;";
    static const char *select_all_sql = "SELECT id, title, body, created_at FROM notes ORDER BY id;";
    static const char *update_sql = "UPDATE notes SET title = ?, body = ? WHERE id = ?;";
    static const char *delete_sql = "DELETE FROM notes WHERE id = ?;";

    if (sqlite3_prepare_v2(store->db, insert_sql, -1, &store->insert_stmt, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(store->db, select_one_sql, -1, &store->select_one_stmt, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(store->db, select_all_sql, -1, &store->select_all_stmt, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(store->db, update_sql, -1, &store->update_stmt, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(store->db, delete_sql, -1, &store->delete_stmt, NULL) != SQLITE_OK) {
        fprintf(stderr, "notes_store_open: %s\n", sqlite3_errmsg(store->db));
        notes_store_close(store);
        return -1;
    }
    return 0;
}

void notes_store_close(struct notes_store *store) {
    sqlite3_finalize(store->insert_stmt);
    sqlite3_finalize(store->select_one_stmt);
    sqlite3_finalize(store->select_all_stmt);
    sqlite3_finalize(store->update_stmt);
    sqlite3_finalize(store->delete_stmt);
    sqlite3_close(store->db);
    memset(store, 0, sizeof(*store));
}

void notes_list(const struct http_request *req, const struct slice *params, struct http_response *resp,
                 void *ctx) {
    (void)req;
    (void)params;
    struct notes_store *store = ctx;

    struct json_value *arr = json_new_array();
    if (!arr) {
        respond_error(resp, 500, "internal error");
        return;
    }

    int rc;
    struct json_value *note;
    while ((note = step_note(store->select_all_stmt, &rc)) != NULL) {
        if (json_array_append(arr, note) != 0) {
            json_free(note);
            json_free(arr);
            sqlite3_reset(store->select_all_stmt);
            respond_error(resp, 500, "internal error");
            return;
        }
    }
    sqlite3_reset(store->select_all_stmt);
    if (rc != SQLITE_DONE) {
        json_free(arr);
        respond_db_error(resp, rc);
        return;
    }

    struct json_value *obj = json_new_object();
    if (!obj || json_object_set(obj, "notes", arr) != 0) {
        json_free(arr);
        json_free(obj);
        respond_error(resp, 500, "internal error");
        return;
    }

    resp->status = 200;
    json_write(obj, &resp->body);
    json_free(obj);
}

void notes_create(const struct http_request *req, const struct slice *params,
                   struct http_response *resp, void *ctx) {
    (void)params;
    struct notes_store *store = ctx;

    struct json_value *body;
    if (json_parse(req->body ? req->body : "", req->body_len, &body) != 0) {
        respond_error(resp, 400, "invalid json");
        return;
    }

    struct slice title, note_body;
    if (validate_note_fields(body, &title, &note_body) != 0) {
        json_free(body);
        respond_error(resp, 400, "invalid fields");
        return;
    }

    sqlite3_bind_text(store->insert_stmt, 1, title.p, (int)title.len, SQLITE_TRANSIENT);
    sqlite3_bind_text(store->insert_stmt, 2, note_body.p, (int)note_body.len, SQLITE_TRANSIENT);
    int rc = sqlite3_step(store->insert_stmt);
    sqlite3_reset(store->insert_stmt);
    sqlite3_clear_bindings(store->insert_stmt);
    json_free(body);

    if (rc != SQLITE_DONE) {
        respond_db_error(resp, rc);
        return;
    }

    sqlite3_int64 id = sqlite3_last_insert_rowid(store->db);

    sqlite3_bind_int64(store->select_one_stmt, 1, id);
    int src_rc;
    struct json_value *note = step_note(store->select_one_stmt, &src_rc);
    sqlite3_reset(store->select_one_stmt);
    sqlite3_clear_bindings(store->select_one_stmt);

    if (src_rc != SQLITE_ROW || !note) {
        json_free(note);
        respond_db_error(resp, src_rc); /* the row we just inserted should be right there */
        return;
    }

    resp->status = 201;
    snprintf(resp->location, sizeof(resp->location), "/api/notes/%lld", (long long)id);
    json_write(note, &resp->body);
    json_free(note);
}

void notes_get(const struct http_request *req, const struct slice *params, struct http_response *resp,
                void *ctx) {
    (void)req;
    struct notes_store *store = ctx;

    sqlite3_int64 id;
    if (parse_id(params[0], &id) != 0) {
        respond_error(resp, 404, "not found");
        return;
    }

    sqlite3_bind_int64(store->select_one_stmt, 1, id);
    int rc;
    struct json_value *note = step_note(store->select_one_stmt, &rc);
    sqlite3_reset(store->select_one_stmt);
    sqlite3_clear_bindings(store->select_one_stmt);

    if (rc != SQLITE_ROW) {
        respond_error(resp, 404, "not found");
        return;
    }
    if (!note) {
        respond_error(resp, 500, "internal error");
        return;
    }

    resp->status = 200;
    json_write(note, &resp->body);
    json_free(note);
}

void notes_update(const struct http_request *req, const struct slice *params,
                   struct http_response *resp, void *ctx) {
    struct notes_store *store = ctx;

    sqlite3_int64 id;
    if (parse_id(params[0], &id) != 0) {
        respond_error(resp, 404, "not found");
        return;
    }

    struct json_value *body;
    if (json_parse(req->body ? req->body : "", req->body_len, &body) != 0) {
        respond_error(resp, 400, "invalid json");
        return;
    }

    struct slice title, note_body;
    if (validate_note_fields(body, &title, &note_body) != 0) {
        json_free(body);
        respond_error(resp, 400, "invalid fields");
        return;
    }

    sqlite3_bind_text(store->update_stmt, 1, title.p, (int)title.len, SQLITE_TRANSIENT);
    sqlite3_bind_text(store->update_stmt, 2, note_body.p, (int)note_body.len, SQLITE_TRANSIENT);
    sqlite3_bind_int64(store->update_stmt, 3, id);
    int rc = sqlite3_step(store->update_stmt);
    int changed = sqlite3_changes(store->db);
    sqlite3_reset(store->update_stmt);
    sqlite3_clear_bindings(store->update_stmt);
    json_free(body);

    if (rc != SQLITE_DONE) {
        respond_db_error(resp, rc);
        return;
    }
    if (changed == 0) {
        respond_error(resp, 404, "not found");
        return;
    }

    sqlite3_bind_int64(store->select_one_stmt, 1, id);
    int src_rc;
    struct json_value *note = step_note(store->select_one_stmt, &src_rc);
    sqlite3_reset(store->select_one_stmt);
    sqlite3_clear_bindings(store->select_one_stmt);

    if (src_rc != SQLITE_ROW || !note) {
        json_free(note);
        respond_db_error(resp, src_rc);
        return;
    }

    resp->status = 200;
    json_write(note, &resp->body);
    json_free(note);
}

void notes_delete(const struct http_request *req, const struct slice *params,
                   struct http_response *resp, void *ctx) {
    (void)req;
    struct notes_store *store = ctx;

    sqlite3_int64 id;
    if (parse_id(params[0], &id) != 0) {
        respond_error(resp, 404, "not found");
        return;
    }

    sqlite3_bind_int64(store->delete_stmt, 1, id);
    int rc = sqlite3_step(store->delete_stmt);
    int changed = sqlite3_changes(store->db);
    sqlite3_reset(store->delete_stmt);
    sqlite3_clear_bindings(store->delete_stmt);

    if (rc != SQLITE_DONE) {
        respond_db_error(resp, rc);
        return;
    }
    if (changed == 0) {
        respond_error(resp, 404, "not found");
        return;
    }

    resp->status = 204;
}
