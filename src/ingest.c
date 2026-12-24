/* Incremental import of Claude Code transcripts (~/.claude/projects/<project>/...jsonl).
 *
 * The rows of a chunk and the file offset after it are committed together, so a
 * crash rolls both back and the next run re-reads from the old offset.
 *
 * The transcript format is internal to Claude Code and can change. Everything
 * that knows about it is in extract_body() and import_line(); raw keeps the
 * original line so rows can be re-derived later.
 */
#include "cmem.h"

#define CHUNK    (8u << 20)
#define HEAD_MAX 256

struct Ingest {
    sqlite3 *db;
    char    *root;
    size_t   root_len;
    sqlite3_stmt *get_src, *put_src, *ins, *fts, *touch, *title, *forgotten, *same;
};

static const char *const SQL_TOUCH =
    "INSERT INTO sessions(id,project,cwd,first_ts,last_ts,events) VALUES(?1,?2,?3,?4,?4,1) "
    "ON CONFLICT(id) DO UPDATE SET events=events+1, cwd=coalesce(cwd,excluded.cwd),"
    " first_ts=min(coalesce(first_ts,excluded.first_ts),coalesce(excluded.first_ts,first_ts)),"
    " last_ts=max(coalesce(last_ts,excluded.last_ts),coalesce(excluded.last_ts,last_ts))";

Ingest *ingest_open(sqlite3 *db, const char *root) {
    Ingest *in = xmalloc(sizeof *in);
    memset(in, 0, sizeof *in);
    in->db = db;
    in->root = xstrdup(root);
    in->root_len = strlen(root);
    struct { sqlite3_stmt **st; const char *sql; } q[] = {
        { &in->get_src, "SELECT offset,head_len,head_hash FROM sources WHERE path=?1" },
        { &in->put_src, "INSERT INTO sources VALUES(?1,?2,?3,?4) ON CONFLICT(path) DO UPDATE SET "
                        "offset=excluded.offset,head_len=excluded.head_len,head_hash=excluded.head_hash" },
        { &in->ins, "INSERT INTO events(session_id,agent,uuid,ts,role,kind,tool,body,raw) "
                    "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9) ON CONFLICT DO NOTHING" },
        { &in->fts, "INSERT INTO events_fts(rowid,body) VALUES(?1,?2)" },
        { &in->touch, SQL_TOUCH },
        /* a title the user set (rank 2) is never replaced by a generated one (rank 1) */
        { &in->title, "INSERT INTO sessions(id,project,title,title_rank) VALUES(?1,?2,?3,?4) ON CONFLICT(id) DO UPDATE "
                      "SET title=excluded.title,title_rank=excluded.title_rank WHERE excluded.title_rank>=title_rank" },
        { &in->forgotten, "SELECT 1 FROM forgotten WHERE session_id=?1" },
        { &in->same, "SELECT body=?4 FROM events WHERE session_id=?1 AND agent=?2 AND uuid=?3" },
    };
    for (size_t i = 0; i < sizeof q / sizeof *q; i++)
        if (sqlite3_prepare_v3(db, q[i].sql, -1, SQLITE_PREPARE_PERSISTENT, q[i].st, NULL) != SQLITE_OK) {
            logmsg("ingest: %s", sqlite3_errmsg(db));
            ingest_close(in);
            return NULL;
        }
    return in;
}

void ingest_close(Ingest *in) {
    if (!in) return;
    sqlite3_stmt *all[] = { in->get_src, in->put_src, in->ins, in->fts, in->touch, in->title, in->forgotten,
                            in->same };
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) sqlite3_finalize(all[i]);
    free(in->root);
    free(in);
}

static int finish(sqlite3_stmt *st) {
    int rc = sqlite3_step(st);
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    return rc == SQLITE_DONE || rc == SQLITE_ROW ? SQLITE_OK : rc;
}

