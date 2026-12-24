/* Linux (inotify), macOS (FSEvents), and other Unix systems (a rescan every poll). */
#ifndef _WIN32
#include "cmem.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sys/file.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/inotify.h>
#elif defined(__APPLE__)
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#endif

#define LOCK_POLL_MS 500

static const char *arg0; /* only some systems need it */

int main(int argc, char **argv) {
    arg0 = argv[0];
    (void)arg0;
    umask(077); /* the database holds everything ever said, keys included */
    return cmem_main(argc, argv);
}

uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

char *env_get(const char *name) {
    const char *v = getenv(name);
    return v && *v ? xstrdup(v) : NULL;
}

char *current_dir(void) {
    char *d = getcwd(NULL, 0), *r = d ? xstrdup(d) : NULL;
    free(d);
    return r;
}

/* realpath(), but the last components may not exist yet. */
char *path_full(const char *p) {
    char *real = realpath(p, NULL);
    if (real) {
        char *copy = xstrdup(real); /* so that leak reports show who asked for it */
        free(real);
        return copy;
    }
    char *dir = xstrdup(*p ? p : ".");
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/') dir[--n] = 0;
    if (!strcmp(dir, "/") || !strcmp(dir, ".")) return dir;
    char *slash = strrchr(dir, '/');
    const char *base = slash ? slash + 1 : dir;
    char *parent = !slash ? path_full(".") : NULL;
    if (slash) {
        char *up = xstrdup(dir);
        up[slash == dir ? 1 : slash - dir] = 0;
        parent = path_full(up);
        free(up);
    }
    Buf r = { 0 };
    buf_puts(&r, parent);
    if (strcmp(base, ".")) {
        if (strcmp(parent, "/")) buf_puts(&r, "/");
        buf_puts(&r, base);
    }
    free(parent);
    free(dir);
    return r.p;
}

bool path_same(const char *a, const char *b) { return !strcmp(a, b); }

void make_parents(const char *path) {
    char *w = xstrdup(path);
    for (char *p = w + (*w == '/'); *p; p++)
        if (*p == '/') { *p = 0; mkdir(w, 0700); *p = '/'; }
    free(w);
}

void stdio_binary(void) {}

int stdin_read(char *p, int n) {
    ssize_t r;
    do r = read(STDIN_FILENO, p, (size_t)n); while (r < 0 && errno == EINTR);
    return (int)r;
}

void env_unset(const char *name) { unsetenv(name); }

char *self_path(void) {
#if defined(__linux__)
    return path_full("/proc/self/exe");
#elif defined(__APPLE__)
    char buf[PATH_MAX];
    uint32_t n = sizeof buf;
    return _NSGetExecutablePath(buf, &n) ? NULL : path_full(buf);
#else
    return strchr(arg0, '/') ? path_full(arg0) : find_program(arg0);
#endif
}

unsigned long self_pid(void) { return (unsigned long)getpid(); }

/* ---- child processes ------------------------------------------------- */
struct Proc { pid_t pid; };

char *find_program(const char *name) {
    if (strchr(name, '/')) return access(name, X_OK) ? NULL : path_full(name);
    const char *path = getenv("PATH");
    char *r = NULL;
    while (path && *path && !r) {
        size_t n = strcspn(path, ":");
        Buf b = { 0 };
        buf_add(&b, path, n);
        buf_printf(&b, "%s%s", n ? "/" : "./", name);
        if (!access(b.p, X_OK)) r = path_full(b.p);
        buf_free(&b);
        path += n + (path[n] == ':');
    }
    return r;
}

