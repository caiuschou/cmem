#include "cmem.h"

static const char USAGE[] =
    "cmem " CMEM_VERSION " - searchable raw log of Claude Code sessions\n\n"
    "  cmem import                 import all transcripts (safe to repeat)\n"
    "  cmem search <words> [--all] search; --all also covers tool calls, tool output and subagents\n"
    "  cmem list [n]               recent sessions\n"
    "  cmem read <event-id>        turns around an event\n"
    "  cmem show <event-id>        one event in full\n"
    "  cmem sql <select>           read-only SQL\n"
    "  cmem stats                  counts and size\n"
    "  cmem forget <session-id>    erase a session and never import it again\n"
    "  cmem rebuild                rebuild the full-text index\n"
    "  cmem serve                  MCP server on stdio, with live import\n\n"
#ifdef _WIN32
    "Options: --db <file>    default %CMEM_DB%, else %USERPROFILE%\\.cmem\\cmem.db\n"
    "         --root <dir>   default %CLAUDE_CONFIG_DIR%\\projects, else %USERPROFILE%\\.claude\\projects\n";
#else
    "Options: --db <file>    default $CMEM_DB, else ~/.cmem/cmem.db\n"
    "         --root <dir>   default $CLAUDE_CONFIG_DIR/projects, else ~/.claude/projects\n";
#endif

static char *join(const char *a, const char *b) {
    Buf r = { 0 };
    buf_puts(&r, a);
    buf_puts(&r, b);
    return r.p;
}

static int cmd_import(const char *db_path, const char *root) {
    sqlite3 *db = db_open_rw(db_path);
    Ingest *in = db ? ingest_open(db, root) : NULL;
    if (!in) return 1;
    IngestStats st = { 0 };
    uint64_t t = now_ms();
    ingest_scan(in, 0, NULL, &st);
    printf("%lld files read, %.1f MB in %.1f s\n%lld events added, %lld duplicates (%lld with different text), %lld other records skipped, %lld unreadable lines\n",
           (long long)st.files, (double)st.bytes / 1048576.0, (double)(now_ms() - t) / 1000.0,
           (long long)st.inserted, (long long)st.duplicate, (long long)st.differing, (long long)st.ignored, (long long)st.bad);
    ingest_close(in);
    db_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)");
    sqlite3_close(db);
    if (st.incomplete) fputs("Some files could not be finished; run import again.\n", stderr);
    return st.incomplete;
}

int cmem_main(int argc, char **argv) {
    char *db_path = env_get("CMEM_DB"), *root = NULL, *cmd = NULL;
    char *home = env_get(HOME_VAR), *conf = env_get("CLAUDE_CONFIG_DIR");
    Buf rest = { 0 };
    bool all = false;
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (!strcmp(a, "--db") && i + 1 < argc) db_path = argv[++i];
        else if (!strcmp(a, "--root") && i + 1 < argc) root = argv[++i];
        else if (!strcmp(a, "--all")) all = true;
        else if (!cmd) cmd = a;
        else { if (rest.n) buf_puts(&rest, " "); buf_puts(&rest, a); }
    }
    const char *arg = rest.n ? rest.p : "";
    if (!cmd || !strcmp(cmd, "help") || !strcmp(cmd, "--help")) { fputs(USAGE, stdout); return cmd ? 0 : 2; }
    if (!home) home = xstrdup(".");
    if (!db_path) db_path = join(home, SEP_S ".cmem" SEP_S "cmem.db");
    if (!root) root = conf ? join(conf, SEP_S "projects") : join(home, SEP_S ".claude" SEP_S "projects");
    db_path = path_full(db_path);
    root = path_full(root);

    if (!strcmp(cmd, "import") || !strcmp(cmd, "serve")) {
        make_parents(db_path);
        return *cmd == 'i' ? cmd_import(db_path, root) : mcp_serve(db_path, root);
    }
    if (!strcmp(cmd, "forget") || !strcmp(cmd, "rebuild")) {
        if (*cmd == 'f' && !*arg) { fputs("forget needs a session id\n", stderr); return 2; }
        sqlite3 *db = db_open_rw(db_path);
        if (!db) return 1;
        int rc;
        if (*cmd == 'f') {
            rc = db_forget(db, arg);
            if (rc >= 0) printf("%d events erased. Claude Code's own transcript file is not touched.\n", rc);
            rc = rc < 0;
        } else {
            rc = db_exec(db, "INSERT INTO events_fts(events_fts) VALUES('rebuild')") != SQLITE_OK;
        }
        sqlite3_close(db);
        return rc;
    }

    Buf out = { 0 };
    SearchOpts o = { 0 };
    bool ok = true;
    sqlite3 *db = db_open_ro(db_path);
    if (!db) { fputs("Run \"cmem import\" first.\n", stderr); return 1; }
    if (!strcmp(cmd, "search")) {
        o.query = arg;
        o.kinds = all ? NULL : "text";
        o.subagents = all;
        o.limit = 10;
        ok = q_search(db, &o, &out);
    } else if (!strcmp(cmd, "list")) {
        o.limit = atoi(arg) > 0 ? atoi(arg) : 20;
        ok = q_list(db, &o, &out);
    } else if (!strcmp(cmd, "read")) ok = q_read(db, NULL, NULL, strtoll(arg, NULL, 10), 0, 20, 1500, NULL, &out);
    else if (!strcmp(cmd, "show")) ok = q_event(db, strtoll(arg, NULL, 10), 0, &out);
    else if (!strcmp(cmd, "sql")) ok = q_sql(db, arg, &out);
    else if (!strcmp(cmd, "stats")) q_stats(db, &out);
    else { fputs(USAGE, stderr); ok = false; }
    sqlite3_close(db);
    if (out.n) { fwrite(out.p, 1, out.n, ok ? stdout : stderr); fputc('\n', ok ? stdout : stderr); }
    return !ok;
}