static void bind_str(sqlite3_stmt *st, int i, yyjson_val *v) {
    if (yyjson_is_str(v)) sqlite3_bind_text(st, i, yyjson_get_str(v), (int)yyjson_get_len(v), SQLITE_STATIC);
}

static void add_val(Buf *b, yyjson_val *v) {
    if (!yyjson_is_str(v)) return;
    if (b->n) buf_add(b, "\n", 1);
    buf_add(b, yyjson_get_str(v), yyjson_get_len(v));
}

/* Tool input: every string value, so commands read as commands rather than escaped JSON. */
static void add_input(Buf *b, const char *key, size_t klen, yyjson_val *v, int depth) {
    if (depth > 32) return;
    size_t i, max;
    yyjson_val *k, *x;
    if (yyjson_is_obj(v)) {
        yyjson_obj_foreach(v, i, max, k, x) add_input(b, yyjson_get_str(k), yyjson_get_len(k), x, depth + 1);
    } else if (yyjson_is_arr(v)) {
        yyjson_arr_foreach(v, i, max, x) add_input(b, key, klen, x, depth + 1);
    } else if (!yyjson_is_null(v)) {
        if (b->n) buf_add(b, "\n", 1);
        buf_add(b, key, klen);
        buf_add(b, ": ", 2);
        if (yyjson_is_str(v)) buf_add(b, yyjson_get_str(v), yyjson_get_len(v));
        else if (yyjson_is_bool(v)) buf_puts(b, yyjson_get_bool(v) ? "true" : "false");
        else buf_printf(b, "%.15g", yyjson_get_num(v));
    }
}

/* Fills body; returns the kind of the event. Text wins when a message mixes blocks. */
static const char *extract_body(yyjson_val *content, Buf *body, yyjson_val **tool) {
    if (yyjson_is_str(content)) { add_val(body, content); return "text"; }
    const char *kind = NULL;
    size_t i, max;
    yyjson_val *b;
    yyjson_arr_foreach(content, i, max, b) {
        yyjson_val *tv = yyjson_obj_get(b, "type");
        const char *t = yyjson_is_str(tv) ? yyjson_get_str(tv) : "";
        const char *k = "other";
        if (!strcmp(t, "text")) {
            add_val(body, yyjson_obj_get(b, "text"));
            k = "text";
        } else if (!strcmp(t, "thinking")) {
            add_val(body, yyjson_obj_get(b, "thinking"));
            k = "thinking";
        } else if (!strcmp(t, "tool_use")) {
            *tool = yyjson_obj_get(b, "name");
            add_val(body, *tool);
            add_input(body, "input", 5, yyjson_obj_get(b, "input"), 0);
            k = "tool_use";
        } else if (!strcmp(t, "tool_result")) {
            yyjson_val *c = yyjson_obj_get(b, "content"), *x;
            size_t j, m;
            add_val(body, c);
            yyjson_arr_foreach(c, j, m, x) add_val(body, yyjson_obj_get(x, "text"));
            k = "tool_result";
        } else if (*t) { /* image, document, ...: the data stays in raw */
            if (body->n) buf_add(body, "\n", 1);
            buf_printf(body, "[%s]", t);
        }
        if (!kind || !strcmp(k, "text")) kind = k;
    }
    return kind ? kind : "other";
}

/* yyjson rejects a line with an unpaired \uD800..\uDFFF escape, which JavaScript happily writes.
 * Returns a copy with each of them replaced by \uFFFD. */
static char *fix_surrogates(const char *s, size_t n) {
    char *o = xmalloc(n);
    memcpy(o, s, n);
    for (size_t i = 0; i + 6 <= n;) {
        if (o[i] != '\\') { i++; continue; }
        if (o[i + 1] != 'u') { i += 2; continue; }
        char hi = o[i + 2] | 32, k = o[i + 3] | 32;
        if (hi != 'd' || !strchr("89abcdef", k)) { i += 6; continue; }
        bool high = strchr("89ab", k) != NULL;
        if (high && i + 12 <= n && o[i + 6] == '\\' && o[i + 7] == 'u' && (o[i + 8] | 32) == 'd' &&
            strchr("cdef", o[i + 9] | 32)) { i += 12; continue; }
        memcpy(o + i + 2, "FFFD", 4);
        i += 6;
    }
    return o;
}