Proc *proc_start(const char *const *argv, const char *in, const char *out, const char *cwd) {
    int i = open(in, O_RDONLY | O_CLOEXEC), o = open(out, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    pid_t pid = i < 0 || o < 0 ? -1 : fork();
    if (pid == 0) {
        if (dup2(i, 0) < 0 || dup2(o, 1) < 0 || dup2(o, 2) < 0 || chdir(cwd)) _exit(126);
        execv(argv[0], (char *const *)(uintptr_t)argv);
        _exit(127);
    }
    if (i >= 0) close(i);
    if (o >= 0) close(o);
    if (pid < 0) return NULL;
    Proc *p = xmalloc(sizeof *p);
    p->pid = pid;
    return p;
}

bool proc_wait(Proc *p, unsigned ms, int *code) {
    uint64_t end = now_ms() + ms;
    for (;;) {
        int st = 0;
        pid_t r = waitpid(p->pid, &st, WNOHANG);
        if (r == p->pid || (r < 0 && errno != EINTR)) {
            *code = r > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : 1;
            free(p);
            return true;
        }
        if (now_ms() >= end) return false;
        usleep(20000);
    }
}

void proc_kill(Proc *p) {
    int code;
    kill(p->pid, SIGTERM); /* claude ends its MCP servers; they also stop when their stdin closes */
    if (proc_wait(p, 5000, &code)) return;
    kill(p->pid, SIGKILL);
    waitpid(p->pid, NULL, 0);
    free(p);
}

/* ---- files ----------------------------------------------------------- */
struct File { int fd; };

File *file_open(const char *path, bool *gone) {
    /* O_NONBLOCK: a FIFO named *.jsonl must not hang the import. */
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    *gone = fd < 0 && (errno == ENOENT || errno == ENOTDIR);
    if (fd < 0) return NULL;
    File *f = xmalloc(sizeof *f);
    f->fd = fd;
    return f;
}

int64_t file_size(File *f) {
    struct stat s;
    return !fstat(f->fd, &s) && S_ISREG(s.st_mode) ? (int64_t)s.st_size : -1;
}

bool file_read_at(File *f, int64_t off, char *p, size_t n, size_t *got) {
    *got = 0;
    while (*got < n) {
        size_t want = n - *got;
        if (want > 1u << 30) want = 1u << 30; /* macOS refuses reads of 2 GB and more */
        ssize_t r = pread(f->fd, p + *got, want, (off_t)(off + (int64_t)*got));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return false;
        if (!r) break;
        *got += (size_t)r;
    }
    return true;
}

void file_close(File *f) {
    close(f->fd);
    free(f);
}

bool file_put(const char *path, const char *p, size_t n) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    while (n) {
        ssize_t k = write(fd, p, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        p += k;
        n -= (size_t)k;
    }
    return close(fd) == 0 && !n;
}

static bool remove_file(void *ctx, const char *path, bool is_dir, int64_t size) {
    (void)ctx; (void)size;
    if (!is_dir) unlink(path);
    return true;
}

void dir_remove(const char *dir) {
    dir_each(dir, remove_file, NULL);
    rmdir(dir);
}

void dir_each(const char *dir, DirFn fn, void *ctx) {
    DIR *d = opendir(dir);
    if (!d) return;
    Buf b = { 0 };
    bool go = true;
    for (struct dirent *e; go && (e = readdir(d)) != NULL;) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        struct stat s;
        b.n = 0;
        buf_printf(&b, "%s/%s", dir, e->d_name);
        if (lstat(b.p, &s)) continue;
        if (S_ISLNK(s.st_mode) && (stat(b.p, &s) || S_ISDIR(s.st_mode))) continue;
        if (S_ISDIR(s.st_mode)) go = fn(ctx, b.p, true, -1);
        else if (S_ISREG(s.st_mode)) go = fn(ctx, b.p, false, (int64_t)s.st_size);
    }
    closedir(d);
    buf_free(&b);
}

/* ---- notifier -------------------------------------------------------- */
#if defined(__linux__)
typedef struct { int wd; char *path; } WatchedDir;
#endif

struct Notifier {
    int stop[2], done[2]; /* pipes: closing the write end wakes every poll() on the other */
    int lock_fd;
    volatile int stopping;
    char *root;
    void (*fn)(void *);
    void *arg;
#if defined(__linux__)
    int fd;
    WatchedDir *dirs;
    size_t n_dirs, cap_dirs;
    bool partial; /* some directories could not be watched */
#elif defined(__APPLE__)
    FSEventStreamRef stream;
    dispatch_queue_t queue;
    int wake[2];
    pthread_mutex_t mu; /* guards the rest, which the queue fills */
    char **paths;
    size_t n_paths, cap_paths;
    bool rescan, lost;
#endif
};

