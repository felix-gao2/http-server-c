#include "db.h"
#include "check.h"

#include <stdio.h>
#include <string.h>

/* Lives under /tmp, not the repo on the Windows drive, where SQLite
 * locking from WSL can misbehave. */
#define TEST_DB_PATH "/tmp/http-server-c-test-db.sqlite3"

static void remove_db_files(void) {
    remove(TEST_DB_PATH);
    remove(TEST_DB_PATH "-wal");
    remove(TEST_DB_PATH "-shm");
}

int main(void) {
    remove_db_files();

    sqlite3 *db;
    CHECK(db_open(TEST_DB_PATH, &db) == 0);
    CHECK(db_init_schema(db) == 0);
    CHECK(db_init_schema(db) == 0); /* idempotent */

    sqlite3_stmt *stmt;
    CHECK(sqlite3_prepare_v2(db, "PRAGMA journal_mode;", -1, &stmt, NULL) == SQLITE_OK);
    CHECK(sqlite3_step(stmt) == SQLITE_ROW);
    CHECK(strcmp((const char *)sqlite3_column_text(stmt, 0), "wal") == 0);
    sqlite3_finalize(stmt);

    CHECK(sqlite3_exec(db, "INSERT INTO notes (title, body) VALUES ('t', 'b');", NULL, NULL, NULL) ==
          SQLITE_OK);
    CHECK(sqlite3_prepare_v2(db, "SELECT title, body, created_at FROM notes WHERE id = 1;", -1, &stmt,
                              NULL) == SQLITE_OK);
    CHECK(sqlite3_step(stmt) == SQLITE_ROW);
    CHECK(strcmp((const char *)sqlite3_column_text(stmt, 0), "t") == 0);
    CHECK(strcmp((const char *)sqlite3_column_text(stmt, 1), "b") == 0);
    CHECK(sqlite3_column_text(stmt, 2) != NULL); /* created_at default fired */
    sqlite3_finalize(stmt);

    /* title and body are NOT NULL */
    CHECK(sqlite3_exec(db, "INSERT INTO notes (title, body) VALUES (NULL, 'b');", NULL, NULL, NULL) !=
          SQLITE_OK);

    sqlite3_close(db);

    /* data survives being reopened, proving it's really on disk */
    CHECK(db_open(TEST_DB_PATH, &db) == 0);
    CHECK(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM notes;", -1, &stmt, NULL) == SQLITE_OK);
    CHECK(sqlite3_step(stmt) == SQLITE_ROW);
    CHECK(sqlite3_column_int(stmt, 0) == 1);
    sqlite3_finalize(stmt);
    sqlite3_close(db);

    remove_db_files();
    CHECK_EXIT();
}
