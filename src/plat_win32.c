// Windows implementation of plat.h. Windows 10 or newer.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <psapi.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "plat.h"

// ---- UTF-8 <-> UTF-16 -----------------------------------------------------

static wchar_t *wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = hp_alloc(((size_t)n + 1) * sizeof *w);
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static char *narrow(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = hp_alloc((size_t)n + 1);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

// A path for the file API. Long paths need the \\?\ prefix, which only works with a full path and backslashes.
static wchar_t *wpath(const char *path) {
    wchar_t *w = wide(path);
    for (wchar_t *p = w; *p; p++) if (*p == L'/') *p = L'\\';
    if (wcslen(w) < 240 || wcsncmp(w, L"\\\\?\\", 4) == 0) return w;
    DWORD n = GetFullPathNameW(w, 0, NULL, NULL);
    wchar_t *full = hp_alloc((size_t)n * sizeof *full);
    GetFullPathNameW(w, n, full, NULL);
    free(w);
    bool unc = wcsncmp(full, L"\\\\", 2) == 0;
    wchar_t *res = hp_alloc(((size_t)n + 8) * sizeof *res);
    wcscpy(res, unc ? L"\\\\?\\UNC\\" : L"\\\\?\\");
    wcscat(res, unc ? full + 2 : full);
    free(full);
    return res;
}

static const char *win_error(DWORD code, char *buf, size_t cap) {
    wchar_t *w = NULL;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             NULL, code, 0, (LPWSTR)&w, 0, NULL);
    while (n && (w[n - 1] == L'\n' || w[n - 1] == L'\r' || w[n - 1] == L'.' || w[n - 1] == L' ')) w[--n] = 0;
    char *s = n ? narrow(w) : hp_strdup("unknown error");
    hp_snprintf(buf, cap, "%s (%lu)", s, code);
    free(s);
    LocalFree(w);
    return buf;
}

static int64_t filetime_ms(FILETIME ft) {
    ULARGE_INTEGER u = {.LowPart = ft.dwLowDateTime, .HighPart = ft.dwHighDateTime};
    return (int64_t)(u.QuadPart / 10000) - INT64_C(11644473600000);
}

static uint64_t filetime_100ns(FILETIME ft) {
    ULARGE_INTEGER u = {.LowPart = ft.dwLowDateTime, .HighPart = ft.dwHighDateTime};
    return u.QuadPart;
}

// ---- time -----------------------------------------------------------------

uint64_t hp_now_us(void) {
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    uint64_t f = (uint64_t)freq.QuadPart, v = (uint64_t)t.QuadPart;
    return v / f * 1000000 + v % f * 1000000 / f;
}

uint64_t hp_now_ms(void) { return hp_now_us() / 1000; }

int64_t hp_unix_ms(void) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return filetime_ms(ft);
}

void hp_sleep_ms(uint32_t ms) { Sleep(ms); }

// ---- threads --------------------------------------------------------------

struct hp_thread {
    HANDLE h;
};

typedef struct {
    hp_thread_fn fn;
    void *arg;
} thread_start;

