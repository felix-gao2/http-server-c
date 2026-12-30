#ifndef NOTES_H
#define NOTES_H

#include <sqlite3.h>

#include "http.h"
#include "router.h"

/* One SQLite connection and its prepared statements. For now, on the
 * single-threaded accept loop, there's exactly one; milestone 6 gives
 * each worker thread its own. */
struct notes_store {
    sqlite3 *db;
    sqlite3_stmt *insert_stmt;
    sqlite3_stmt *select_one_stmt;
    sqlite3_stmt *select_all_stmt;
    sqlite3_stmt *update_stmt;
    sqlite3_stmt *delete_stmt;
};

/* Opens its own connection to `path` and prepares its statements. The
 * notes table must already exist -- call db_init_schema once at startup
 * first, before any notes_store opens the same database file. Returns 0
 * on success, -1 on failure. */
int notes_store_open(const char *path, struct notes_store *store);

/* Finalizes the prepared statements and closes the connection. Safe to
 * call on a store that failed to fully open. */
void notes_store_close(struct notes_store *store);

/* The five handlers. `ctx` must be a `struct notes_store *`. */
void notes_list(const struct http_request *req, const struct slice *params,
                 struct http_response *resp, void *ctx);
void notes_create(const struct http_request *req, const struct slice *params,
                   struct http_response *resp, void *ctx);
void notes_get(const struct http_request *req, const struct slice *params,
               struct http_response *resp, void *ctx);
void notes_update(const struct http_request *req, const struct slice *params,
                   struct http_response *resp, void *ctx);
void notes_delete(const struct http_request *req, const struct slice *params,
                   struct http_response *resp, void *ctx);

#endif
