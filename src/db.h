#ifndef DB_H
#define DB_H

#include <sqlite3.h>

/* Opens (creating the file if needed) a connection to the SQLite database
 * at `path`, with a 5s busy timeout so a writer waits out another
 * connection's lock instead of failing immediately. Returns 0 and sets
 * *out on success, -1 on failure (after printing why to stderr). */
int db_open(const char *path, sqlite3 **out);

/* Creates the notes table if it doesn't exist yet and turns on WAL mode.
 * Idempotent -- call once at startup, before any other connection opens
 * the same database file. Returns 0 on success, -1 on failure. */
int db_init_schema(sqlite3 *db);

#endif
