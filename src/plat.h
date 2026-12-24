/* Everything that differs between operating systems. Paths are UTF-8 throughout.
 * Implemented by plat_win.c and plat_posix.c. */
#ifndef CMEM_PLAT_H
#define CMEM_PLAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#define SEP   '\\'
#define SEP_S "\\"
#define HOME_VAR "USERPROFILE"
#else
#define SEP   '/'
#define SEP_S "/"
#define HOME_VAR "HOME"
#endif

int cmem_main(int argc, char **argv); /* main.c; the platform's entry point calls it with UTF-8 arguments */

uint64_t now_ms(void);               /* monotonic */
char *env_get(const char *name);     /* NULL when unset or empty */
char *current_dir(void);             /* NULL on failure */
char *path_full(const char *p);      /* absolute, native separators, no trailing one: paths are keys in the sources table */
bool  path_same(const char *a, const char *b);
void  make_parents(const char *path);
void  stdio_binary(void);
int   stdin_read(char *p, int n);    /* <= 0 at the end */
void  env_unset(const char *name);
char *self_path(void);               /* this executable; NULL if unknown */
unsigned long self_pid(void);

/* ---- child processes ------------------------------------------------- */
typedef struct Proc Proc;
char *find_program(const char *name); /* full path from PATH, or NULL */
/* Runs argv[0] (a full path) with stdin from one file and stdout and stderr to another. NULL on failure. */
Proc *proc_start(const char *const *argv, const char *in, const char *out, const char *cwd);
bool  proc_wait(Proc *p, unsigned ms, int *code); /* false = still running; true frees p */
void  proc_kill(Proc *p);                         /* frees p */

/* ---- files ----------------------------------------------------------- */
typedef struct File File;
File   *file_open(const char *path, bool *gone); /* gone: it does not exist (any more) */
int64_t file_size(File *f);                      /* -1 on failure */
bool    file_read_at(File *f, int64_t off, char *p, size_t n, size_t *got); /* short only at the end of the file */
void    file_close(File *f);
bool    file_put(const char *path, const char *p, size_t n); /* creates or replaces */
void    dir_remove(const char *dir);                         /* a flat directory and the files in it */

/* size is -1 when the directory entry can lag behind a file being written. Links to directories are
 * not reported. Return false to stop. */
typedef bool (*DirFn)(void *ctx, const char *path, bool is_dir, int64_t size);
void dir_each(const char *dir, DirFn fn, void *ctx);

/* ---- change notification for one directory tree, and the thread that waits for it ---- */
typedef struct Notifier Notifier;
typedef void (*NotifyFn)(void *ctx, const char *path); /* a file that may have changed */
enum { NOTIFY_TIMEOUT, NOTIFY_CHANGED, NOTIFY_RESCAN /* look at everything */, NOTIFY_LOST /* reopen */, NOTIFY_STOP };

Notifier *notify_new(void);
void notify_start(Notifier *n, void (*fn)(void *), void *arg); /* runs fn on a new thread */
void notify_stop(Notifier *n, unsigned wait_ms);               /* wakes that thread and waits for it to end */
const volatile int *notify_stopping(Notifier *n);
bool notify_sleep(Notifier *n, unsigned ms);                   /* true = stopping */
bool notify_lock(Notifier *n, const char *db_path);            /* waits to be the only watcher; false = stopping */
void notify_unlock(Notifier *n);                               /* also happens when the process dies */
bool notify_open(Notifier *n, const char *root);               /* changes after it returns are reported */
void notify_close(Notifier *n);
int  notify_wait(Notifier *n, unsigned ms, NotifyFn fn, void *ctx);

#endif