static DWORD WINAPI thread_main(LPVOID p) {
    thread_start s = *(thread_start *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}

hp_thread *hp_thread_start(hp_thread_fn fn, void *arg) {
    thread_start *s = hp_alloc(sizeof *s);
    s->fn = fn;
    s->arg = arg;
    HANDLE h = CreateThread(NULL, 0, thread_main, s, 0, NULL);
    if (!h) {
        free(s);
        return NULL;
    }
    hp_thread *t = hp_alloc(sizeof *t);
    t->h = h;
    return t;
}

void hp_thread_join(hp_thread *t) {
    if (!t) return;
    WaitForSingleObject(t->h, INFINITE);
    CloseHandle(t->h);
    free(t);
}

void hp_thread_detach(hp_thread *t) {
    if (!t) return;
    CloseHandle(t->h);
    free(t);
}

void hp_mutex_init(hp_mutex *m) { InitializeSRWLock((PSRWLOCK)&m->opaque); }
void hp_mutex_free(hp_mutex *m) { (void)m; }
void hp_lock(hp_mutex *m) { AcquireSRWLockExclusive((PSRWLOCK)&m->opaque); }
void hp_unlock(hp_mutex *m) { ReleaseSRWLockExclusive((PSRWLOCK)&m->opaque); }
void hp_cond_init(hp_cond *c) { InitializeConditionVariable((PCONDITION_VARIABLE)&c->opaque); }
void hp_cond_free(hp_cond *c) { (void)c; }
void hp_cond_wait(hp_cond *c, hp_mutex *m) {
    SleepConditionVariableSRW((PCONDITION_VARIABLE)&c->opaque, (PSRWLOCK)&m->opaque, INFINITE, 0);
}
bool hp_cond_wait_ms(hp_cond *c, hp_mutex *m, uint32_t ms) {
    return SleepConditionVariableSRW((PCONDITION_VARIABLE)&c->opaque, (PSRWLOCK)&m->opaque, ms, 0) != 0;
}
void hp_cond_signal(hp_cond *c) { WakeConditionVariable((PCONDITION_VARIABLE)&c->opaque); }
void hp_cond_broadcast(hp_cond *c) { WakeAllConditionVariable((PCONDITION_VARIABLE)&c->opaque); }

long hp_atomic_get(hp_atomic *a) { return InterlockedCompareExchange(&a->v, 0, 0); }
void hp_atomic_set(hp_atomic *a, long v) { InterlockedExchange(&a->v, v); }
long hp_atomic_add(hp_atomic *a, long d) { return InterlockedExchangeAdd(&a->v, d) + d; }

// ---- files ----------------------------------------------------------------

static bool file_attr(const char *path, WIN32_FILE_ATTRIBUTE_DATA *d) {
    wchar_t *w = wpath(path);
    BOOL ok = GetFileAttributesExW(w, GetFileExInfoStandard, d);
    free(w);
    return ok != 0;
}

bool hp_exists(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    return file_attr(path, &d);
}

bool hp_is_dir(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    return file_attr(path, &d) && (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
}

int64_t hp_file_size(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!file_attr(path, &d) || (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return -1;
    return (int64_t)((uint64_t)d.nFileSizeHigh << 32 | d.nFileSizeLow);
}

int64_t hp_file_allocated(const char *path) {
    wchar_t *w = wpath(path);
    DWORD high = 0;
    SetLastError(NO_ERROR);
    DWORD low = GetCompressedFileSizeW(w, &high);
    bool ok = low != INVALID_FILE_SIZE || GetLastError() == NO_ERROR;
    free(w);
    return ok ? (int64_t)((uint64_t)high << 32 | low) : -1;
}

int64_t hp_file_mtime_ms(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    return file_attr(path, &d) ? filetime_ms(d.ftLastWriteTime) : -1;
}

bool hp_mkdirs(const char *path) {
    if (!path[0]) return false;
    if (hp_is_dir(path)) return true;
    char *p = hp_strdup(path);
    for (char *s = p; *s; s++) if (*s == '\\') *s = '/';
    for (char *s = p + 1; *s; s++) {
        if (*s != '/' || s[-1] == ':' || s[-1] == '/') continue;
        *s = 0;
        if (!hp_is_dir(p)) {
            wchar_t *w = wpath(p);
            CreateDirectoryW(w, NULL);
            free(w);
        }
        *s = '/';
    }
    wchar_t *w = wpath(p);
    CreateDirectoryW(w, NULL);
    free(w);
    free(p);
    return hp_is_dir(path);
}

// Call with the result of the last operation. A virus scanner or the indexer can hold a file for a moment.
static bool held(int attempt) {
    DWORD err = GetLastError();
    if (attempt == 20 || (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED)) return false;
    Sleep(50);
    return true;
}

bool hp_remove(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    bool dir = file_attr(path, &d) && (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    // RemoveDirectory would delete a junction to a full folder, or to a drive that is not there at the moment
    if (dir && (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    wchar_t *w = wpath(path);
    BOOL ok;
    for (int i = 1; !(ok = dir ? RemoveDirectoryW(w) : DeleteFileW(w)) && held(i); i++) {}
    free(w);
    return ok != 0;
}

bool hp_rename(const char *from, const char *to) {
    wchar_t *a = wpath(from), *b = wpath(to);
    BOOL ok;
    for (int i = 1; !(ok = MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) && held(i); i++) {}
    free(a);
    free(b);
    return ok != 0;
}

bool hp_hardlink(const char *existing, const char *link_path) {
    wchar_t *a = wpath(existing), *b = wpath(link_path);
    BOOL ok = CreateHardLinkW(b, a, NULL);
    free(a);
    free(b);
    return ok != 0;
}

bool hp_read_file(const char *path, hp_buf *out, size_t max_bytes, hp_err *e) {
    hp_file *f = hp_file_open(path, false, e);
    if (!f) return false;
    bool ok = true;
    int64_t off = 0;
    for (;;) {
        hp_buf_reserve(out, 65536);
        int64_t n = hp_file_pread(f, off, out->p + out->n, 65536);
        if (n < 0) {
            ok = hp_fail(e, "read_failed", "Could not read %s", path);
            break;
        }
        if (n == 0) break;
        off += n;
        out->n += (size_t)n;
        out->p[out->n] = 0;
        if ((size_t)off > max_bytes) {
            ok = hp_fail(e, "file_too_large", "%s is larger than %zu bytes", path, max_bytes);
            break;
        }
    }
    hp_file_close(f);
    return ok;
}

bool hp_write_file(const char *path, const void *data, size_t n, hp_err *e) {
    static volatile LONG serial;
    char tmp[1200], msg[256];
    if (!hp_snprintf(tmp, sizeof tmp, "%s.%lu-%ld.tmp", path, GetCurrentProcessId(), InterlockedIncrement(&serial))) {
        return hp_fail(e, "path_too_long", "The path is too long: %s", path);
    }
    wchar_t *w = wpath(tmp);
    HANDLE h = CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        return hp_fail(e, "write_failed", "Could not write %s: %s", path, win_error(GetLastError(), msg, sizeof msg));
    }
    bool ok = true;
    const char *p = data;
    for (size_t left = n; left && ok;) {
        DWORD put = 0, want = left > 1u << 30 ? 1u << 30 : (DWORD)left;
        ok = WriteFile(h, p, want, &put, NULL) && put > 0;
        p += put;
        left -= put;
    }
    ok = ok && FlushFileBuffers(h);
    DWORD err = GetLastError();
    CloseHandle(h);
    if (ok && hp_rename(tmp, path)) return true;
    if (ok) err = GetLastError();
    hp_remove(tmp);
    return hp_fail(e, "write_failed", "Could not write %s: %s", path, win_error(err, msg, sizeof msg));
}

int64_t hp_disk_free(const char *path) {
    // the path may not exist yet: ask for the nearest parent that does
    char *p = hp_strdup(*path ? path : ".");
    int64_t res = -1;
    for (;;) {
        ULARGE_INTEGER avail;
        wchar_t *w = wpath(p);
        BOOL ok = GetDiskFreeSpaceExW(w, &avail, NULL, NULL);
        free(w);
        if (ok) {
            res = (int64_t)avail.QuadPart;
            break;
        }
        char *a = strrchr(p, '/'), *b = strrchr(p, '\\');
        char *cut = a > b ? a : b;
        if (!cut && strcmp(p, ".") != 0) {   // a relative path with no existing part
            hp_strcpy(p, 2, ".");
            continue;
        }
        if (!cut || cut == p) break;
        *cut = 0;
        if (cut[-1] == ':') {
            cut[0] = '/';
            cut[1] = 0;
            w = wpath(p);
            if (GetDiskFreeSpaceExW(w, &avail, NULL, NULL)) res = (int64_t)avail.QuadPart;
            free(w);
            break;
        }
    }
    free(p);
    return res;
}

void hp_exe_path(char *out, size_t cap) {
    wchar_t w[32768];
    DWORD n = GetModuleFileNameW(NULL, w, HP_COUNT(w));
    w[n < HP_COUNT(w) ? n : HP_COUNT(w) - 1] = 0;
    char *s = narrow(w);
    for (char *p = s; *p; p++) if (*p == '\\') *p = '/';
    hp_strcpy(out, cap, s);
    free(s);
}

void hp_exe_dir(char *out, size_t cap) {
    hp_exe_path(out, cap);
    char *cut = strrchr(out, '/');
    if (cut) *cut = 0;
}

bool hp_abspath(const char *path, char *out, size_t cap) {
    wchar_t *w = wide(path);
    for (wchar_t *p = w; *p; p++) if (*p == L'/') *p = L'\\';
    wchar_t full[32768];
    DWORD n = 0;
    HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        n = GetFinalPathNameByHandleW(h, full, HP_COUNT(full), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        CloseHandle(h);
    }
    if (!n || n >= HP_COUNT(full)) n = GetFullPathNameW(w, HP_COUNT(full), full, NULL);
    free(w);
    if (!n || n >= HP_COUNT(full)) return false;
    const wchar_t *start = full;
    wchar_t unc[32768];
    if (wcsncmp(full, L"\\\\?\\UNC\\", 8) == 0) {
        swprintf(unc, HP_COUNT(unc), L"\\\\%ls", full + 8);
        start = unc;
    } else if (wcsncmp(full, L"\\\\?\\", 4) == 0) start = full + 4;
    char *s = narrow(start);
    for (char *p = s; *p; p++) if (*p == '\\') *p = '/';
    size_t len = strlen(s);
    while (len > 3 && s[len - 1] == '/') s[--len] = 0;
    bool ok = hp_strcpy(out, cap, s);
    free(s);
    return ok;
}

typedef struct {
    char *name;
    hp_dirent e;
} dir_item;

static int dir_cmp(const void *a, const void *b) {
    return strcmp(((const dir_item *)a)->name, ((const dir_item *)b)->name);
}

bool hp_list_dir(const char *path, bool (*fn)(const hp_dirent *e, void *ud), void *ud) {
    char pat[1200];
    if (!hp_snprintf(pat, sizeof pat, "%s/*", path)) return false;
    wchar_t *w = wpath(pat);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(w, &fd);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return false;
    dir_item *items = NULL;
    size_t n = 0, cap = 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (n == cap) items = hp_realloc(items, (cap = cap ? cap * 2 : 32) * sizeof *items);
        dir_item *it = &items[n++];
        it->name = narrow(fd.cFileName);
        it->e.name = it->name;
        it->e.is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        it->e.size = (int64_t)((uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow);
        it->e.mtime_ms = filetime_ms(fd.ftLastWriteTime);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (n) qsort(items, n, sizeof *items, dir_cmp);
    bool go = true;
    for (size_t i = 0; i < n; i++) {
        if (go) go = fn(&items[i].e, ud);
        free(items[i].name);
    }
    free(items);
    return true;
}

struct hp_file {
    HANDLE h;
};

hp_file *hp_file_open(const char *path, bool write, hp_err *e) {
    wchar_t *w = wpath(path);
    HANDLE h = CreateFileW(w, GENERIC_READ | (write ? GENERIC_WRITE : 0), FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, write ? OPEN_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD err = GetLastError();
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        char msg[256];
        hp_fail(e, err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ? "not_found" : "open_failed",
                "Could not open %s: %s", path, win_error(err, msg, sizeof msg));
        return NULL;
    }
    hp_file *f = hp_alloc(sizeof *f);
    f->h = h;
    return f;
}

bool hp_file_resize(hp_file *f, int64_t size) {
    DWORD got;
    LARGE_INTEGER cur;
    // sparse: otherwise the first write near the end makes NTFS zero everything before it
    if (GetFileSizeEx(f->h, &cur) && cur.QuadPart < size) DeviceIoControl(f->h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &got, NULL);
    FILE_END_OF_FILE_INFO eof = {.EndOfFile = {.QuadPart = size}};
    return SetFileInformationByHandle(f->h, FileEndOfFileInfo, &eof, sizeof eof) != 0;
}

bool hp_file_pwrite(hp_file *f, int64_t off, const void *data, size_t n) {
    const char *p = data;
    while (n) {
        OVERLAPPED o = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32)};
        DWORD put = 0, want = n > 1u << 30 ? 1u << 30 : (DWORD)n;
        if (!WriteFile(f->h, p, want, &put, &o) || !put) return false;
        p += put;
        off += put;
        n -= put;
    }
    return true;
}

int64_t hp_file_pread(hp_file *f, int64_t off, void *data, size_t n) {
    OVERLAPPED o = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32)};
    DWORD got = 0;
    if (!ReadFile(f->h, data, n > 1u << 30 ? 1u << 30 : (DWORD)n, &got, &o)) return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
    return got;
}

bool hp_file_flush(hp_file *f) { return FlushFileBuffers(f->h) != 0; }

void hp_file_close(hp_file *f) {
    if (!f) return;
    CloseHandle(f->h);
    free(f);
}

// ---- child processes ------------------------------------------------------

struct hp_proc {
    HANDLE process, in_w, out_r;
    DWORD pid;
};

// Every child joins this job. Windows ends the job when its last handle closes, so when this process ends in any way.
static HANDLE child_job(void) {
    static HANDLE job;
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL pending;
    if (InitOnceBeginInitialize(&once, 0, &pending, NULL) && pending) {
        job = CreateJobObjectW(NULL, NULL);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {0};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
        InitOnceComplete(&once, 0, NULL);
    }
    return job;
}

// Quoting rules of CommandLineToArgvW and the C runtime.
static void quote_arg(hp_buf *b, const char *s) {
    if (*s && !strpbrk(s, " \t\n\v\"")) {
        hp_buf_str(b, s);
        return;
    }
    hp_buf_ch(b, '"');
    for (;; s++) {
        size_t slashes = 0;
        while (*s == '\\') {
            slashes++;
            s++;
        }
        size_t put = !*s ? slashes * 2 : *s == '"' ? slashes * 2 + 1 : slashes;
        while (put--) hp_buf_ch(b, '\\');
        if (!*s) break;
        hp_buf_ch(b, *s);
    }
    hp_buf_ch(b, '"');
}

hp_proc *hp_proc_start(const char *const *argv, const char *log_path, hp_err *e) {
    SECURITY_ATTRIBUTES sa = {.nLength = sizeof sa, .bInheritHandle = TRUE};
    HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL, log = INVALID_HANDLE_VALUE;
    char msg[256];
    if (!CreatePipe(&in_r, &in_w, &sa, 1 << 16) || !CreatePipe(&out_r, &out_w, &sa, 1 << 16)) {
        hp_fail(e, "spawn_failed", "Could not create a pipe: %s", win_error(GetLastError(), msg, sizeof msg));
        if (in_r) CloseHandle(in_r);
        if (in_w) CloseHandle(in_w);
        return NULL;
    }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    if (log_path) {
        wchar_t *w = wpath(log_path);
        log = CreateFileW(w, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        free(w);
    }
    hp_buf cmd = {0};
    for (int i = 0; argv[i]; i++) {
        if (i) hp_buf_ch(&cmd, ' ');
        quote_arg(&cmd, argv[i]);
    }
    wchar_t *wcmd = wide(hp_buf_cstr(&cmd));
    hp_buf_free(&cmd);

    // only these three handles are inherited, not every inheritable handle of the server (sockets, downloads)
    HANDLE err = log != INVALID_HANDLE_VALUE ? log : GetStdHandle(STD_ERROR_HANDLE);
    if (err) SetHandleInformation(err, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    HANDLE inherit[3] = {in_r, out_w, err};
    DWORD n_inherit = err && err != INVALID_HANDLE_VALUE ? 3 : 2;
    STARTUPINFOEXW si = {0};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in_r;
    si.StartupInfo.hStdOutput = out_w;
    si.StartupInfo.hStdError = err;
    SIZE_T asz = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &asz);
    si.lpAttributeList = hp_alloc(asz);
    InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &asz);
    UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, n_inherit * sizeof(HANDLE), NULL, NULL);

    PROCESS_INFORMATION pi = {0};
    BOOL ok = CreateProcessW(NULL, wcmd, NULL, NULL, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                             NULL, NULL, &si.StartupInfo, &pi);
    DWORD code = GetLastError();
    DeleteProcThreadAttributeList(si.lpAttributeList);
    free(si.lpAttributeList);
    free(wcmd);
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (!ok) {
        CloseHandle(in_w);
        CloseHandle(out_r);
        hp_fail(e, "spawn_failed", "Could not start %s: %s", argv[0], win_error(code, msg, sizeof msg));
        return NULL;
    }
    AssignProcessToJobObject(child_job(), pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    hp_proc *p = hp_alloc(sizeof *p);
    p->process = pi.hProcess;
    p->pid = pi.dwProcessId;
    p->in_w = in_w;
    p->out_r = out_r;
    return p;
}

int64_t hp_proc_pid(const hp_proc *p) { return p->pid; }

static bool write_all(HANDLE h, const void *data, size_t n) {
    const char *p = data;
    while (n) {
        DWORD put = 0, want = n > 1u << 20 ? 1u << 20 : (DWORD)n;
        if (!WriteFile(h, p, want, &put, NULL)) return false;
        p += put;
        n -= put;
    }
    return true;
}

bool hp_proc_write(hp_proc *p, const void *data, size_t n) { return p->in_w && write_all(p->in_w, data, n); }

int64_t hp_proc_read(hp_proc *p, void *data, size_t n) {
    DWORD got = 0;
    if (!ReadFile(p->out_r, data, (DWORD)n, &got, NULL)) return 0;
    return got;
}

void hp_proc_close_stdin(hp_proc *p) {
    if (p->in_w) CloseHandle(p->in_w);
    p->in_w = NULL;
}

bool hp_proc_wait(hp_proc *p, uint32_t ms, int *exit_code) {
    if (WaitForSingleObject(p->process, ms) != WAIT_OBJECT_0) return false;
    DWORD code = 0;
    GetExitCodeProcess(p->process, &code);
    if (exit_code) *exit_code = (int)code;
    return true;
}

void hp_proc_kill(hp_proc *p) { TerminateProcess(p->process, 137); }

void hp_proc_free(hp_proc *p) {
    if (!p) return;
    if (!hp_proc_wait(p, 0, NULL)) {
        hp_proc_kill(p);
        hp_proc_wait(p, 5000, NULL);
    }
    hp_proc_close_stdin(p);
    CloseHandle(p->out_r);
    CloseHandle(p->process);
    free(p);
}

static HANDLE real_stdout;
static hp_mutex stdout_lock;

bool hp_stdio_take(void) {
    HANDLE self = GetCurrentProcess(), out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!out || out == INVALID_HANDLE_VALUE) return false;
    if (!DuplicateHandle(self, out, self, &real_stdout, 0, FALSE, DUPLICATE_SAME_ACCESS)) return false;
    fflush(stdout);
    if (_dup2(_fileno(stderr), _fileno(stdout)) != 0) return false;
    SetStdHandle(STD_OUTPUT_HANDLE, GetStdHandle(STD_ERROR_HANDLE));
    return true;
}

bool hp_stdio_write(const void *data, size_t n) {
    hp_lock(&stdout_lock);
    bool ok = write_all(real_stdout, data, n);
    hp_unlock(&stdout_lock);
    return ok;
}

int64_t hp_stdio_read(void *data, size_t n) {
    DWORD got = 0;
    if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), data, (DWORD)n, &got, NULL)) return 0;
    return got;
}

