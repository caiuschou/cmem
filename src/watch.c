/* Background thread that imports transcript lines as they are written.
 *
 * Every `cmem serve` has one, but a lock lets only one per database do
 * the work; when that process exits, another takes over. Two of them running at
 * once would be harmless (see ingest.c), just wasteful.
 */
#include "cmem.h"

#define DEBOUNCE_MS 100
#define POLL_MS     2000               /* notifications can be late or lost */
#define IDLE_MS     (10 * 60 * 1000)   /* stop polling a file after this long without changes */
#define RETRY_MS    2000

struct Watcher {
    char *db_path, *root;
    Notifier *n;
};

typedef struct { char *path; uint64_t seen; } Active;
typedef struct { Active *v; size_t n, cap; } ActiveSet;

static void active_add(void *ctx, const char *path) {
    ActiveSet *s = ctx;
    if (!is_transcript(path)) return;
    for (size_t i = 0; i < s->n; i++)
        if (path_same(s->v[i].path, path)) { s->v[i].seen = now_ms(); return; }
    if (s->n == s->cap) s->v = xrealloc(s->v, (s->cap = s->cap ? s->cap * 2 : 16) * sizeof *s->v);
    s->v[s->n++] = (Active){ xstrdup(path), now_ms() };
}

static void active_sync(ActiveSet *s, Ingest *in, const volatile int *stop) {
    for (size_t i = 0; i < s->n && !*stop;) {
        IngestStats st = { 0 };
        bool ok = ingest_file(in, s->v[i].path, 0, &st);
        if (st.inserted) s->v[i].seen = now_ms();
        if (ok && now_ms() - s->v[i].seen > IDLE_MS) {
            free(s->v[i].path);
            s->v[i] = s->v[--s->n];
        } else i++;
    }
}

/* Returns when stopping, or when the directory has to be opened again. */
static void watch_loop(Watcher *w, Ingest *in, ActiveSet *set) {
    const volatile int *stop = notify_stopping(w->n);
    if (!notify_open(w->n, w->root)) return;
    bool rescan = true; /* after opening, so nothing written in between is missed */
    while (!*stop) {
        if (rescan) {
            IngestStats st = { 0 };
            ingest_scan(in, 0, stop, &st);
            if (st.inserted) logmsg("imported %lld events", (long long)st.inserted);
            rescan = st.incomplete;
        }
        int r = notify_wait(w->n, POLL_MS, active_add, set);
        if (r == NOTIFY_STOP || r == NOTIFY_LOST) break;
        if (r == NOTIFY_RESCAN) rescan = true;
        /* Let a burst of writes settle. Changes meanwhile are queued. */
        if (r == NOTIFY_CHANGED && notify_sleep(w->n, DEBOUNCE_MS)) break;
        active_sync(set, in, stop);
    }
    notify_close(w->n);
}

static void watch_main(void *arg) {
    Watcher *w = arg;
    if (!notify_lock(w->n, w->db_path)) return;
    sqlite3 *db = db_open_rw(w->db_path);
    Ingest *in = db ? ingest_open(db, w->root) : NULL;
    if (in) {
        ActiveSet set = { 0 };
        do watch_loop(w, in, &set); while (!notify_sleep(w->n, RETRY_MS));
        for (size_t i = 0; i < set.n; i++) free(set.v[i].path);
        free(set.v);
    }
    ingest_close(in);
    sqlite3_close(db);
    notify_unlock(w->n);
}

Watcher *watch_start(const char *db_path, const char *root) {
    Watcher *w = xmalloc(sizeof *w);
    w->db_path = xstrdup(db_path);
    w->root = xstrdup(root);
    w->n = notify_new();
    notify_start(w->n, watch_main, w);
    return w;
}

void watch_stop(Watcher *w) {
    notify_stop(w->n, 10000); /* a chunk in progress finishes; if not, SQLite rolls it back */
    /* w itself is left to process exit, in case the thread is still running */
}
