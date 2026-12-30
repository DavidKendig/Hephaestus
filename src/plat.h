// plat.h - everything that differs between Windows, Linux and macOS.
// All paths are UTF-8 and may use '/' on every platform.
// plat_win32.c and plat_posix.c implement this file. No other source file may
// include <windows.h>, <pthread.h> and the like (net code lives in http.c and
// the HTTPS client in https_*.c).
#ifndef HP_PLAT_H
#define HP_PLAT_H

#include "base.h"

// ---- time -----------------------------------------------------------------
uint64_t hp_now_us(void);        // monotonic
uint64_t hp_now_ms(void);
int64_t  hp_unix_ms(void);       // wall clock
void     hp_sleep_ms(uint32_t ms);

// ---- threads --------------------------------------------------------------
typedef struct hp_thread hp_thread;
typedef void (*hp_thread_fn)(void *arg);
hp_thread *hp_thread_start(hp_thread_fn fn, void *arg);   // NULL on failure
void       hp_thread_join(hp_thread *t);                  // also frees t
void       hp_thread_detach(hp_thread *t);                // also frees t

#ifdef _WIN32
typedef struct { void *opaque; } hp_mutex;   // SRWLOCK
typedef struct { void *opaque; } hp_cond;    // CONDITION_VARIABLE
#else
#include <pthread.h>
typedef struct { pthread_mutex_t m; } hp_mutex;
typedef struct { pthread_cond_t c; } hp_cond;
#endif
void hp_mutex_init(hp_mutex *m);
void hp_mutex_free(hp_mutex *m);
void hp_lock(hp_mutex *m);                   // not recursive
void hp_unlock(hp_mutex *m);
void hp_cond_init(hp_cond *c);
void hp_cond_free(hp_cond *c);
void hp_cond_wait(hp_cond *c, hp_mutex *m);
bool hp_cond_wait_ms(hp_cond *c, hp_mutex *m, uint32_t ms); // false on timeout
void hp_cond_signal(hp_cond *c);
void hp_cond_broadcast(hp_cond *c);

typedef struct { volatile long v; } hp_atomic;
long hp_atomic_get(hp_atomic *a);
void hp_atomic_set(hp_atomic *a, long v);
long hp_atomic_add(hp_atomic *a, long d);    // returns the new value

// ---- files ----------------------------------------------------------------
bool    hp_exists(const char *path);
bool    hp_is_dir(const char *path);
int64_t hp_file_size(const char *path);      // -1 if it cannot be read
int64_t hp_file_allocated(const char *path); // what it takes on the disk, less than the size for a sparse file. -1 likewise
int64_t hp_file_mtime_ms(const char *path);  // -1 if it cannot be read
bool    hp_mkdirs(const char *path);         // true if it exists afterwards
bool    hp_remove(const char *path);         // a file or an EMPTY directory, never a link to a directory
bool    hp_rename(const char *from, const char *to);      // replaces an existing file
bool    hp_hardlink(const char *existing, const char *link_path);
bool    hp_read_file(const char *path, hp_buf *out, size_t max_bytes, hp_err *e);
bool    hp_write_file(const char *path, const void *data, size_t n, hp_err *e); // atomic: temp file, flush, rename
int64_t hp_disk_free(const char *path);      // bytes available to this user, -1 on failure
void    hp_exe_path(char *out, size_t cap);  // full path of this program
void    hp_exe_dir(char *out, size_t cap);   // its directory, no trailing slash
// Absolute, normalised path with '/' separators. Resolves "..", and links where the path exists.
bool    hp_abspath(const char *path, char *out, size_t cap);

typedef struct hp_dirent {
    const char *name;
    bool        is_dir;
    int64_t     size;
    int64_t     mtime_ms;
} hp_dirent;
// Calls fn for each entry except "." and "..", in name order. Stops when fn returns false.
bool hp_list_dir(const char *path, bool (*fn)(const hp_dirent *e, void *ud), void *ud);