bool hp_lock_down(hp_err *e) {
    char msg[256];
    PROCESS_MITIGATION_CHILD_PROCESS_POLICY no = {.NoChildProcessCreation = 1};
    if (SetProcessMitigationPolicy(ProcessChildProcessPolicy, &no, sizeof no)) return true;
    return hp_fail(e, "lock_failed", "Windows did not lock the model process: %s", win_error(GetLastError(), msg, sizeof msg));
}

// ---- measurements ---------------------------------------------------------

static int physical_cores(void) {
    DWORD n = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &n);
    if (!n) return 0;
    char *b = hp_alloc(n);
    int cores = 0;
    if (GetLogicalProcessorInformationEx(RelationProcessorCore, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)b, &n)) {
        for (DWORD i = 0; i < n; i += ((PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(b + i))->Size) cores++;
    }
    free(b);
    return cores;
}

bool hp_sample_system(hp_sys_sample *out) {
    static int cores;
    MEMORYSTATUSEX m = {.dwLength = sizeof m};
    FILETIME idle, kernel, user;
    if (!GlobalMemoryStatusEx(&m) || !GetSystemTimes(&idle, &kernel, &user)) return false;
    out->ram_total = m.ullTotalPhys;
    out->ram_available = m.ullAvailPhys;
    out->cpu_total = filetime_100ns(kernel) + filetime_100ns(user);  // kernel time includes idle time
    out->cpu_busy = out->cpu_total - filetime_100ns(idle);
    out->cpu_count = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (!cores) cores = physical_cores();
    out->cpu_cores = cores ? cores : out->cpu_count;
    return true;
}

