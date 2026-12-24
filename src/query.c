/* Read side. Output is plain text for the model, capped at OUT_MAX bytes. */
#include "cmem.h"

#define OUT_MAX 40000
#define SQL_ROWS 200
#define SQL_CELL 2000
#define SQL_MS   5000

static void bind_opt(sqlite3_stmt *st, int i, const char *s) {
    if (s && *s) sqlite3_bind_text(st, i, s, -1, SQLITE_STATIC);
}

static const char *col(sqlite3_stmt *st, int i) {
    const char *s = (const char *)sqlite3_column_text(st, i);
    return s ? s : "";
}

static bool fail(sqlite3 *db, Buf *out) {
    buf_printf(out, "database error: %s", sqlite3_errmsg(db));
    return false;
}

/* Adds s with line breaks folded, for one-line fields. */
static void add_flat(Buf *b, const char *s, size_t n) {
    buf_reserve(b, n);
    for (size_t i = 0; i < n; i++) b->p[b->n++] = (s[i] == '\n' || s[i] == '\r' || s[i] == '\t') ? ' ' : s[i];
    b->p[b->n] = 0;
}

static const char *const PROJECT_FILTER =
    " AND (?2 IS NULL OR instr(s.project,?2) OR instr(lower(coalesce(s.cwd,'')),?2))";

bool q_list(sqlite3 *db, const SearchOpts *o, Buf *out) {
    Buf sql = { 0 };
    buf_printf(&sql, "SELECT s.id,s.first_ts,s.last_ts,s.events,coalesce(s.title,''),coalesce(s.cwd,s.project)"
                     " FROM sessions s WHERE s.events>0%s"
                     " AND (?3 IS NULL OR s.last_ts>=?3) AND (?4 IS NULL OR s.first_ts<=?4)"
                     " ORDER BY s.last_ts DESC LIMIT ?5", PROJECT_FILTER);
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(db, sql.p, -1, &st, NULL);
    buf_free(&sql);
    if (rc != SQLITE_OK) return fail(db, out);
    bind_opt(st, 2, o->project);
    bind_opt(st, 3, o->since);
    bind_opt(st, 4, o->until);
    sqlite3_bind_int(st, 5, o->limit);
    int n = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW && out->n < OUT_MAX) {
        buf_printf(out, "%s  %.16s .. %.16s  %d events  %s\n    ", col(st, 0), col(st, 1), col(st, 2),
                   sqlite3_column_int(st, 3), col(st, 5));
        const char *t = col(st, 4);
        if (*t) add_flat(out, t, strlen(t)); else buf_puts(out, "(untitled)");
        buf_puts(out, "\n");
        n++;
    }
    bool ok = rc == SQLITE_ROW || rc == SQLITE_DONE;
    if (!ok) fail(db, out);
    else if (!n) buf_puts(out, "No sessions match. Try project=\"all\" or a wider time range.");
    sqlite3_finalize(st);
    return ok;
}

static void add_term(Buf *m, const char *s, size_t n, bool prefix, bool any) {
    if (m->n) buf_puts(m, any ? " OR " : " AND ");
    buf_puts(m, "\"");
    buf_add(m, s, n);
    buf_puts(m, prefix ? "\"*" : "\"");
}

/* Turns free text into an FTS5 expression. Words and CJK runs are separate terms.
 * any=false: all terms, CJK runs as phrases. any=true: any word or any CJK bigram. */
void build_match(const char *q, bool any, Buf *m) {
    const unsigned char *s = (const unsigned char *)q;
    size_t n = strlen(q), i = 0;
    while (i < n) {
        uint32_t c;
        int k = utf8_decode(s + i, n - i, &c);
        int cls = char_class(c);
        if (cls == CH_SEP) { i += (size_t)k; continue; }
        size_t start = i, prev = i, chars = 0, end = i;
        while (i < n) {
            k = utf8_decode(s + i, n - i, &c);
            int cc = char_class(c);
            /* keep path/to/file.c and snake_case together as one phrase */
            bool joiner = cls == CH_WORD && (c == '_' || c == '.' || c == '-' || c == '/' || c == '\\' || c == ':');
            if (cc != cls && !joiner) break;
            i += (size_t)k;
            chars++;
            if (cc == cls) end = i;
            if (any && cls == CH_CJK && chars >= 2) add_term(m, q + prev, i - prev, false, true);
            prev = i - (size_t)k;
        }
        if (!(any && cls == CH_CJK) || chars == 1)
            add_term(m, q + start, end - start, cls == CH_CJK && chars == 1, any);
    }
}

