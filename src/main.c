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
    "Notes derived from the log (optional; the log itself never changes):\n"
    "  cmem dream                  let claude consolidate unseen sessions into notes; costs money\n"
    "       --sessions <n>         how many, latest first (default 5)\n"
    "       --variants <1-3>       write several versions, replay the checks on each, keep the best\n"
    "       --replay               the same comparison with one version\n"
    "       --checks <n>           how many checks to replay (default 10, at most 60)\n"
    "       --project <folder>  --model <name>  --budget <dollars per claude run, default 3>\n"
    "  cmem checks                 the questions used for comparing\n"
    "  cmem checks add [n]         let claude write n more from the log (default 5); costs money\n"
    "  cmem checks import <file>   JSON: [{\"question\", \"gold\", \"cwd\"}]\n"
    "  cmem checks drop <id|all>\n"
    "  cmem wiki [page]            the notes, or one of them\n"
    "  cmem wiki use <store>       go back to an earlier version; 0 = no notes\n"
    "  cmem context [folder]       what a new session in that folder is told\n\n"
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

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* The rest of the arguments when they start with word, else NULL. */
static const char *after(const char *arg, const char *word) {
    size_t n = strlen(word);
    return !strncmp(arg, word, n) && (!arg[n] || arg[n] == ' ') ? arg + n + (arg[n] == ' ') : NULL;
}

static void print_rows(sqlite3 *db, const char *sql, const char *none) {
    sqlite3_stmt *st = db_prep(db, sql, "");
    int n = 0;
    for (; st && sqlite3_step(st) == SQLITE_ROW; n++) puts(db_col(st, 0));
    sqlite3_finalize(st);
    if (!n) puts(none);
}

static int cmd_views(const char *cmd, const char *db_path, const char *root, const char *arg, const DreamOpts *d) {
    const char *rest;
    if (!strcmp(cmd, "dream")) return dream_run(db_path, root, d);
    if (*cmd == 'c' && cmd[1] == 'h') {
        if ((rest = after(arg, "add"))) return checks_add(db_path, root, clamp(*rest ? atoi(rest) : 5, 1, 20), d);
        if ((rest = after(arg, "import"))) return checks_import(db_path, rest);
    }
    sqlite3 *db = db_open_rw(db_path);
    if (!db) return 1;
    int64_t store = wiki_active(db);
    Buf out = { 0 };
    bool ok = true;
    if (!strcmp(cmd, "checks")) {
        if ((rest = after(arg, "drop"))) {
            const char *id = strcmp(rest, "all") ? rest : NULL;
            ok = (!id || atoi(id)) && db_run(db, "DELETE FROM w_checks WHERE ?1 IS NULL OR id=?1", "s", id);
            if (ok) printf("%d checks dropped.\n", sqlite3_changes(db));
            db_run(db, "DELETE FROM w_check_refs WHERE check_id NOT IN(SELECT id FROM w_checks)", "");
            db_run(db, "DELETE FROM w_replays WHERE check_id NOT IN(SELECT id FROM w_checks)", "");
        } else print_rows(db, "SELECT id||'  '||question||char(10)||'      '||gold FROM w_checks ORDER BY id", "No checks yet.");
    } else if (!strcmp(cmd, "context")) {
        char *dir = *arg ? path_full(arg) : current_dir(), *key = dir ? path_key(dir) : NULL;
        mcp_instructions(db, store, ROLE_TASK, key, &out);
    } else if ((rest = after(arg, "use"))) {
        char *end;
        int64_t to = strtoll(rest, &end, 10);
        ok = *rest && !*end && to >= 0 && wiki_promote(db, to, -1);
        printf(!ok ? "There is no such store.\n" : to ? "Store %lld is active.\n" : "The notes are off.\n", (long long)to);
    } else if (*arg) ok = wiki_read(db, store, arg, false, &out);
    else {
        print_rows(db, "SELECT 'store '||id||'  '||state||'  '||created||'  '||note||iif(error IS NULL,'',printf('  error %.3f cost $%.2f',error,usd)) "
                       "FROM w_stores WHERE state<>'rejected' ORDER BY id", "No notes yet: \"cmem dream\" writes them.");
        puts("");
        print_rows(db, "SELECT CASE WHEN topic THEN 'topic ' WHEN hot THEN 'hot   ' ELSE '      ' END||slug||'  '||title||char(10)||'        '||summary "
                       "FROM w_pages WHERE store=(SELECT max(id) FROM w_stores WHERE state='active') ORDER BY topic=0,topic,slug", "");
    }
    if (out.n) puts(out.p);
    buf_free(&out);
    sqlite3_close(db);
    return !ok;
}

int cmem_main(int argc, char **argv) {
    char *db_path = env_get("CMEM_DB"), *root = NULL, *cmd = NULL;
    char *home = env_get(HOME_VAR), *conf = env_get("CLAUDE_CONFIG_DIR");
    Buf rest = { 0 };
    bool all = false, frozen = false;
    Role role = ROLE_TASK;
    int64_t store = -1;
    DreamOpts d = { .sessions = 5, .variants = 1, .checks = 10, .budget = 3 };
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (!strcmp(a, "--db") && i + 1 < argc) db_path = argv[++i];
        else if (!strcmp(a, "--root") && i + 1 < argc) root = argv[++i];
        else if (!strcmp(a, "--all")) all = true;
        else if (!strcmp(a, "--replay")) d.replay = true;
        else if (!strcmp(a, "--frozen")) frozen = true; /* this and the next two: how dream starts servers */
        else if (!strcmp(a, "--store") && i + 1 < argc) store = strtoll(argv[++i], NULL, 10);
        else if (!strcmp(a, "--role") && i + 1 < argc) {
            a = argv[++i];
            role = !strcmp(a, "dream") ? ROLE_DREAM : !strcmp(a, "exam") ? ROLE_EXAM : !strcmp(a, "replay") ? ROLE_REPLAY : ROLE_TASK;
        }
        else if (!strcmp(a, "--model") && i + 1 < argc) d.model = argv[++i];
        else if (!strcmp(a, "--project") && i + 1 < argc) d.project = path_key(path_full(argv[++i]));
        else if (!strcmp(a, "--budget") && i + 1 < argc) d.budget = atof(argv[++i]);
        else if (!strcmp(a, "--sessions") && i + 1 < argc) d.sessions = clamp(atoi(argv[++i]), 1, 100);
        else if (!strcmp(a, "--variants") && i + 1 < argc) d.variants = clamp(atoi(argv[++i]), 1, 3);
        else if (!strcmp(a, "--checks") && i + 1 < argc) d.checks = clamp(atoi(argv[++i]), 1, 60);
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
        return *cmd == 'i' ? cmd_import(db_path, root) : mcp_serve(db_path, root, role, store, frozen);
    }
    if (!strcmp(cmd, "dream") || !strcmp(cmd, "checks") || !strcmp(cmd, "wiki") || !strcmp(cmd, "context"))
        return cmd_views(cmd, db_path, root, arg, &d);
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