static void make_pipe(int p[2]) {
    if (pipe(p)) { logmsg("pipe: %s", strerror(errno)); exit(3); }
    for (int i = 0; i < 2; i++) fcntl(p[i], F_SETFD, FD_CLOEXEC);
}

/* Bit 0: a is readable or closed, bit 1: b (-1 = none). Zero after ms. */
static int wait_fds(int a, int b, unsigned ms) {
    struct pollfd f[2] = { { a, POLLIN, 0 }, { b, POLLIN, 0 } };
    uint64_t end = now_ms() + ms;
    for (;;) {
        uint64_t now = now_ms();
        int r = poll(f, b < 0 ? 1 : 2, now < end ? (int)(end - now) : 0);
        if (r < 0 && errno == EINTR) continue;
        return r <= 0 ? 0 : (f[0].revents ? 1 : 0) | (b >= 0 && f[1].revents ? 2 : 0);
    }
}

Notifier *notify_new(void) {
    Notifier *n = xmalloc(sizeof *n);
    memset(n, 0, sizeof *n);
    make_pipe(n->stop);
    make_pipe(n->done);
    n->lock_fd = -1;
    return n;
}

static void *thread_main(void *p) {
    Notifier *n = p;
    n->fn(n->arg);
    close(n->done[1]);
    return NULL;
}

void notify_start(Notifier *n, void (*fn)(void *), void *arg) {
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 4 << 20); /* the default is only 512 KB on macOS */
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    n->fn = fn;
    n->arg = arg;
    if (pthread_create(&t, &a, thread_main, n)) {
        logmsg("cannot start the watcher thread");
        close(n->done[1]);
    }
    pthread_attr_destroy(&a);
}

void notify_stop(Notifier *n, unsigned wait_ms) {
    n->stopping = 1;
    close(n->stop[1]);
    wait_fds(n->done[0], -1, wait_ms);
    /* n is left to process exit, in case the thread is still running */
}

const volatile int *notify_stopping(Notifier *n) { return &n->stopping; }

bool notify_sleep(Notifier *n, unsigned ms) { return wait_fds(n->stop[0], -1, ms) != 0; }