static int search_once(sqlite3 *db, const SearchOpts *o, const char *match, Buf *out, int *count) {
    Buf sql = { 0 };
    buf_printf(&sql,
               "SELECT e.id,e.session_id,e.agent,e.ts,e.role,e.kind,e.tool,coalesce(s.title,''),coalesce(s.cwd,s.project)"
               " FROM events_fts f CROSS JOIN events e ON e.id=f.rowid JOIN sessions s ON s.id=e.session_id"
               " WHERE events_fts MATCH ?1%s"
               " AND (?3 IS NULL OR e.ts>=?3) AND (?4 IS NULL OR e.ts<=?4)"
               " AND (?6 IS NULL OR e.session_id=?6) AND (?7 IS NULL OR e.session_id<>?7)"
               " AND (?8 IS NULL OR e.role=?8) AND (?9 IS NULL OR instr(','||?9||',',','||e.kind||','))"
               "%s ORDER BY f.rank LIMIT ?5",
               PROJECT_FILTER, o->subagents ? "" : " AND e.agent=''");
    sqlite3_stmt *st, *snip = NULL;
    int rc = sqlite3_prepare_v2(db, sql.p, -1, &st, NULL);
    buf_free(&sql);
    /* Snippets need the whole body, so make them only for the rows that are shown. */
    if (rc == SQLITE_OK)
        rc = sqlite3_prepare_v2(db, "SELECT snippet(events_fts,0,'[',']',' ... ',60) FROM events_fts "
                                    "WHERE events_fts MATCH ?1 AND rowid=?2", -1, &snip, NULL);
    if (rc != SQLITE_OK) { sqlite3_finalize(st); return rc; }
    sqlite3_bind_text(st, 1, match, -1, SQLITE_STATIC);
    sqlite3_bind_text(snip, 1, match, -1, SQLITE_STATIC);
    bind_opt(st, 2, o->project);
    bind_opt(st, 3, o->since);
    bind_opt(st, 4, o->until);
    sqlite3_bind_int(st, 5, o->limit);
    bind_opt(st, 6, o->session);
    bind_opt(st, 7, o->exclude_session);
    bind_opt(st, 8, o->role);
    bind_opt(st, 9, o->kinds);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW && out->n < OUT_MAX) {
        const char *agent = col(st, 2), *title = col(st, 7);
        buf_printf(out, "#%lld  %.19s  %s/%s", sqlite3_column_int64(st, 0), col(st, 3), col(st, 4), col(st, 5));
        if (*col(st, 6)) buf_printf(out, " %s", col(st, 6));
        buf_printf(out, "  session=%s", col(st, 1));
        if (*agent) buf_printf(out, " agent=%s", agent);
        buf_printf(out, "  %s", col(st, 8));
        if (*title) { buf_puts(out, "  \""); add_flat(out, title, strlen(title)); buf_puts(out, "\""); }
        buf_puts(out, "\n    ");
        sqlite3_bind_int64(snip, 2, sqlite3_column_int64(st, 0));
        if (sqlite3_step(snip) == SQLITE_ROW) {
            const char *t = col(snip, 0);
            add_flat(out, t, utf8_clip(t, strlen(t), 1500));
        }
        sqlite3_reset(snip);
        buf_puts(out, "\n");
        ++*count;
    }
    sqlite3_finalize(snip);
    sqlite3_finalize(st);
    return rc == SQLITE_ROW ? SQLITE_DONE : rc;
}

bool q_search(sqlite3 *db, const SearchOpts *o, Buf *out) {
    Buf m = { 0 };
    int count = 0;
    build_match(o->query ? o->query : "", false, &m);
    if (!m.n) { buf_puts(out, "The query has no searchable words."); buf_free(&m); return false; }
    int rc = search_once(db, o, m.p, out, &count);
    if (rc == SQLITE_DONE && !count) {
        m.n = 0;
        build_match(o->query, true, &m);
        size_t mark = out->n;
        buf_puts(out, "(nothing contains every term; showing partial matches)\n");
        rc = search_once(db, o, m.p, out, &count);
        if (!count) {
            out->n = mark;
            buf_puts(out, "No matches. Try other words, project=\"all\", kinds=\"all\" or subagents=true.");
        }
    }
    buf_free(&m);
    return rc == SQLITE_DONE ? true : fail(db, out);
}