typedef struct { const char *project, *stem, *agent; } FileInfo;

static int import_line(Ingest *in, const FileInfo *fi, const char *line, size_t n, IngestStats *st) {
    while (n && (line[n - 1] == '\r' || line[n - 1] == ' ')) n--;
    if (!n) return SQLITE_OK;
    yyjson_doc *doc = yyjson_read(line, n, YYJSON_READ_ALLOW_INVALID_UNICODE);
    if (!doc) {
        char *fixed = fix_surrogates(line, n);
        doc = yyjson_read(fixed, n, YYJSON_READ_ALLOW_INVALID_UNICODE);
        free(fixed);
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) { st->bad++; yyjson_doc_free(doc); return SQLITE_OK; }

    int rc = SQLITE_OK;
    Buf body = { 0 };
    yyjson_val *tv = yyjson_obj_get(root, "type"), *sv = yyjson_obj_get(root, "sessionId");
    yyjson_val *uuid = yyjson_obj_get(root, "uuid"), *tool = NULL;
    const char *type = yyjson_is_str(tv) ? yyjson_get_str(tv) : "";
    const char *sid = yyjson_is_str(sv) ? yyjson_get_str(sv) : fi->stem;

    sqlite3_bind_text(in->forgotten, 1, sid, -1, SQLITE_STATIC);
    bool skip = sqlite3_step(in->forgotten) == SQLITE_ROW;
    sqlite3_reset(in->forgotten);
    if (skip) { st->ignored++; goto done; }

    bool custom = !strcmp(type, "custom-title");
    if (custom || !strcmp(type, "ai-title")) {
        yyjson_val *t = yyjson_obj_get(root, custom ? "customTitle" : "aiTitle");
        if (yyjson_is_str(t) && !*fi->agent) {
            sqlite3_bind_text(in->title, 1, sid, -1, SQLITE_STATIC);
            sqlite3_bind_text(in->title, 2, fi->project, -1, SQLITE_STATIC);
            bind_str(in->title, 3, t);
            sqlite3_bind_int(in->title, 4, custom ? 2 : 1);
            rc = finish(in->title);
        }
        goto done;
    }

    bool chat = !strcmp(type, "user") || !strcmp(type, "assistant");
    if (!yyjson_is_str(uuid) || !(chat || !strcmp(type, "attachment") || !strcmp(type, "system"))) {
        st->ignored++;
        goto done;
    }
    const char *kind = type; /* attachments are harness context: raw is kept, nothing is indexed */
    if (chat) {
        kind = extract_body(yyjson_obj_get(yyjson_obj_get(root, "message"), "content"), &body, &tool);
        if (!strcmp(kind, "text") && yyjson_get_bool(yyjson_obj_get(root, "isMeta"))) kind = "meta";
        if (yyjson_get_bool(yyjson_obj_get(root, "isCompactSummary"))) kind = "summary";
    } else if (!strcmp(type, "system")) {
        add_val(&body, yyjson_obj_get(root, "content"));
    }

    yyjson_val *ts = yyjson_obj_get(root, "timestamp");
    sqlite3_bind_text(in->ins, 1, sid, -1, SQLITE_STATIC);
    sqlite3_bind_text(in->ins, 2, fi->agent, -1, SQLITE_STATIC);
    bind_str(in->ins, 3, uuid);
    bind_str(in->ins, 4, ts);
    sqlite3_bind_text(in->ins, 5, type, -1, SQLITE_STATIC);
    sqlite3_bind_text(in->ins, 6, kind, -1, SQLITE_STATIC);
    bind_str(in->ins, 7, tool);
    sqlite3_bind_text(in->ins, 8, body.n ? body.p : "", (int)body.n, SQLITE_STATIC);
    sqlite3_bind_text(in->ins, 9, line, (int)n, SQLITE_STATIC);
    if ((rc = finish(in->ins)) != SQLITE_OK) goto done;
    if (!sqlite3_changes(in->db)) {
        st->duplicate++;
        sqlite3_bind_text(in->same, 1, sid, -1, SQLITE_STATIC);
        sqlite3_bind_text(in->same, 2, fi->agent, -1, SQLITE_STATIC);
        bind_str(in->same, 3, uuid);
        sqlite3_bind_text(in->same, 4, body.n ? body.p : "", (int)body.n, SQLITE_STATIC);
        if (sqlite3_step(in->same) == SQLITE_ROW && !sqlite3_column_int(in->same, 0)) st->differing++;
        sqlite3_reset(in->same);
        goto done;
    }
    st->inserted++;

    /* Always add a row, even when empty: 'forget' and 'rebuild' assume a 1:1 mapping. */
    sqlite3_bind_int64(in->fts, 1, sqlite3_last_insert_rowid(in->db));
    sqlite3_bind_text(in->fts, 2, body.n ? body.p : "", (int)body.n, SQLITE_STATIC);
    if ((rc = finish(in->fts)) != SQLITE_OK) goto done;

    sqlite3_bind_text(in->touch, 1, sid, -1, SQLITE_STATIC);
    sqlite3_bind_text(in->touch, 2, fi->project, -1, SQLITE_STATIC);
    bind_str(in->touch, 3, yyjson_obj_get(root, "cwd"));
    bind_str(in->touch, 4, ts);
    rc = finish(in->touch);
done:
    buf_free(&body);
    yyjson_doc_free(doc);
    return rc;
}