/* A separate file: closing any descriptor of the database itself would drop SQLite's own locks. */
bool notify_lock(Notifier *n, const char *db_path) {
    char *full = path_full(db_path);
    Buf b = { 0 };
    buf_printf(&b, "%s.watch", full);
    free(full);
    n->lock_fd = open(b.p, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (n->lock_fd < 0) logmsg("cannot open %s: %s", b.p, strerror(errno));
    buf_free(&b);
    if (n->lock_fd < 0) return false;
    while (flock(n->lock_fd, LOCK_EX | LOCK_NB)) {
        if ((errno != EWOULDBLOCK && errno != EINTR) || notify_sleep(n, LOCK_POLL_MS)) {
            close(n->lock_fd);
            n->lock_fd = -1;
            return false;
        }
    }
    return true;
}

void notify_unlock(Notifier *n) {
    close(n->lock_fd);
    n->lock_fd = -1;
}

#if defined(__linux__)

static bool add_tree(void *ctx, const char *path, bool is_dir, int64_t size) {
    Notifier *n = ctx;
    (void)size;
    if (!is_dir) return true;
    int wd = inotify_add_watch(n->fd, path, IN_MODIFY | IN_CREATE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE_SELF |
                                                IN_MOVE_SELF | IN_ONLYDIR);
    if (wd < 0) {
        if (errno == ENOENT || errno == ENOTDIR) return true; /* gone again */
        if (!n->partial) logmsg("cannot watch %s: %s; polling instead", path, strerror(errno));
        n->partial = true;
        return true;
    }
    size_t i = 0;
    while (i < n->n_dirs && n->dirs[i].wd != wd) i++;
    if (i == n->n_dirs) {
        if (i == n->cap_dirs) n->dirs = xrealloc(n->dirs, (n->cap_dirs = i ? i * 2 : 64) * sizeof *n->dirs);
        n->dirs[n->n_dirs++] = (WatchedDir){ wd, NULL };
    }
    char *copy = xstrdup(path);
    free(n->dirs[i].path);
    n->dirs[i].path = copy;
    dir_each(path, add_tree, n); /* after the watch, so nothing created in between is missed */
    return true;
}

bool notify_open(Notifier *n, const char *root) {
    n->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    n->partial = n->fd < 0; /* no inotify instances left: rescan on every poll */
    n->root = xstrdup(root);
    if (n->fd < 0) {
        logmsg("inotify: %s; polling instead", strerror(errno));
        return true;
    }
    add_tree(n, root, true, -1);
    if (n->n_dirs || n->partial) return true;
    notify_close(n);
    return false;
}

void notify_close(Notifier *n) {
    if (n->fd >= 0) close(n->fd);
    for (size_t i = 0; i < n->n_dirs; i++) free(n->dirs[i].path);
    free(n->dirs);
    free(n->root);
    n->dirs = NULL;
    n->root = NULL;
    n->n_dirs = n->cap_dirs = 0;
}

int notify_wait(Notifier *n, unsigned ms, NotifyFn fn, void *ctx) {
    int r = wait_fds(n->stop[0], n->fd, ms);
    if (r & 1) return NOTIFY_STOP;
    if (!r) return n->partial ? NOTIFY_RESCAN : NOTIFY_TIMEOUT;
    bool rescan = false, lost = false;
    _Alignas(struct inotify_event) char buf[16384];
    ssize_t got;
    while ((got = read(n->fd, buf, sizeof buf)) > 0) {
        for (char *p = buf; p < buf + got;) {
            const struct inotify_event *e = (const struct inotify_event *)p;
            p += sizeof *e + e->len;
            if (e->mask & IN_Q_OVERFLOW) { rescan = true; continue; }
            size_t i = 0;
            while (i < n->n_dirs && n->dirs[i].wd != e->wd) i++;
            if (i == n->n_dirs) continue;
            const char *dir = n->dirs[i].path;
            if (e->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) lost |= !strcmp(dir, n->root);
            if (e->mask & IN_IGNORED) {
                free(n->dirs[i].path);
                n->dirs[i] = n->dirs[--n->n_dirs];
                continue;
            }
            if (!e->len) continue;
            Buf b = { 0 };
            buf_printf(&b, "%s/%s", dir, e->name);
            if (!(e->mask & IN_ISDIR)) {
                if (!(e->mask & IN_MOVED_FROM)) fn(ctx, b.p);
            } else if (e->mask & IN_MOVED_FROM) {
                lost = true; /* the paths recorded below it are wrong now */
            } else {
                add_tree(n, b.p, true, -1);
                rescan = true; /* it may already hold files */
            }
            buf_free(&b);
        }
    }
    return lost ? NOTIFY_LOST : rescan ? NOTIFY_RESCAN : NOTIFY_CHANGED;
}

#elif defined(__APPLE__)

static void on_events(ConstFSEventStreamRef stream, void *info, size_t count, void *paths,
                      const FSEventStreamEventFlags *flags, const FSEventStreamEventId *ids) {
    (void)stream;
    (void)ids;
    Notifier *n = info;
    char **v = paths;
    size_t root = strlen(n->root);
    pthread_mutex_lock(&n->mu);
    for (size_t i = 0; i < count; i++) {
        FSEventStreamEventFlags f = flags[i];
        if (f & kFSEventStreamEventFlagRootChanged) n->lost = true;
        else if ((f & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
                       kFSEventStreamEventFlagKernelDropped)) || strncmp(v[i], n->root, root) ||
                 ((f & kFSEventStreamEventFlagItemIsDir) && (f & kFSEventStreamEventFlagItemRenamed)))
            n->rescan = true;
        else if (f & kFSEventStreamEventFlagItemIsFile) {
            if (n->n_paths == n->cap_paths)
                n->paths = xrealloc(n->paths, (n->cap_paths = n->cap_paths ? n->cap_paths * 2 : 64) * sizeof *n->paths);
            n->paths[n->n_paths++] = xstrdup(v[i]);
        }
    }
    pthread_mutex_unlock(&n->mu);
    ssize_t w = write(n->wake[1], "", 1); /* a full pipe already wakes the reader */
    (void)w;
}

