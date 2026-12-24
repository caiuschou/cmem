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

#define CMEM_VERSION "0.1.0"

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
void q_stats(sqlite3 *db, Buf *out);

/* ---- watch.c --------------------------------------------------------- */
typedef struct Watcher Watcher;
Watcher *watch_start(const char *db_path, const char *root);
void     watch_stop(Watcher *w);

/* ---- mcp.c ----------------------------------------------------------- */
int mcp_serve(const char *db_path, const char *root);

#endif
