#include "cmem.h"

#define APPEND_ONLY_TRIGGERS \
    "CREATE TRIGGER IF NOT EXISTS events_no_update BEFORE UPDATE ON events " \
    "BEGIN SELECT RAISE(ABORT,'events is append-only'); END;" \
    "CREATE TRIGGER IF NOT EXISTS events_no_delete BEFORE DELETE ON events " \
    "BEGIN SELECT RAISE(ABORT,'events is append-only'); END;"

static const char SCHEMA[] =
    "CREATE TABLE IF NOT EXISTS sessions("
    " id TEXT PRIMARY KEY, project TEXT NOT NULL, cwd TEXT, title TEXT, title_rank INT NOT NULL DEFAULT 0,"
    " first_ts TEXT, last_ts TEXT, events INT NOT NULL DEFAULT 0) WITHOUT ROWID;"
    /* agent is '' for the main conversation, else the subagent id */
    "CREATE TABLE IF NOT EXISTS events("
    " id INTEGER PRIMARY KEY, session_id TEXT NOT NULL, agent TEXT NOT NULL, uuid TEXT NOT NULL,"
    " ts TEXT, role TEXT NOT NULL, kind TEXT NOT NULL, tool TEXT, body TEXT NOT NULL, raw TEXT NOT NULL,"
    " UNIQUE(session_id, agent, uuid));"
    "CREATE TABLE IF NOT EXISTS sources("
    " path TEXT PRIMARY KEY, offset INT NOT NULL, head_len INT NOT NULL, head_hash INT NOT NULL) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS forgotten(session_id TEXT PRIMARY KEY) WITHOUT ROWID;"
    "CREATE VIRTUAL TABLE IF NOT EXISTS events_fts USING fts5("
    " body, content='events', content_rowid='id', tokenize='cmem');"
    APPEND_ONLY_TRIGGERS
    "PRAGMA user_version=1;";

int db_exec(sqlite3 *db, const char *sql) {
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK && rc != SQLITE_BUSY) logmsg("SQL error: %s", err ? err : sqlite3_errstr(rc));
    sqlite3_free(err);
    return rc;
}

int64_t db_int(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st;
    int64_t v = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

static sqlite3 *open_db(const char *path, int flags) {
    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(path, &db, flags | SQLITE_OPEN_NOMUTEX, NULL);
    if (rc != SQLITE_OK) {
        logmsg("cannot open %s: %s", path, db ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
        sqlite3_close(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, 5000);
    if (tokenizer_register(db) != SQLITE_OK) {
        logmsg("cannot register tokenizer");
        sqlite3_close(db);
        return NULL;
    }
    return db;
}

sqlite3 *db_open_rw(const char *path) {
    sqlite3 *db = open_db(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (!db) return NULL;
    bool ok = db_exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA cache_size=-65536;") == SQLITE_OK;
    int64_t ver = ok ? db_int(db, "PRAGMA user_version") : -1;
    if (ok && ver > 1) {
        logmsg("%s was made by a newer cmem (schema %lld)", path, (long long)ver);
        ok = false;
    }
    if (ok && ver == 0) {
        ok = db_exec(db, "BEGIN IMMEDIATE") == SQLITE_OK;
        if (ok) {
            ok = db_exec(db, SCHEMA) == SQLITE_OK;
            db_exec(db, ok ? "COMMIT" : "ROLLBACK");
        }
    }
    if (ok) ok = wiki_init(db);
    if (!ok) { logmsg("cannot initialise %s", path); sqlite3_close(db); return NULL; }
    return db;
}

sqlite3 *db_open_ro(const char *path) { return open_db(path, SQLITE_OPEN_READONLY); }

static int run1(sqlite3 *db, const char *sql, const char *arg) {
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(st, 1, arg, -1, SQLITE_STATIC);
        rc = sqlite3_step(st);
        if (rc == SQLITE_ROW || rc == SQLITE_DONE) rc = SQLITE_OK;
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_OK) logmsg("forget: %s", sqlite3_errmsg(db));
    return rc;
}

/* The one exception to append-only: drop a session and keep it from being re-imported. */
int db_forget(sqlite3 *db, const char *sid) {
    if (db_exec(db, "BEGIN IMMEDIATE") != SQLITE_OK) return -1;
    int removed = 0;
    bool ok = wiki_forget(db, sid) &&
              db_exec(db, "INSERT INTO events_fts(events_fts,rank) VALUES('secure-delete',1);"
                          "DROP TRIGGER events_no_delete;") == SQLITE_OK &&
              run1(db, "INSERT INTO events_fts(events_fts,rowid,body) "
                       "SELECT 'delete',id,body FROM events WHERE session_id=?1", sid) == SQLITE_OK &&
              run1(db, "DELETE FROM events WHERE session_id=?1", sid) == SQLITE_OK;
    if (ok) removed = sqlite3_changes(db);
    ok = ok && run1(db, "DELETE FROM sessions WHERE id=?1", sid) == SQLITE_OK &&
         run1(db, "INSERT OR IGNORE INTO forgotten VALUES(?1)", sid) == SQLITE_OK &&
         db_exec(db, APPEND_ONLY_TRIGGERS) == SQLITE_OK;
    if (!ok || db_exec(db, "COMMIT") != SQLITE_OK) { db_exec(db, "ROLLBACK"); return -1; }
    /* Pages freed by earlier imports can still hold the text: rewrite the file, then empty the WAL. */
    if (db_exec(db, "VACUUM") != SQLITE_OK || db_int(db, "PRAGMA wal_checkpoint(TRUNCATE)") != 0)
        logmsg("the session is gone from the database, but traces may remain in the file until cmem is "
               "closed everywhere and \"cmem forget\" is run again");
    return removed;
}