void hp_cpu_name(char *out, size_t cap) {
    wchar_t w[128] = L"";
    DWORD n = sizeof w;
    RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString",
                 RRF_RT_REG_SZ, NULL, w, &n);
    char *s = narrow(w);
    size_t len = strlen(s);
    while (len && s[len - 1] == ' ') s[--len] = 0;
    hp_strcpy(out, cap, *s ? s : "Unknown CPU");
    free(s);
}

bool hp_sample_process(int64_t pid, hp_proc_sample *out) {
    HANDLE h = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid) : GetCurrentProcess();
    if (!h) return false;
    // PROCESS_MEMORY_COUNTERS_EX2, which older SDKs do not have. Windows before 10 22H2 refuses its size.
    struct {
        PROCESS_MEMORY_COUNTERS_EX ex;
        SIZE_T  private_ws;
        ULONG64 shared_commit;
    } m = {.ex.cb = sizeof m};
    FILETIME created, ended, kernel = {0}, user = {0};
    BOOL ex2 = GetProcessMemoryInfo(h, (PROCESS_MEMORY_COUNTERS *)&m, sizeof m);
    m.ex.cb = ex2 ? m.ex.cb : sizeof m.ex;
    BOOL ok = (ex2 || GetProcessMemoryInfo(h, (PROCESS_MEMORY_COUNTERS *)&m.ex, sizeof m.ex)) && GetProcessTimes(h, &created, &ended, &kernel, &user);
    if (pid) CloseHandle(h);
    if (!ok) return false;
    out->rss = m.ex.WorkingSetSize;
    // PrivateUsage is no measure of RAM: the graphics driver books all video memory of the process there
    out->private_bytes = ex2 ? m.private_ws : m.ex.PrivateUsage < m.ex.WorkingSetSize ? m.ex.PrivateUsage : m.ex.WorkingSetSize;
    out->cpu_us = (filetime_100ns(kernel) + filetime_100ns(user)) / 10;
    return true;
}