bool q_event(sqlite3 *db, int64_t id, int64_t offset, Buf *out) {
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, "SELECT session_id,agent,ts,role,kind,tool,body FROM events WHERE id=?1", -1, &st, NULL))
        return fail(db, out);
    sqlite3_bind_int64(st, 1, id);
    bool ok = sqlite3_step(st) == SQLITE_ROW;
    if (!ok) {
        buf_printf(out, "There is no event #%lld.", (long long)id);
    } else {
        const char *body = col(st, 6);
        size_t n = (size_t)sqlite3_column_bytes(st, 6), off = offset > 0 ? (size_t)offset : 0;
        off = utf8_clip(body, n, off);
        size_t take = utf8_clip(body + off, n - off, OUT_MAX);
        buf_printf(out, "#%lld  %.19s  %s/%s %s  session=%s %s%s\n", (long long)id, col(st, 2), col(st, 3), col(st, 4),
                   col(st, 5), col(st, 0), *col(st, 1) ? "agent=" : "", col(st, 1));
        buf_add(out, body + off, take);
        if (off + take < n)
            buf_printf(out, "\n[%zu of %zu bytes shown; continue with event_id=%lld offset=%zu]", off + take, n,
                       (long long)id, off + take);
    }
    sqlite3_finalize(st);
    return ok;
}

bool q_read(sqlite3 *db, const char *session, const char *agent, int64_t around, int64_t from, int limit,
            int max_chars, const char *kinds, Buf *out) {
    sqlite3_stmt *st = NULL;
    char *sid = NULL, *ag = NULL;
    bool ok = false;
    if (around > 0) {
        if (sqlite3_prepare_v2(db, "SELECT session_id,agent FROM events WHERE id=?1", -1, &st, NULL)) return fail(db, out);
        sqlite3_bind_int64(st, 1, around);
        if (sqlite3_step(st) == SQLITE_ROW) { sid = xstrdup(col(st, 0)); ag = xstrdup(col(st, 1)); }
        sqlite3_finalize(st);
        if (!sid) { buf_printf(out, "There is no event #%lld.", (long long)around); return false; }
    } else {
        if (!session || !*session) { buf_puts(out, "Give session_id, around or event_id."); return false; }
        sid = xstrdup(session);
        ag = xstrdup(agent ? agent : "");
    }
#define READ_WHERE \
    " FROM events WHERE session_id=?1 AND agent=?2 AND body<>'' AND " \
    "CASE WHEN ?3 IS NULL THEN kind IN('text','summary','tool_use','tool_result') " \
    "ELSE instr(','||?3||',',','||kind||',') END "
    if (around > 0) { /* start so that the target sits in the middle */
        if (sqlite3_prepare_v2(db, "SELECT min(id) FROM (SELECT id" READ_WHERE "AND id<=?4 ORDER BY id DESC LIMIT ?5)",
                               -1, &st, NULL)) { fail(db, out); goto done; }
        sqlite3_bind_text(st, 1, sid, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, ag, -1, SQLITE_STATIC);
        bind_opt(st, 3, kinds);
        sqlite3_bind_int64(st, 4, around);
        sqlite3_bind_int(st, 5, limit / 2 + 1);
        from = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int64(st, 0) : around;
        sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(db, "SELECT id,ts,role,kind,tool,body" READ_WHERE "AND id>=?4 ORDER BY id LIMIT ?5", -1, &st,
                           NULL)) { fail(db, out); goto done; }
    sqlite3_bind_text(st, 1, sid, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, ag, -1, SQLITE_STATIC);
    bind_opt(st, 3, kinds);
    sqlite3_bind_int64(st, 4, from);
    sqlite3_bind_int(st, 5, limit + 1);
    buf_printf(out, "session=%s%s%s\n", sid, *ag ? " agent=" : "", ag);
    int n = 0, rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        int64_t id = sqlite3_column_int64(st, 0);
        if (n == limit || out->n >= OUT_MAX) { buf_printf(out, "\n[more: from_id=%lld]", (long long)id); break; }
        const char *body = col(st, 5);
        size_t len = (size_t)sqlite3_column_bytes(st, 5);
        size_t take = utf8_clip(body, len, (size_t)max_chars);
        buf_printf(out, "\n#%lld%s  %.19s  %s/%s %s\n", (long long)id, id == around ? " <==" : "", col(st, 1),
                   col(st, 2), col(st, 3), col(st, 4));
        buf_add(out, body, take);
        if (take < len)
            buf_printf(out, "\n[+%zu bytes: event_id=%lld offset=%zu]", len - take, (long long)id, take);
        buf_puts(out, "\n");
        n++;
    }
    ok = rc == SQLITE_ROW || rc == SQLITE_DONE;
    if (!ok) fail(db, out);
    else if (!n) buf_puts(out, "No events here. Check session_id, or pass kinds.");
    sqlite3_finalize(st);