bool notify_open(Notifier *n, const char *root) {
    struct stat s;
    if (stat(root, &s) || !S_ISDIR(s.st_mode)) return false;
    n->root = path_full(root); /* events carry real paths */
    n->rescan = n->lost = false;
    pthread_mutex_init(&n->mu, NULL);
    make_pipe(n->wake);
    for (int i = 0; i < 2; i++) fcntl(n->wake[i], F_SETFL, O_NONBLOCK);
    n->queue = dispatch_queue_create("cmem.watch", DISPATCH_QUEUE_SERIAL);
    CFStringRef path = CFStringCreateWithFileSystemRepresentation(NULL, n->root);
    CFArrayRef list = CFArrayCreate(NULL, (const void **)&path, 1, &kCFTypeArrayCallBacks);
    FSEventStreamContext c = { 0, n, NULL, NULL, NULL };
    n->stream = FSEventStreamCreate(NULL, on_events, &c, list, kFSEventStreamEventIdSinceNow, 0.05,
                                    kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
                                        kFSEventStreamCreateFlagWatchRoot);
    CFRelease(list);
    CFRelease(path);
    if (n->stream) {
        FSEventStreamSetDispatchQueue(n->stream, n->queue);
        if (FSEventStreamStart(n->stream)) return true;
    }
    logmsg("cannot watch %s", root);
    notify_close(n);
    return false;
}

static void nothing(void *p) { (void)p; }

void notify_close(Notifier *n) {
    if (n->stream) {
        FSEventStreamStop(n->stream);
        FSEventStreamInvalidate(n->stream);
        FSEventStreamRelease(n->stream);
        n->stream = NULL;
    }
    dispatch_sync_f(n->queue, NULL, nothing); /* let a running callback finish */
    dispatch_release(n->queue);
    for (size_t i = 0; i < n->n_paths; i++) free(n->paths[i]);
    free(n->paths);
    free(n->root);
    n->paths = NULL;
    n->root = NULL;
    n->n_paths = n->cap_paths = 0;
    close(n->wake[0]);
    close(n->wake[1]);
    pthread_mutex_destroy(&n->mu);
}

int notify_wait(Notifier *n, unsigned ms, NotifyFn fn, void *ctx) {
    int r = wait_fds(n->stop[0], n->wake[0], ms);
    if (r & 1) return NOTIFY_STOP;
    if (!r) return NOTIFY_TIMEOUT;
    char drain[256];
    while (read(n->wake[0], drain, sizeof drain) > 0) {}
    pthread_mutex_lock(&n->mu);
    char **v = n->paths;
    size_t count = n->n_paths;
    bool rescan = n->rescan, lost = n->lost;
    n->paths = NULL;
    n->n_paths = n->cap_paths = 0;
    n->rescan = n->lost = false;
    pthread_mutex_unlock(&n->mu);
    for (size_t i = 0; i < count; i++) { fn(ctx, v[i]); free(v[i]); }
    free(v);
    return lost ? NOTIFY_LOST : rescan ? NOTIFY_RESCAN : NOTIFY_CHANGED;
}

#else

bool notify_open(Notifier *n, const char *root) {
    struct stat s;
    (void)n;
    return !stat(root, &s) && S_ISDIR(s.st_mode);
}

void notify_close(Notifier *n) { (void)n; }

int notify_wait(Notifier *n, unsigned ms, NotifyFn fn, void *ctx) {
    (void)fn;
    (void)ctx;
    return notify_sleep(n, ms) ? NOTIFY_STOP : NOTIFY_RESCAN;
}

#endif
#else
typedef int cmem_not_posix; /* an empty file is not valid C */
#endif