// Random-access file for parallel downloads. pread/pwrite may be called from several threads.
typedef struct hp_file hp_file;
hp_file *hp_file_open(const char *path, bool write, hp_err *e);   // write: read+write, created if missing
bool     hp_file_resize(hp_file *f, int64_t size);                // sparse where supported
bool     hp_file_pwrite(hp_file *f, int64_t off, const void *data, size_t n);
int64_t  hp_file_pread(hp_file *f, int64_t off, void *data, size_t n); // bytes read, 0 at end, -1 on error
bool     hp_file_flush(hp_file *f);
void     hp_file_close(hp_file *f);

// ---- child processes ------------------------------------------------------
// stdin and stdout are pipes, stderr is appended to log_path (or inherited when NULL).
// The child ends when this process ends, even if this process is killed.
typedef struct hp_proc hp_proc;
hp_proc *hp_proc_start(const char *const *argv, const char *log_path, hp_err *e); // argv ends with NULL
int64_t  hp_proc_pid(const hp_proc *p);
bool     hp_proc_write(hp_proc *p, const void *data, size_t n);   // whole buffer, false if the child is gone
int64_t  hp_proc_read(hp_proc *p, void *data, size_t n);          // blocks, 0 when the child closed stdout
void     hp_proc_close_stdin(hp_proc *p);
bool     hp_proc_wait(hp_proc *p, uint32_t ms, int *exit_code);   // false on timeout
void     hp_proc_kill(hp_proc *p);
void     hp_proc_free(hp_proc *p);                                // kills it if still running

// In the worker: keeps the real stdout for the protocol and points fd 1 at stderr,
// so that a library calling printf cannot corrupt the protocol stream.
bool     hp_stdio_take(void);
bool     hp_stdio_write(const void *data, size_t n);  // the real stdout, thread-safe
int64_t  hp_stdio_read(void *data, size_t n);         // stdin, blocks, 0 at end

// In the worker, before it opens a model file: from here on this process cannot start any program, and on Linux and
// macOS it cannot open a network connection either. The system enforces it and it cannot be undone, so it also holds
// for a manipulated model file that takes over the process.
bool     hp_lock_down(hp_err *e);

// ---- measurements ---------------------------------------------------------
typedef struct hp_sys_sample {
    uint64_t ram_total;      // bytes
    uint64_t ram_available;
    uint64_t cpu_busy;       // cumulative, any unit
    uint64_t cpu_total;      // same unit. busy/total deltas give the load over all CPUs
    int      cpu_count;      // logical
    int      cpu_cores;      // physical, or logical if unknown
} hp_sys_sample;
bool hp_sample_system(hp_sys_sample *out);
void hp_cpu_name(char *out, size_t cap);

typedef struct hp_proc_sample {
    uint64_t rss;            // resident bytes, includes mapped model pages
    uint64_t private_bytes;  // the part of rss that no file backs. Only this process holds it
    uint64_t cpu_us;         // user + kernel time since the process started
} hp_proc_sample;
bool hp_sample_process(int64_t pid, hp_proc_sample *out); // pid 0: this process

// ---- dynamic libraries ----------------------------------------------------
typedef struct hp_dl hp_dl;
hp_dl *hp_dl_open(const char *path, hp_err *e);   // finds dependencies next to path
void  *hp_dl_sym(hp_dl *l, const char *name);
void   hp_dl_close(hp_dl *l);
#ifdef _WIN32
#define HP_DL_PREFIX ""
#define HP_DL_EXT ".dll"
#elif defined(__APPLE__)
#define HP_DL_PREFIX "lib"
#define HP_DL_EXT ".dylib"
#else
#define HP_DL_PREFIX "lib"
#define HP_DL_EXT ".so"
#endif

// ---- misc -----------------------------------------------------------------
void hp_on_interrupt(void (*fn)(void));       // Ctrl+C, console close, SIGTERM. fn runs on another thread or in a handler: only set a flag
bool hp_random(void *out, size_t n);          // cryptographic
void hp_setenv(const char *key, const char *value);
void hp_open_browser(const char *url);        // best effort, http://127.0.0.1 URLs only
void hp_console_utf8(void);
// argv as UTF-8 on every platform. Call first in main.
void hp_utf8_args(int *argc, char ***argv);

#endif