done:
    free(sid);
    free(ag);
    return ok;
}

/* What a session's log holds and what records look like; mainly for the current session after a compaction. */
bool q_describe(sqlite3 *db, const char *session, Buf *out) {
    if (!session) { buf_puts(out, "The current session is not known. Give session_id."); return false; }
    sqlite3_stmt *st = db_prep(db, "SELECT agent='',role,kind,coalesce(tool,''),count(*),min(id),max(id),min(ts),max(ts),sum(length(body)) "
                                   "FROM events WHERE session_id=?1 GROUP BY 1,2,3,4 ORDER BY 1 DESC,5 DESC", "s", session);
    if (!st) return fail(db, out);
    int n = 0;
    buf_printf(out, "session=%s\nwho  role/kind tool: events, ids, time, bytes\n", session);
    while (sqlite3_step(st) == SQLITE_ROW) {
        buf_printf(out, "%s %s/%s %s: %s, #%s..#%s, %.16s..%.16s, %s\n", sqlite3_column_int(st, 0) ? "main" : "subagent", col(st, 1),
                   col(st, 2), col(st, 3), col(st, 4), col(st, 5), col(st, 6), col(st, 7), col(st, 8), col(st, 9));
        n++;
    }
    sqlite3_finalize(st);
    if (!n) { buf_puts(out, "No events. Check session_id."); return false; }
    st = db_prep(db, "SELECT id,substr(ts,1,16) FROM events WHERE session_id=?1 AND agent='' AND kind='summary' ORDER BY id", "s", session);
    buf_puts(out, "\ncompactions (events before each are no longer in the context word for word):");
    for (n = 0; st && sqlite3_step(st) == SQLITE_ROW; n++) buf_printf(out, " #%s %s", col(st, 0), col(st, 1));
    buf_puts(out, n ? "\n" : " none\n");
    sqlite3_finalize(st);
    buf_puts(out, "\nfirst record of each kind in the main conversation:\n");
    st = db_prep(db, "SELECT e.id,e.role,e.kind,e.tool,substr(e.body,1,200) FROM events e JOIN "
                     "(SELECT min(id) i FROM events WHERE session_id=?1 AND agent='' AND body<>'' GROUP BY kind) m ON e.id=m.i ORDER BY e.id", "s", session);
    while (st && sqlite3_step(st) == SQLITE_ROW) {
        buf_printf(out, "#%s %s/%s %s  ", col(st, 0), col(st, 1), col(st, 2), col(st, 3));
        add_flat(out, col(st, 4), strlen(col(st, 4)));
        buf_puts(out, "\n");
    }
    sqlite3_finalize(st);
    buf_puts(out, "\nSearch it: sessions_search with session_id. Read it: sessions_read with session_id and from_id. "
                  "Count or filter it: sessions_query on events(id, session_id, agent, uuid, ts, role, kind, tool, body, raw).");
    return true;
}

