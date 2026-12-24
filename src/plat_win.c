#ifdef _WIN32
#include "cmem.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <fcntl.h>
#include <io.h>

static wchar_t *to_wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = xmalloc((size_t)(n ? n : 1) * sizeof *w);
    w[0] = 0;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static char *to_utf8(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = xmalloc((size_t)(n ? n : 1));
    s[0] = 0;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

int wmain(int argc, wchar_t **wargv) {
    SetConsoleOutputCP(CP_UTF8);
    char **argv = xmalloc((size_t)(argc + 1) * sizeof *argv);
    for (int i = 0; i < argc; i++) argv[i] = to_utf8(wargv[i]);
    argv[argc] = NULL;
    return cmem_main(argc, argv);
}

uint64_t now_ms(void) { return GetTickCount64(); }

char *env_get(const char *name) {
    wchar_t *n = to_wide(name);
    const wchar_t *v = _wgetenv(n);
    free(n);
    return v && *v ? to_utf8(v) : NULL;
}

char *current_dir(void) {
    DWORD n = GetCurrentDirectoryW(0, NULL);
    if (!n) return NULL;
    wchar_t *w = xmalloc((n + 1) * sizeof *w);
    DWORD m = GetCurrentDirectoryW(n + 1, w);
    char *r = m && m <= n ? to_utf8(w) : NULL;
    free(w);
    return r;
}

char *path_full(const char *p) {
    wchar_t *w = to_wide(p);
    DWORD n = GetFullPathNameW(w, 0, NULL, NULL);
    wchar_t *f = xmalloc((n + 1) * sizeof *f);
    f[0] = 0;
    GetFullPathNameW(w, n + 1, f, NULL);
    size_t len = wcslen(f);
    while (len > 3 && f[len - 1] == L'\\') f[--len] = 0;
    char *r = to_utf8(f);
    free(w);
    free(f);
    return r;
}

bool path_same(const char *a, const char *b) { return !sqlite3_stricmp(a, b); }

void make_parents(const char *path) {
    wchar_t *w = to_wide(path);
    if (wcslen(w) > 3)
        for (wchar_t *p = w + 3; *p; p++)
            if (*p == L'\\') { *p = 0; CreateDirectoryW(w, NULL); *p = L'\\'; }
    free(w);
}

void stdio_binary(void) {
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
}

int stdin_read(char *p, int n) { return _read(_fileno(stdin), p, (unsigned)n); }

void env_unset(const char *name) {
    wchar_t *n = to_wide(name);
    _wputenv_s(n, L"");
    free(n);
}

char *self_path(void) {
    wchar_t w[32768];
    DWORD n = GetModuleFileNameW(NULL, w, 32768);
    return n && n < 32768 ? to_utf8(w) : NULL;
}

unsigned long self_pid(void) { return GetCurrentProcessId(); }

/* ---- child processes ------------------------------------------------- */
struct Proc { HANDLE process, job; };

char *find_program(const char *name) {
    static const wchar_t *const ext[] = { L".exe", L".cmd", L".bat" };
    wchar_t *n = to_wide(name), found[32768];
    char *r = NULL;
    for (int i = 0; i < 3 && !r; i++) {
        DWORD k = SearchPathW(NULL, n, ext[i], 32768, found, NULL);
        if (k && k < 32768) r = to_utf8(found);
    }
    free(n);
    return r;
}

/* Quotes one argument the way the C runtime takes it apart. */
static void add_arg(Buf *b, const char *a) {
    size_t slashes = 0;
    if (b->n) buf_puts(b, " ");
    buf_puts(b, "\"");
    for (; *a; a++) {
        if (*a == '\\') slashes++;
        else {
            if (*a == '"') for (slashes++; slashes; slashes--) buf_puts(b, "\\");
            slashes = 0;
        }
        buf_add(b, a, 1);
    }
    for (; slashes; slashes--) buf_puts(b, "\\");
    buf_puts(b, "\"");
}

Proc *proc_start(const char *const *argv, const char *in, const char *out, const char *cwd) {
    Buf cmd = { 0 };
    size_t len = strlen(argv[0]);
    bool batch = len > 4 && (!sqlite3_stricmp(argv[0] + len - 4, ".cmd") || !sqlite3_stricmp(argv[0] + len - 4, ".bat"));
    for (int i = 0; argv[i]; i++) add_arg(&cmd, argv[i]);
    if (batch) { /* cmd.exe drops the outer pair of quotes and keeps the rest */
        Buf c = { 0 };
        buf_printf(&c, "cmd.exe /d /s /c \"%s\"", cmd.p);
        buf_free(&cmd);
        cmd = c;
    }
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    wchar_t *wc = to_wide(cmd.p), *wi = to_wide(in), *wo = to_wide(out), *wd = to_wide(cwd);
    STARTUPINFOW si = { .cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES };
    si.hStdInput = CreateFileW(wi, GENERIC_READ, FILE_SHARE_READ, &sa, OPEN_EXISTING, 0, NULL);
    si.hStdOutput = si.hStdError = CreateFileW(wo, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, NULL);
    PROCESS_INFORMATION pi = { 0 };
    Proc *p = NULL;
    if (si.hStdInput != INVALID_HANDLE_VALUE && si.hStdOutput != INVALID_HANDLE_VALUE &&
        CreateProcessW(NULL, wc, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, wd, &si, &pi)) {
        p = xmalloc(sizeof *p);
        p->process = pi.hProcess;
        p->job = CreateJobObjectW(NULL, NULL); /* also ends the children when cmem itself is stopped */
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim = { 0 };
        lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(p->job, JobObjectExtendedLimitInformation, &lim, sizeof lim);
        AssignProcessToJobObject(p->job, pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
    }
    if (si.hStdInput != INVALID_HANDLE_VALUE) CloseHandle(si.hStdInput);
    if (si.hStdOutput != INVALID_HANDLE_VALUE) CloseHandle(si.hStdOutput);
    free(wc); free(wi); free(wo); free(wd);
    buf_free(&cmd);
    return p;
}

static void proc_free(Proc *p) {
    CloseHandle(p->job);
    CloseHandle(p->process);
    free(p);
}

bool proc_wait(Proc *p, unsigned ms, int *code) {
    DWORD c = 1;
    if (WaitForSingleObject(p->process, ms) != WAIT_OBJECT_0) return false;
    GetExitCodeProcess(p->process, &c);
    *code = (int)c;
    proc_free(p);
    return true;
}

void proc_kill(Proc *p) {
    TerminateJobObject(p->job, 1);
    WaitForSingleObject(p->process, 5000);
    proc_free(p);
}

/* ---- files ----------------------------------------------------------- */
File *file_open(const char *path, bool *gone) {
    wchar_t *w = to_wide(path);
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    DWORD e = GetLastError();
    free(w);
    *gone = h == INVALID_HANDLE_VALUE && (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND);
    return h == INVALID_HANDLE_VALUE ? NULL : (File *)h;
}

int64_t file_size(File *f) {
    LARGE_INTEGER size;
    return GetFileSizeEx((HANDLE)f, &size) ? size.QuadPart : -1;
}

bool file_read_at(File *f, int64_t off, char *p, size_t n, size_t *got) {
    LARGE_INTEGER li;
    li.QuadPart = off;
    *got = 0;
    if (!SetFilePointerEx((HANDLE)f, li, NULL, FILE_BEGIN)) return false;
    while (*got < n) {
        DWORD r;
        if (!ReadFile((HANDLE)f, p + *got, (DWORD)(n - *got), &r, NULL)) return false;
        if (!r) break;
        *got += r;
    }
    return true;
}

void file_close(File *f) { CloseHandle((HANDLE)f); }

bool file_put(const char *path, const char *p, size_t n) {
    wchar_t *w = to_wide(path);
    HANDLE h = CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD done = 0;
    bool ok = n < MAXDWORD && WriteFile(h, p, (DWORD)n, &done, NULL) && done == n;
    CloseHandle(h);
    return ok;
}

static bool remove_file(void *ctx, const char *path, bool is_dir, int64_t size) {
    (void)ctx; (void)size;
    wchar_t *w = to_wide(path);
    if (!is_dir) DeleteFileW(w);
    free(w);
    return true;
}

void dir_remove(const char *dir) {
    dir_each(dir, remove_file, NULL);
    wchar_t *w = to_wide(dir);
    RemoveDirectoryW(w);
    free(w);
}

void dir_each(const char *dir, DirFn fn, void *ctx) {
    Buf b = { 0 };
    buf_printf(&b, "%s\\*", dir);
    wchar_t *pat = to_wide(b.p);
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    free(pat);
    if (f == INVALID_HANDLE_VALUE) { buf_free(&b); return; }
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    uint64_t t_now = (uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime;
    bool go = true;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        bool is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (is_dir && (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        /* The size in a directory entry is only trusted when the file has not been written for an hour. */
        uint64_t t = (uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime;
        bool old = t_now > t && t_now - t > 36000000000ull;
        char *name = to_utf8(fd.cFileName);
        b.n = 0;
        buf_printf(&b, "%s\\%s", dir, name);
        free(name);
        go = fn(ctx, b.p, is_dir, old ? ((int64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow) : -1);
    } while (go && FindNextFileW(f, &fd));
    FindClose(f);
    buf_free(&b);
}

/* ---- notifier -------------------------------------------------------- */
struct Notifier {
    HANDLE stop, thread, mutex, dir;
    OVERLAPPED ov;
    bool armed;
    volatile int stopping;
    char *root;
    void (*fn)(void *);
    void *arg;
    __declspec(align(8)) char buf[65536];
};

Notifier *notify_new(void) {
    Notifier *n = xmalloc(sizeof *n);
    memset(n, 0, sizeof *n);
    n->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    return n;
}

static DWORD WINAPI thread_main(void *p) {
    Notifier *n = p;
    n->fn(n->arg);
    return 0;
}

void notify_start(Notifier *n, void (*fn)(void *), void *arg) {
    n->fn = fn;
    n->arg = arg;
    n->thread = CreateThread(NULL, 0, thread_main, n, 0, NULL);
}

void notify_stop(Notifier *n, unsigned wait_ms) {
    n->stopping = 1;
    SetEvent(n->stop);
    if (n->thread) WaitForSingleObject(n->thread, wait_ms);
    /* n is left to process exit, in case the thread is still running */
}

const volatile int *notify_stopping(Notifier *n) { return &n->stopping; }

bool notify_sleep(Notifier *n, unsigned ms) { return WaitForSingleObject(n->stop, ms) == WAIT_OBJECT_0; }

bool notify_lock(Notifier *n, const char *db_path) {
    char *full = path_full(db_path), name[64];
    lower_ascii(full);
    snprintf(name, sizeof name, "Local\\cmem-watch-%016llx", (unsigned long long)fnv1a(full, strlen(full)));
    free(full);
    n->mutex = CreateMutexA(NULL, FALSE, name);
    HANDLE hs[2] = { n->stop, n->mutex };
    DWORD r = n->mutex ? WaitForMultipleObjects(2, hs, FALSE, INFINITE) : WAIT_FAILED;
    if (r == WAIT_OBJECT_0 + 1 || r == WAIT_ABANDONED_0 + 1) return true;
    if (n->mutex) CloseHandle(n->mutex);
    n->mutex = NULL;
    return false;
}

void notify_unlock(Notifier *n) {
    ReleaseMutex(n->mutex);
    CloseHandle(n->mutex);
    n->mutex = NULL;
}

static void arm(Notifier *n) {
    n->armed = ReadDirectoryChangesW(n->dir, n->buf, sizeof n->buf, TRUE,
                                     FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE |
                                         FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_DIR_NAME,
                                     NULL, &n->ov, NULL) != 0;
}

bool notify_open(Notifier *n, const char *root) {
    wchar_t *w = to_wide(root);
    n->dir = CreateFileW(w, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    free(w);
    if (n->dir == INVALID_HANDLE_VALUE) return false;
    n->root = xstrdup(root);
    memset(&n->ov, 0, sizeof n->ov);
    n->ov.hEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    arm(n);
    return true;
}

void notify_close(Notifier *n) {
    if (n->armed) {
        DWORD got;
        CancelIoEx(n->dir, &n->ov);
        GetOverlappedResult(n->dir, &n->ov, &got, TRUE);
        n->armed = false;
    }
    CloseHandle(n->ov.hEvent);
    CloseHandle(n->dir);
    free(n->root);
}

int notify_wait(Notifier *n, unsigned ms, NotifyFn fn, void *ctx) {
    if (!n->armed) return NOTIFY_LOST;
    HANDLE hs[2] = { n->stop, n->ov.hEvent };
    DWORD r = WaitForMultipleObjects(2, hs, FALSE, ms);
    if (r == WAIT_OBJECT_0) return NOTIFY_STOP;
    if (r != WAIT_OBJECT_0 + 1) return NOTIFY_TIMEOUT;
    DWORD got = 0;
    n->armed = false;
    if (!GetOverlappedResult(n->dir, &n->ov, &got, FALSE) && GetLastError() != ERROR_NOTIFY_ENUM_DIR) return NOTIFY_LOST;
    bool rescan = !got; /* nothing returned: the buffer overflowed */
    for (char *p = n->buf; got;) {
        FILE_NOTIFY_INFORMATION *fi = (FILE_NOTIFY_INFORMATION *)p;
        if (fi->Action != FILE_ACTION_REMOVED && fi->Action != FILE_ACTION_RENAMED_OLD_NAME) {
            size_t len = fi->FileNameLength / sizeof(wchar_t);
            wchar_t *w = xmalloc((len + 1) * sizeof *w);
            memcpy(w, fi->FileName, len * sizeof *w);
            w[len] = 0;
            char *rel = to_utf8(w);
            Buf b = { 0 };
            buf_printf(&b, "%s\\%s", n->root, rel);
            fn(ctx, b.p);
            if (fi->Action != FILE_ACTION_MODIFIED && !is_transcript(b.p)) {
                wchar_t *full = to_wide(b.p); /* a folder moved in: nothing is reported for the files in it */
                DWORD at = GetFileAttributesW(full);
                rescan |= at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY);
                free(full);
            }
            buf_free(&b);
            free(rel);
            free(w);
        }
        if (!fi->NextEntryOffset) break;
        p += fi->NextEntryOffset;
    }
    arm(n); /* changes meanwhile were queued by the system */
    return rescan ? NOTIFY_RESCAN : NOTIFY_CHANGED;
}
#else
typedef int cmem_not_windows; /* an empty file is not valid C */
#endif