/* Imports complete new lines. false = could not finish; the file stays pending. */
bool ingest_file(Ingest *in, const char *path, uint64_t deadline, IngestStats *st) {
    bool gone;
    File *f = file_open(path, &gone);
    if (!f) return gone; /* deleted: nothing left to do */

    /* <root>/<project>/<session>.jsonl  or  <root>/<project>/<session>/subagents/.../agent-<id>.jsonl */
    const char *rel = path + in->root_len, *base = strrchr(path, SEP);
    while (*rel == SEP) rel++;
    char *project = xstrdup(rel), *stem = xstrdup(base ? base + 1 : path);
    project[strcspn(project, SEP_S)] = 0;
    lower_ascii(project);
    char *dot = strrchr(stem, '.');
    if (dot) *dot = 0;
    FileInfo fi = { project, stem, strstr(path, SEP_S "subagents" SEP_S) ? stem : "" };
    if (!strncmp(fi.agent, "agent-", 6)) fi.agent += 6;

    Buf buf = { 0 };
    bool ok = true, more = true;
    size_t want = CHUNK;
    st->files++;
    while (more && ok) {
        int64_t size = file_size(f);
        if (size < 0) { ok = false; break; }
        /* Cheap check without the write lock; repeated under it below. */
        sqlite3_bind_text(in->get_src, 1, path, -1, SQLITE_STATIC);
        bool known = sqlite3_step(in->get_src) == SQLITE_ROW && sqlite3_column_int64(in->get_src, 0) == size;
        sqlite3_reset(in->get_src);
        if (known) break;
        if (deadline && now_ms() > deadline) { ok = false; break; }
        if (db_exec(in->db, "BEGIN IMMEDIATE") != SQLITE_OK) { ok = false; break; }

        int64_t off = 0, head_len = 0, head_hash = 0;
        sqlite3_bind_text(in->get_src, 1, path, -1, SQLITE_STATIC);
        if (sqlite3_step(in->get_src) == SQLITE_ROW) {
            off = sqlite3_column_int64(in->get_src, 0);
            head_len = sqlite3_column_int64(in->get_src, 1);
            head_hash = sqlite3_column_int64(in->get_src, 2);
        }
        sqlite3_reset(in->get_src);

        char head[HEAD_MAX];
        size_t got;
        ok = file_read_at(f, 0, head, HEAD_MAX, &got);
        if (off && (size < off || (int64_t)got < head_len ||
                    (int64_t)fnv1a(head, (size_t)head_len) != head_hash))
            off = 0; /* replaced or truncated: re-read, duplicates are dropped by uuid */
        head_len = (int64_t)got;
        head_hash = (int64_t)fnv1a(head, got);

        buf.n = 0;
        buf_reserve(&buf, want);
        ok = ok && file_read_at(f, off, buf.p, want, &got);
        size_t end = got;
        while (ok && end && buf.p[end - 1] != '\n') end--;
        IngestStats d = { 0 };
        int rc = SQLITE_OK;
        for (size_t a = 0; ok && a < end && rc == SQLITE_OK;) {
            size_t len = (size_t)((char *)memchr(buf.p + a, '\n', end - a) - (buf.p + a));
            rc = import_line(in, &fi, buf.p + a, len, &d);
            a += len + 1;
        }
        if (ok && rc == SQLITE_OK && end) {
            sqlite3_bind_text(in->put_src, 1, path, -1, SQLITE_STATIC);
            sqlite3_bind_int64(in->put_src, 2, off + (int64_t)end);
            sqlite3_bind_int64(in->put_src, 3, head_len);
            sqlite3_bind_int64(in->put_src, 4, head_hash);
            rc = finish(in->put_src);
        }
        if (ok && rc == SQLITE_OK) rc = db_exec(in->db, "COMMIT");
        if (!ok || rc != SQLITE_OK) {
            logmsg("import of %s failed: %s", path, ok ? sqlite3_errmsg(in->db) : "read error");
            if (!sqlite3_get_autocommit(in->db)) db_exec(in->db, "ROLLBACK");
            ok = false;
            break;
        }
        st->bytes += (int64_t)end;
        st->inserted += d.inserted;
        st->duplicate += d.duplicate;
        st->differing += d.differing;
        st->ignored += d.ignored;
        st->bad += d.bad;
        more = got == want;                          /* a full buffer: there is more to read */
        if (more && !end && want < (1u << 30)) want *= 2; /* one line longer than the buffer */
        else if (more && !end) { logmsg("line over 1 GB in %s, giving up", path); ok = false; }
        else want = CHUNK;
    }
    if (!ok) st->incomplete = true;
    buf_free(&buf);
    free(project);
    free(stem);
    file_close(f);
    return ok;
}