static int authorize(void *u, int op, const char *a, const char *b, const char *c, const char *d) {
    (void)u; (void)c; (void)d;
    /* Derived tables have their own tools, and the answers to the checks must not be readable during a replay. */
    if (op == SQLITE_READ && a && !sqlite3_strnicmp(a, "w_", 2)) return SQLITE_DENY;
    switch (op) {
    case SQLITE_SELECT: case SQLITE_READ: case SQLITE_RECURSIVE: return SQLITE_OK;
    case SQLITE_FUNCTION: return b && !sqlite3_stricmp(b, "load_extension") ? SQLITE_DENY : SQLITE_OK;
    case SQLITE_PRAGMA: /* FTS5 itself needs data_version */
        return a && !sqlite3_stricmp(a, "data_version") ? SQLITE_OK : SQLITE_DENY;
    default: return SQLITE_DENY;
    }
}

static int on_progress(void *p) { return now_ms() > *(uint64_t *)p; }

bool q_sql(sqlite3 *db, const char *sql, Buf *out) {
    uint64_t deadline = now_ms() + SQL_MS;
    sqlite3_stmt *st = NULL;
    const char *tail = "";
    bool ok = false;
    sqlite3_set_authorizer(db, authorize, NULL);
    sqlite3_progress_handler(db, 2000, on_progress, &deadline);
    int old = sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 64 << 20);
    if (sqlite3_prepare_v2(db, sql, -1, &st, &tail) != SQLITE_OK) {
        buf_printf(out, "SQL error: %s", sqlite3_errmsg(db));
        goto done;
    }
    while (*tail == ' ' || *tail == '\n' || *tail == '\r' || *tail == '\t' || *tail == ';') tail++;
    if (!st || *tail || !sqlite3_stmt_readonly(st)) {
        buf_puts(out, "Send exactly one SELECT statement.");
        goto done;
    }
    int cols = sqlite3_column_count(st), rows = 0, rc;
    for (int i = 0; i < cols; i++) buf_printf(out, "%s%s", i ? " | " : "", sqlite3_column_name(st, i));
    buf_puts(out, "\n");
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (rows == SQL_ROWS || out->n >= OUT_MAX) { buf_puts(out, "[more rows not shown; narrow the query]\n"); break; }
        for (int i = 0; i < cols; i++) {
            if (i) buf_puts(out, " | ");
            int type = sqlite3_column_type(st, i);
            if (type == SQLITE_NULL) { buf_puts(out, "NULL"); continue; }
            if (type == SQLITE_BLOB) { buf_printf(out, "[blob %d bytes]", sqlite3_column_bytes(st, i)); continue; }
            const char *t = col(st, i);
            size_t n = (size_t)sqlite3_column_bytes(st, i), take = utf8_clip(t, n, SQL_CELL);
            add_flat(out, t, take);
            if (take < n) buf_printf(out, "[+%zu bytes]", n - take);
        }
        buf_puts(out, "\n");
        rows++;
    }
    ok = rc == SQLITE_ROW || rc == SQLITE_DONE;
    if (rc == SQLITE_INTERRUPT) buf_printf(out, "Stopped: the query ran longer than %d s.", SQL_MS / 1000);
    else if (!ok) buf_printf(out, "SQL error: %s", sqlite3_errmsg(db));
    else buf_printf(out, "(%d rows)", rows);
done:
    sqlite3_finalize(st);
    sqlite3_limit(db, SQLITE_LIMIT_LENGTH, old);
    sqlite3_progress_handler(db, 0, NULL, NULL);
    sqlite3_set_authorizer(db, NULL, NULL);
    return ok;
}

void q_stats(sqlite3 *db, Buf *out) {
    buf_printf(out, "sessions: %lld\nevents:   %lld\nfiles:    %lld\nsize:     %.1f MB\n",
               (long long)db_int(db, "SELECT count(*) FROM sessions WHERE events>0"),
               (long long)db_int(db, "SELECT count(*) FROM events"),
               (long long)db_int(db, "SELECT count(*) FROM sources"),
               (double)(db_int(db, "PRAGMA page_count") * db_int(db, "PRAGMA page_size")) / 1048576.0);
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, "SELECT role||'/'||kind,count(*) FROM events GROUP BY 1 ORDER BY 2 DESC", -1, &st, NULL))
        return;
    while (sqlite3_step(st) == SQLITE_ROW) buf_printf(out, "  %-24s %d\n", col(st, 0), sqlite3_column_int(st, 1));
    sqlite3_finalize(st);
}
