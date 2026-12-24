/* cmem - raw-log memory for Claude Code. Shared declarations. */
#ifndef CMEM_H
#define CMEM_H

#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sqlite3.h"
#include "yyjson.h"
#include "plat.h"

#define CMEM_VERSION "0.2.0"

/* ---- util.c ---------------------------------------------------------- */
typedef struct { char *p; size_t n, cap; } Buf;

void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
void  buf_reserve(Buf *b, size_t extra);
void  buf_add(Buf *b, const char *s, size_t n);
void  buf_puts(Buf *b, const char *s);
void  buf_printf(Buf *b, const char *fmt, ...);
void  buf_free(Buf *b);
void     lower_ascii(char *s);
size_t   utf8_clip(const char *s, size_t n, size_t max); /* largest prefix <= max on a char boundary */
int      utf8_decode(const unsigned char *s, size_t n, uint32_t *cp); /* bytes used, >= 1 */
uint64_t fnv1a(const void *p, size_t n);
void     logmsg(const char *fmt, ...); /* stderr */

/* ---- tokenizer.c ----------------------------------------------------- */
enum { CH_SEP, CH_WORD, CH_CJK };
int char_class(uint32_t cp);
int tokenizer_register(sqlite3 *db);

/* ---- db.c ------------------------------------------------------------ */
sqlite3 *db_open_rw(const char *path);
sqlite3 *db_open_ro(const char *path);
int      db_exec(sqlite3 *db, const char *sql);
int64_t  db_int(sqlite3 *db, const char *sql);
int      db_forget(sqlite3 *db, const char *session_id); /* events removed, or -1 */

/* ---- ingest.c -------------------------------------------------------- */
typedef struct {
    int64_t files, bytes, inserted, duplicate, differing, ignored, bad; /* differing: duplicates with another body */
    bool    incomplete; /* stopped early: deadline, or the database was busy */
} IngestStats;

typedef struct Ingest Ingest;
Ingest *ingest_open(sqlite3 *db, const char *root);
void    ingest_close(Ingest *in);
/* deadline: now_ms() value after which to stop, 0 = none. */
bool    ingest_file(Ingest *in, const char *path, uint64_t deadline, IngestStats *st);
bool    is_transcript(const char *path);
void    ingest_scan(Ingest *in, uint64_t deadline, const volatile int *stop, IngestStats *st);

/* ---- query.c --------------------------------------------------------- */
typedef struct {
    const char *query;
    const char *project; /* lower-cased substring of the folder or project key; NULL = all */
    const char *session, *exclude_session, *role, *since, *until;
    const char *kinds;   /* comma list; NULL = any */
    bool subagents;
    int  limit;
} SearchOpts;

/* Each appends text to out. false = out holds an error message. */
bool q_list(sqlite3 *db, const SearchOpts *o, Buf *out);
bool q_search(sqlite3 *db, const SearchOpts *o, Buf *out);
bool q_read(sqlite3 *db, const char *session, const char *agent, int64_t around, int64_t from,
            int limit, int max_chars, const char *kinds, Buf *out);
bool q_event(sqlite3 *db, int64_t id, int64_t offset, Buf *out);
bool q_sql(sqlite3 *db, const char *sql, Buf *out);
bool q_describe(sqlite3 *db, const char *session, Buf *out);
void q_stats(sqlite3 *db, Buf *out);
void build_match(const char *q, bool any, Buf *m); /* free text to an FTS5 expression; empty if it has no words */

/* ---- wiki.c: views derived from the log --------------------------------- */
typedef enum {
    ROLE_TASK,   /* a normal session */
    ROLE_REPLAY, /* answers a check: reads only */
    ROLE_DREAM,  /* writes a draft store */
    ROLE_EXAM    /* writes checks, and does not see the wiki */
} Role;

/* Statement helpers. fmt has one letter per parameter: i = int64_t, s = const char * (may be NULL). */
sqlite3_stmt *db_prep(sqlite3 *db, const char *sql, const char *fmt, ...);
bool          db_run(sqlite3 *db, const char *sql, const char *fmt, ...);
int64_t       db_get(sqlite3 *db, const char *sql, const char *fmt, ...); /* -1 when there is no row */
const char   *db_col(sqlite3_stmt *st, int i);                            /* never NULL */

char   *path_key(const char *dir); /* as Claude Code names project folders, in lower case */
bool    wiki_init(sqlite3 *db);
int64_t wiki_active(sqlite3 *db);  /* 0 = none */
int64_t wiki_fork(sqlite3 *db, int64_t parent, const char *note);
bool    wiki_promote(sqlite3 *db, int64_t store, int64_t expect);
void    wiki_reject(sqlite3 *db, int64_t store);
bool    wiki_forget(sqlite3 *db, const char *session);
int     wiki_find(sqlite3 *db, int64_t store, const char *project, const char *query, int limit, Buf *out);
bool    wiki_read(sqlite3 *db, int64_t store, const char *page, bool count, Buf *out);
void    wiki_context(sqlite3 *db, int64_t store, const char *project, size_t used, Buf *out);
void    wiki_tools(sqlite3 *db, int64_t store, Role role, Buf *out); /* each definition starts with a comma */
bool    wiki_call(sqlite3 *db, int64_t store, Role role, const char *project, const char *session, const char *name,
                  yyjson_val *args, bool *ok, Buf *out);

/* ---- dream.c ----------------------------------------------------------- */
typedef struct {
    const char *model, *project; /* project: key; NULL = all */
    int    sessions, variants, checks;
    double budget;               /* dollars, per claude run */
    bool   replay;
} DreamOpts;
int dream_run(const char *db_path, const char *root, const DreamOpts *o);
int checks_add(const char *db_path, const char *root, int count, const DreamOpts *o);
int checks_import(const char *db_path, const char *file);

/* ---- watch.c --------------------------------------------------------- */
typedef struct Watcher Watcher;
Watcher *watch_start(const char *db_path, const char *root);
void     watch_stop(Watcher *w);

/* ---- mcp.c ----------------------------------------------------------- */
/* store: a fixed one, or -1 for whichever is active. frozen: no import, so the log stays as it is. */
int mcp_serve(const char *db_path, const char *root, Role role, int64_t store, bool frozen);
void mcp_instructions(sqlite3 *db, int64_t store, Role role, const char *project, Buf *out);

#endif