// ---- dynamic libraries ----------------------------------------------------

struct hp_dl {
    HMODULE h;
};

hp_dl *hp_dl_open(const char *path, hp_err *e) {
    char full[2048], msg[256];
    // a bare name such as nvml.dll is only looked up in System32
    bool bare = !strchr(path, '/') && !strchr(path, '\\');
    if (!bare && !hp_abspath(path, full, sizeof full)) hp_strcpy(full, sizeof full, path);
    wchar_t *w = wide(bare ? path : full);
    for (wchar_t *p = w; *p; p++) if (*p == L'/') *p = L'\\';
    HMODULE h = LoadLibraryExW(w, NULL, bare ? LOAD_LIBRARY_SEARCH_SYSTEM32
                                             : LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    DWORD err = GetLastError();
    free(w);
    if (!h) {
        hp_fail(e, "library_failed", "Could not load %s: %s", path, win_error(err, msg, sizeof msg));
        return NULL;
    }
    hp_dl *l = hp_alloc(sizeof *l);
    l->h = h;
    return l;
}

void *hp_dl_sym(hp_dl *l, const char *name) { return (void *)GetProcAddress(l->h, name); }

void hp_dl_close(hp_dl *l) {
    if (!l) return;
    FreeLibrary(l->h);
    free(l);
}

// ---- misc -----------------------------------------------------------------

static void (*interrupt_fn)(void);

static BOOL WINAPI ctrl_handler(DWORD type) {
    if (interrupt_fn) interrupt_fn();
    // Windows ends the process as soon as this returns for these events: give main time to finish
    if (type == CTRL_CLOSE_EVENT || type == CTRL_SHUTDOWN_EVENT || type == CTRL_LOGOFF_EVENT) Sleep(5000);
    return TRUE;
}

void hp_on_interrupt(void (*fn)(void)) {
    interrupt_fn = fn;
    SetConsoleCtrlHandler(ctrl_handler, TRUE);
}

bool hp_random(void *out, size_t n) {
    return BCryptGenRandom(NULL, out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

void hp_setenv(const char *key, const char *value) {
    // Every copy: that of the system, of the C runtime in this program, and of the shared C runtime, which libraries use
    // and which has taken its copy when it was loaded.
    wchar_t *k = wide(key), *v = wide(value);
    SetEnvironmentVariableW(k, v);
    _wputenv_s(k, v);
    HMODULE crt = GetModuleHandleW(L"ucrtbase.dll");
    errno_t (__cdecl *put)(const wchar_t *, const wchar_t *) = crt ? (errno_t (__cdecl *)(const wchar_t *, const wchar_t *))(void *)GetProcAddress(crt, "_wputenv_s") : NULL;
    if (put) put(k, v);
    free(k);
    free(v);
}

void hp_open_browser(const char *url) {
    if (!hp_starts(url, "http://127.0.0.1:")) return;
    wchar_t *w = wide(url);
    ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL);
    free(w);
}

void hp_console_utf8(void) { SetConsoleOutputCP(CP_UTF8); }

void hp_utf8_args(int *argc, char ***argv) {
    int n = 0;
    wchar_t **w = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!w) return;
    char **out = hp_alloc(((size_t)n + 1) * sizeof *out);
    for (int i = 0; i < n; i++) out[i] = narrow(w[i]);
    LocalFree(w);
    *argc = n;
    *argv = out;
}
#endif