typedef struct {
    Ingest *in;
    uint64_t deadline;
    const volatile int *stop;
    IngestStats *st;
} Scan;

static bool scan_entry(void *ctx, const char *path, bool is_dir, int64_t size) {
    Scan *s = ctx;
    if (s->stop && *s->stop) return false;
    if (s->deadline && now_ms() > s->deadline) { s->st->incomplete = true; return false; }
    if (is_dir) { dir_each(path, scan_entry, s); return true; }
    if (!is_transcript(path)) return true;
    bool same = false;
    if (size >= 0) {
        sqlite3_stmt *q = s->in->get_src;
        sqlite3_bind_text(q, 1, path, -1, SQLITE_STATIC);
        same = sqlite3_step(q) == SQLITE_ROW && sqlite3_column_int64(q, 0) == size;
        sqlite3_reset(q);
    }
    if (!same) ingest_file(s->in, path, s->deadline, s->st);
    return true;
}

void ingest_scan(Ingest *in, uint64_t deadline, const volatile int *stop, IngestStats *st) {
    Scan s = { in, deadline, stop, st };
    dir_each(in->root, scan_entry, &s);
}

bool is_transcript(const char *path) {
    size_t n = strlen(path);
    return n > 6 && !sqlite3_stricmp(path + n - 6, ".jsonl");
}
