// Linux and macOS implementation of plat.h.
#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#else
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#endif

#include "plat.h"

#define IO_MAX ((size_t)1 << 30)   // macOS refuses more than INT_MAX bytes in one call

static const char *os_error(int code, char *buf, size_t cap) {
    hp_snprintf(buf, cap, "%s (%d)", strerror(code), code);
    return buf;
}

// Runs before main, so it also covers programs that open files or start threads first.
__attribute__((constructor)) static void startup(void) {
    // When a standard descriptor is closed, the next file or socket would get its number and printf would write into it.
    int fd;
    do fd = open("/dev/null", O_RDWR); while (fd >= 0 && fd <= 2);
    if (fd > 2) close(fd);
    signal(SIGPIPE, SIG_IGN);   // a write to a closed pipe or socket fails instead of ending the program
    signal(SIGCHLD, SIG_DFL);   // if the parent left it ignored, the exit codes of our children would be lost
}

// ---- time -----------------------------------------------------------------

uint64_t hp_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

uint64_t hp_now_ms(void) { return hp_now_us() / 1000; }

int64_t hp_unix_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

void hp_sleep_ms(uint32_t ms) {
    struct timespec t = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000};
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}

// ---- threads --------------------------------------------------------------

struct hp_thread {
    pthread_t t;
};

typedef struct {
    hp_thread_fn fn;
    void *arg;
} thread_start;

static void *thread_main(void *p) {
    thread_start s = *(thread_start *)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}

hp_thread *hp_thread_start(hp_thread_fn fn, void *arg) {
    thread_start *s = hp_alloc(sizeof *s);
    s->fn = fn;
    s->arg = arg;
    hp_thread *t = hp_alloc(sizeof *t);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, (size_t)8 << 20);   // macOS gives only 512 KB. Unused pages cost nothing
    int rc = pthread_create(&t->t, &a, thread_main, s);
    pthread_attr_destroy(&a);
    if (rc != 0) {
        free(s);
        free(t);
        return NULL;
    }
    return t;
}

void hp_thread_join(hp_thread *t) {
    if (!t) return;
    pthread_join(t->t, NULL);
    free(t);
}

void hp_thread_detach(hp_thread *t) {
    if (!t) return;
    pthread_detach(t->t);
    free(t);
}

// These only fail on a programming error, such as a mutex that was never initialised. On macOS an all-zero
// mutex is such an error, and going on without the lock would corrupt data.
static void must(int rc, const char *what) {
    if (rc == 0) return;
    fprintf(stderr, "hephaestus: %s failed: %s\n", what, strerror(rc));
    abort();
}

void hp_mutex_init(hp_mutex *m) { must(pthread_mutex_init(&m->m, NULL), "hp_mutex_init"); }
void hp_mutex_free(hp_mutex *m) { pthread_mutex_destroy(&m->m); }
void hp_lock(hp_mutex *m) { must(pthread_mutex_lock(&m->m), "hp_lock"); }
void hp_unlock(hp_mutex *m) { must(pthread_mutex_unlock(&m->m), "hp_unlock"); }

void hp_cond_init(hp_cond *c) {
    pthread_condattr_t a;
    pthread_condattr_init(&a);
#ifndef __APPLE__
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
#endif
    must(pthread_cond_init(&c->c, &a), "hp_cond_init");
    pthread_condattr_destroy(&a);
}

void hp_cond_free(hp_cond *c) { pthread_cond_destroy(&c->c); }
void hp_cond_wait(hp_cond *c, hp_mutex *m) { must(pthread_cond_wait(&c->c, &m->m), "hp_cond_wait"); }

bool hp_cond_wait_ms(hp_cond *c, hp_mutex *m, uint32_t ms) {
    struct timespec t = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000};
#ifdef __APPLE__
    // macOS cannot select the clock, but it can wait for a duration
    int rc = pthread_cond_timedwait_relative_np(&c->c, &m->m, &t);
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    t.tv_sec += now.tv_sec;
    t.tv_nsec += now.tv_nsec;
    if (t.tv_nsec >= 1000000000) {
        t.tv_sec++;
        t.tv_nsec -= 1000000000;
    }
    int rc = pthread_cond_timedwait(&c->c, &m->m, &t);
#endif
    if (rc == ETIMEDOUT) return false;
    must(rc, "hp_cond_wait_ms");
    return true;
}

void hp_cond_signal(hp_cond *c) { pthread_cond_signal(&c->c); }
void hp_cond_broadcast(hp_cond *c) { pthread_cond_broadcast(&c->c); }

long hp_atomic_get(hp_atomic *a) { return __atomic_load_n(&a->v, __ATOMIC_SEQ_CST); }
void hp_atomic_set(hp_atomic *a, long v) { __atomic_store_n(&a->v, v, __ATOMIC_SEQ_CST); }
long hp_atomic_add(hp_atomic *a, long d) { return __atomic_add_fetch(&a->v, d, __ATOMIC_SEQ_CST); }

// ---- files ----------------------------------------------------------------

static int64_t stat_mtime_ms(const struct stat *st) {
#ifdef __APPLE__
    struct timespec t = st->st_mtimespec;
#else
    struct timespec t = st->st_mtim;
#endif
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

bool hp_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

bool hp_is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int64_t hp_file_size(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) ? (int64_t)st.st_size : -1;
}

int64_t hp_file_allocated(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) ? (int64_t)st.st_blocks * 512 : -1;
}

int64_t hp_file_mtime_ms(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? stat_mtime_ms(&st) : -1;
}

bool hp_mkdirs(const char *path) {
    if (hp_is_dir(path)) return true;
    char *p = hp_strdup(path);
    for (char *s = p; *s; s++) {
        if (*s != '/' || s == p || s[-1] == '/') continue;
        *s = 0;
        mkdir(p, 0777);
        *s = '/';
    }
    mkdir(p, 0777);
    free(p);
    return hp_is_dir(path);
}

bool hp_remove(const char *path) {
    return (hp_is_dir(path) ? rmdir(path) : unlink(path)) == 0;     // rmdir refuses a link to a directory
}

static bool flush_fd(int fd) {
#ifdef __APPLE__
    if (fcntl(fd, F_FULLFSYNC) == 0) return true;   // fsync alone leaves the data in the cache of the drive
#endif
    return fsync(fd) == 0;
}

bool hp_rename(const char *from, const char *to) {
    // when both names are hard links to one file already, POSIX reports success and leaves both
    if (rename(from, to) != 0) return false;
    // The new name is on the disk only after its directory is. Not every file system can do this: best effort.
    int err = errno;
    char *dir = hp_strdup(to);
    char *cut = strrchr(dir, '/');
    if (cut) cut[cut == dir] = 0;
    int fd = open(cut ? dir : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
    free(dir);
    errno = err;
    return true;
}

bool hp_hardlink(const char *existing, const char *link_path) {
    // Follow a symbolic link: a hard link to the link itself breaks when its target is relative (Hugging Face cache).
    return linkat(AT_FDCWD, existing, AT_FDCWD, link_path, AT_SYMLINK_FOLLOW) == 0;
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

static bool write_all(int fd, const void *data, size_t n) {
    const char *p = data;
    while (n) {
        ssize_t put = write(fd, p, n > IO_MAX ? IO_MAX : n);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return false;
        p += put;
        n -= (size_t)put;
    }
    return true;
}

static int64_t read_some(int fd, void *data, size_t n) {
    ssize_t got;
    do got = read(fd, data, n > IO_MAX ? IO_MAX : n); while (got < 0 && errno == EINTR);
    return got;
}

bool hp_write_file(const char *path, const void *data, size_t n, hp_err *e) {
    static hp_atomic serial;
    char msg[256];
    hp_buf tmp = {0};
    hp_buf_fmt(&tmp, "%s.%ld-%ld.tmp", path, (long)getpid(), hp_atomic_add(&serial, 1));
    int err = 0;
    int fd = open(tmp.p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) err = errno;
    else {
        if (!write_all(fd, data, n) || !flush_fd(fd)) err = errno;
        if (close(fd) != 0 && !err) err = errno;   // some network file systems report a full disk here
        if (!err && !hp_rename(tmp.p, path)) err = errno;
        if (err) hp_remove(tmp.p);
    }
    hp_buf_free(&tmp);
    return !err || hp_fail(e, "write_failed", "Could not write %s: %s", path, os_error(err, msg, sizeof msg));
}

static int64_t free_bytes(const char *path) {
#ifdef __APPLE__
    struct statfs s;   // statvfs counts blocks in 32 bits there
    return statfs(path, &s) == 0 ? (int64_t)((uint64_t)s.f_bavail * s.f_bsize) : -1;
#else
    struct statvfs s;
    return statvfs(path, &s) == 0 ? (int64_t)((uint64_t)s.f_bavail * s.f_frsize) : -1;
#endif
}

int64_t hp_disk_free(const char *path) {
    // the path may not exist yet: ask for the nearest parent that does
    char *p = hp_strdup(path);
    int64_t res = *p ? free_bytes(p) : -1;
    while (res < 0) {
        char *cut = strrchr(p, '/');
        if (!cut || cut == p) {
            res = free_bytes(cut ? "/" : ".");
            break;
        }
        *cut = 0;
        res = free_bytes(p);
    }
    free(p);
    return res;
}

void hp_exe_path(char *out, size_t cap) {
    char p[PATH_MAX + 1] = "";
#ifdef __APPLE__
    char raw[PATH_MAX + 1];
    uint32_t n = sizeof raw;
    if (_NSGetExecutablePath(raw, &n) == 0 && !realpath(raw, p)) hp_strcpy(p, sizeof p, raw);
#else
    ssize_t n = readlink("/proc/self/exe", p, sizeof p - 1);
    p[n > 0 ? n : 0] = 0;
#endif
    hp_strcpy(out, cap, p);
}

void hp_exe_dir(char *out, size_t cap) {
    hp_exe_path(out, cap);
    char *cut = strrchr(out, '/');
    if (cut) *cut = 0;
}

bool hp_abspath(const char *path, char *out, size_t cap) {
    if (!*path) return false;
    hp_buf all = {0}, res = {0};
    if (*path != '/') {
        char *cwd = realpath(".", NULL);
        if (!cwd) return false;
        hp_buf_str(&all, cwd);
        hp_buf_ch(&all, '/');
        free(cwd);
    }
    hp_buf_str(&all, path);
    // One part at a time, so that links in the existing part of a path that does not exist yet are resolved too.
    // res has no trailing slash: it is empty for the root.
    hp_buf_str(&res, "");
    for (char *s = all.p; *s;) {
        size_t n = strcspn(s, "/");
        if (n == 2 && s[0] == '.' && s[1] == '.') {
            while (res.n && res.p[res.n - 1] != '/') res.n--;
            if (res.n) res.n--;
            res.p[res.n] = 0;
        } else if (n && !(n == 1 && *s == '.')) {
            hp_buf_ch(&res, '/');
            hp_buf_add(&res, s, n);
            char *real = realpath(res.p, NULL);
            if (real) {
                hp_buf_clear(&res);
                if (strcmp(real, "/") != 0) hp_buf_str(&res, real);
                free(real);
            }
        }
        s += n;
        if (*s) s++;
    }
    bool ok = hp_strcpy(out, cap, res.n ? res.p : "/");
    hp_buf_free(&all);
    hp_buf_free(&res);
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
    DIR *d = opendir(path);
    if (!d) return false;
    dir_item *items = NULL;
    size_t n = 0, cap = 0;
    for (struct dirent *de; (de = readdir(d)) != NULL;) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        struct stat st;
        // a link counts as what it points to, a broken link as itself. Neither: the entry is gone already
        if (fstatat(dirfd(d), de->d_name, &st, 0) != 0 && fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (n == cap) items = hp_realloc(items, (cap = cap ? cap * 2 : 32) * sizeof *items);
        dir_item *it = &items[n++];
        it->name = hp_strdup(de->d_name);
        it->e.name = it->name;
        it->e.is_dir = S_ISDIR(st.st_mode);
        it->e.size = S_ISREG(st.st_mode) ? (int64_t)st.st_size : 0;
        it->e.mtime_ms = stat_mtime_ms(&st);
    }
    closedir(d);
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
    int fd;
};

hp_file *hp_file_open(const char *path, bool write, hp_err *e) {
    struct stat st;
    int err = 0;
    int fd = open(path, (write ? O_RDWR | O_CREAT : O_RDONLY) | O_CLOEXEC, 0666);
    if (fd < 0) err = errno;
    else if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {   // open succeeds here for reading, unlike on Windows
        close(fd);
        err = EISDIR;
    }
    if (err) {
        char msg[256];
        hp_fail(e, err == ENOENT || err == ENOTDIR ? "not_found" : "open_failed",
                "Could not open %s: %s", path, os_error(err, msg, sizeof msg));
        return NULL;
    }
    hp_file *f = hp_alloc(sizeof *f);
    f->fd = fd;
    return f;
}

bool hp_file_resize(hp_file *f, int64_t size) {
    int rc;
    do rc = ftruncate(f->fd, size); while (rc != 0 && errno == EINTR);
    return rc == 0;
}

bool hp_file_pwrite(hp_file *f, int64_t off, const void *data, size_t n) {
    const char *p = data;
    while (n) {
        ssize_t put = pwrite(f->fd, p, n > IO_MAX ? IO_MAX : n, off);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return false;
        p += put;
        off += put;
        n -= (size_t)put;
    }
    return true;
}

int64_t hp_file_pread(hp_file *f, int64_t off, void *data, size_t n) {
    ssize_t got;
    do got = pread(f->fd, data, n > IO_MAX ? IO_MAX : n, off); while (got < 0 && errno == EINTR);
    return got;
}

bool hp_file_flush(hp_file *f) { return flush_fd(f->fd); }

void hp_file_close(hp_file *f) {
    if (!f) return;
    close(f->fd);
    free(f);
}

// ---- child processes ------------------------------------------------------

struct hp_proc {
    pid_t pid;
    int in_w, out_r;
    hp_mutex lock;    // guards ended: after waitpid the pid may belong to another process
    bool ended;
    int exit_code;
};

static bool pipe_cloexec(int fd[2]) {
#ifdef __APPLE__
    if (pipe(fd) != 0) return false;
    fcntl(fd[0], F_SETFD, FD_CLOEXEC);
    fcntl(fd[1], F_SETFD, FD_CLOEXEC);
    return true;
#else
    return pipe2(fd, O_CLOEXEC) == 0;
#endif
}

static int fd_limit(void) {
    long n = sysconf(_SC_OPEN_MAX);
    return n < 0 || n > 65536 ? 65536 : (int)n;   // descriptors are given out lowest first
}

// Between fork and exec: only async-signal-safe calls, because other threads may have held any lock.
static void child_prepare(int in, int out, int err, int limit) {
    dup2(in, 0);
    dup2(out, 1);
    dup2(err, 2);
    // Libraries open descriptors without O_CLOEXEC, so mark them all. An inherited listening socket
    // would keep the port busy after this program has ended.
    bool marked = false;
#ifdef SYS_close_range
    marked = syscall(SYS_close_range, 3u, ~0u, 4u /* CLOSE_RANGE_CLOEXEC, Linux 5.11 */) == 0;
#endif
    for (int fd = 3; !marked && fd < limit; fd++) fcntl(fd, F_SETFD, FD_CLOEXEC);
    setpgid(0, 0);   // Ctrl+C in the terminal reaches only this program, which then ends the child in good order
    sigset_t none;
    sigemptyset(&none);
    signal(SIGPIPE, SIG_DFL);
    sigprocmask(SIG_SETMASK, &none, NULL);
}

typedef struct {
    const char *const *argv;
    int in, out, err;
    pid_t pid;
    int error;    // errno, 0 when the program was started
} spawn_job;

static void spawn_run(spawn_job *j) {
    int report[2];   // carries errno when exec fails, closes without data when it works
    if (!pipe_cloexec(report)) {
        j->error = errno;
        return;
    }
    int limit = fd_limit();
#ifndef __APPLE__
    pid_t self = getpid();
#endif
    j->pid = fork();
    if (j->pid == 0) {
        child_prepare(j->in, j->out, j->err, limit);
#ifndef __APPLE__
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != self) _exit(127);   // it ended before the line above
#endif
        execvp(j->argv[0], (char *const *)j->argv);
        int err = errno;
        write_all(report[1], &err, sizeof err);
        _exit(127);
    }
    j->error = j->pid < 0 ? errno : 0;
    close(report[1]);
    if (j->pid > 0 && read_some(report[0], &j->error, sizeof j->error) > 0) {
        while (waitpid(j->pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    close(report[0]);
}

#ifdef __APPLE__
// macOS has no signal for the death of the parent. There the child ends because its stdin closes:
// the worker leaves its read loop when hp_stdio_read returns 0.
static void spawn(spawn_job *j) { spawn_run(j); }
#else
// Linux sends PR_SET_PDEATHSIG when the THREAD that forked ends, not the process. A worker started from a
// connection thread would die with that connection. So one thread that never ends starts all children.
static pthread_mutex_t spawn_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t spawn_changed = PTHREAD_COND_INITIALIZER;
static spawn_job *spawn_next;

static void *spawn_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&spawn_lock);
    for (;;) {
        while (!spawn_next) pthread_cond_wait(&spawn_changed, &spawn_lock);
        spawn_run(spawn_next);
        spawn_next = NULL;
        pthread_cond_broadcast(&spawn_changed);
    }
    return NULL;
}

static void spawn(spawn_job *j) {
    static bool running;
    pthread_mutex_lock(&spawn_lock);
    if (!running) {
        pthread_t t;
        j->error = pthread_create(&t, NULL, spawn_main, NULL);
        running = !j->error;
        if (running) pthread_detach(t);
    }
    if (running) {
        while (spawn_next) pthread_cond_wait(&spawn_changed, &spawn_lock);   // another start is under way
        spawn_next = j;
        pthread_cond_broadcast(&spawn_changed);
        while (spawn_next == j) pthread_cond_wait(&spawn_changed, &spawn_lock);
    }
    pthread_mutex_unlock(&spawn_lock);
}
#endif

hp_proc *hp_proc_start(const char *const *argv, const char *log_path, hp_err *e) {
    int in[2], out[2];
    char msg[256];
    if (!pipe_cloexec(in)) {
        hp_fail(e, "spawn_failed", "Could not create a pipe: %s", os_error(errno, msg, sizeof msg));
        return NULL;
    }
    if (!pipe_cloexec(out)) {
        hp_fail(e, "spawn_failed", "Could not create a pipe: %s", os_error(errno, msg, sizeof msg));
        close(in[0]);
        close(in[1]);
        return NULL;
    }
    int log = log_path ? open(log_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666) : -1;
    spawn_job j = {.argv = argv, .in = in[0], .out = out[1], .err = log >= 0 ? log : 2};
    spawn(&j);
    close(in[0]);
    close(out[1]);
    if (log >= 0) close(log);
    if (j.error) {
        close(in[1]);
        close(out[0]);
        hp_fail(e, "spawn_failed", "Could not start %s: %s", argv[0], os_error(j.error, msg, sizeof msg));
        return NULL;
    }
    hp_proc *p = hp_alloc(sizeof *p);
    p->pid = j.pid;
    p->in_w = in[1];
    p->out_r = out[0];
    hp_mutex_init(&p->lock);
    return p;
}

int64_t hp_proc_pid(const hp_proc *p) { return p->pid; }

bool hp_proc_write(hp_proc *p, const void *data, size_t n) { return p->in_w >= 0 && write_all(p->in_w, data, n); }

int64_t hp_proc_read(hp_proc *p, void *data, size_t n) {
    int64_t got = read_some(p->out_r, data, n);
    return got > 0 ? got : 0;
}

void hp_proc_close_stdin(hp_proc *p) {
    if (p->in_w >= 0) close(p->in_w);
    p->in_w = -1;
}

static bool proc_ended(hp_proc *p) {
    hp_lock(&p->lock);
    if (!p->ended) {
        int st = 0;
        pid_t r = waitpid(p->pid, &st, WNOHANG);
        if (r == p->pid) {
            p->ended = true;
            p->exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);   // 137 after hp_proc_kill, as on Windows
        } else if (r < 0 && errno == ECHILD) {   // a library has collected it
            p->ended = true;
            p->exit_code = -1;
        }
    }
    bool ended = p->ended;
    hp_unlock(&p->lock);
    return ended;
}

bool hp_proc_wait(hp_proc *p, uint32_t ms, int *exit_code) {
    // POSIX has no wait with a timeout: look again after 1, 2, 4, 8, 16 and then every 20 ms
    uint64_t end = hp_now_ms() + ms;
    for (uint32_t nap = 1; !proc_ended(p); nap = nap < 16 ? nap * 2 : 20) {
        uint64_t now = hp_now_ms();
        if (now >= end) return false;
        hp_sleep_ms(end - now < nap ? (uint32_t)(end - now) : nap);
    }
    if (exit_code) *exit_code = p->exit_code;
    return true;
}

void hp_proc_kill(hp_proc *p) {
    hp_lock(&p->lock);
    if (!p->ended) kill(p->pid, SIGKILL);
    hp_unlock(&p->lock);
}

void hp_proc_free(hp_proc *p) {
    if (!p) return;
    if (!hp_proc_wait(p, 0, NULL)) {
        hp_proc_kill(p);
        hp_proc_wait(p, 5000, NULL);
    }
    hp_proc_close_stdin(p);
    close(p->out_r);
    hp_mutex_free(&p->lock);
    free(p);
}

static int real_stdout = -1;
static pthread_mutex_t stdout_lock = PTHREAD_MUTEX_INITIALIZER;

bool hp_stdio_take(void) {
    fflush(stdout);
    real_stdout = fcntl(1, F_DUPFD_CLOEXEC, 3);
    return real_stdout >= 0 && dup2(2, 1) == 1;
}

bool hp_stdio_write(const void *data, size_t n) {
    pthread_mutex_lock(&stdout_lock);
    bool ok = write_all(real_stdout, data, n);
    pthread_mutex_unlock(&stdout_lock);
    return ok;
}

int64_t hp_stdio_read(void *data, size_t n) {
    int64_t got = read_some(0, data, n);
    return got > 0 ? got : 0;
}

#ifdef __APPLE__
int sandbox_init(const char *profile, uint64_t flags, char **error);   // <sandbox.h> marks it as deprecated, browsers still use it

bool hp_lock_down(hp_err *e) {
    char *why = NULL;
    if (sandbox_init("(version 1)(allow default)(deny process-exec*)(deny process-fork)(deny network*)", 0, &why) == 0) return true;
    return hp_fail(e, "lock_failed", "macOS did not lock the model process: %.200s", why ? why : "no reason given");
}
#else
#if defined(__x86_64__)
#define THIS_ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
#define THIS_ARCH AUDIT_ARCH_AARCH64
#endif

bool hp_lock_down(hp_err *e) {
#ifndef THIS_ARCH
    return hp_fail(e, "lock_failed", "The model process cannot be locked on this kind of processor.");
#else
    // Starting a program, talking to another computer or program, and reaching into another process: all fail with
    // "not permitted". io_uring is in the list because it can do the same without these calls.
#define DENY(call) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (call), 0, 1), BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM)
    struct sock_filter rules[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, THIS_ARCH, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),      // a call in the format of another processor kind
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
#ifdef __x86_64__
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 0, 1),    // the x32 format, which has other numbers
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
#endif
        DENY(SYS_execve), DENY(SYS_execveat), DENY(SYS_socket), DENY(SYS_ptrace), DENY(SYS_process_vm_writev), DENY(425 /* io_uring_setup */),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
#undef DENY
    struct sock_fprog p = {.len = (unsigned short)HP_COUNT(rules), .filter = rules};
    char msg[256];
    // TSYNC: also for the threads that the graphics driver has started already
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &p) == 0) return true;
    return hp_fail(e, "lock_failed", "Linux did not lock the model process: %s", os_error(errno, msg, sizeof msg));
#endif
}
#endif

// ---- measurements ---------------------------------------------------------

#ifdef __APPLE__

static int64_t sysctl_int(const char *name) {
    int64_t v = 0;   // little-endian, so a 32-bit value also lands in the right place
    size_t n = sizeof v;
    return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : 0;
}

bool hp_sample_system(hp_sys_sample *out) {
    mach_port_t host = mach_host_self();
    vm_statistics64_data_t vm;
    mach_msg_type_number_t n = HOST_VM_INFO64_COUNT, n_info = 0;
    processor_cpu_load_info_t cpu = NULL;
    natural_t n_cpu = 0;
    vm_size_t page = 0;
    bool ok = host_page_size(host, &page) == KERN_SUCCESS
        && host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&vm, &n) == KERN_SUCCESS
        && host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &n_cpu, (processor_info_array_t *)&cpu, &n_info) == KERN_SUCCESS;
    mach_port_deallocate(mach_task_self(), host);
    if (!ok) return false;
    out->cpu_busy = out->cpu_total = 0;
    for (natural_t i = 0; i < n_cpu; i++) {
        uint64_t busy = (uint64_t)cpu[i].cpu_ticks[CPU_STATE_USER] + cpu[i].cpu_ticks[CPU_STATE_SYSTEM] + cpu[i].cpu_ticks[CPU_STATE_NICE];
        out->cpu_busy += busy;
        out->cpu_total += busy + cpu[i].cpu_ticks[CPU_STATE_IDLE];
    }
    vm_deallocate(mach_task_self(), (vm_address_t)cpu, n_info * sizeof(integer_t));
    out->ram_total = (uint64_t)sysctl_int("hw.memsize");
    // what the Activity Monitor calls used: memory of programs, wired and compressed. The rest is free or cached files
    uint64_t app = vm.internal_page_count > vm.purgeable_count ? vm.internal_page_count - vm.purgeable_count : 0;
    uint64_t used = (app + vm.wire_count + vm.compressor_page_count) * page;
    out->ram_available = used < out->ram_total ? out->ram_total - used : 0;
    out->cpu_count = (int)sysctl_int("hw.logicalcpu");
    out->cpu_cores = (int)sysctl_int("hw.physicalcpu");
    if (out->cpu_count < 1) out->cpu_count = (int)n_cpu;
    if (out->cpu_cores < 1) out->cpu_cores = out->cpu_count;
    return true;
}

void hp_cpu_name(char *out, size_t cap) {
    char s[256] = "";
    size_t n = sizeof s - 1;
    sysctlbyname("machdep.cpu.brand_string", s, &n, NULL, 0);
    hp_strcpy(out, cap, *s ? s : "Unknown CPU");
}

bool hp_sample_process(int64_t pid, hp_proc_sample *out) {
    struct rusage_info_v2 r;
    mach_timebase_info_data_t tb;
    if (proc_pid_rusage(pid ? (int)pid : (int)getpid(), RUSAGE_INFO_V2, (rusage_info_t *)&r) != 0) return false;
    mach_timebase_info(&tb);
    out->rss = r.ri_resident_size;
    out->private_bytes = r.ri_phys_footprint;   // without clean file pages, with compressed and Metal memory
    // the times are in ticks of mach_absolute_time, which are nanoseconds only on Intel
    out->cpu_us = (uint64_t)((double)(r.ri_user_time + r.ri_system_time) * tb.numer / tb.denom / 1000);
    return true;
}

#else

// A file in /proc or /sys. Free the buffer also on failure.
static bool read_sys(hp_buf *b, const char *path) {
    return hp_read_file(path, b, (size_t)16 << 20, NULL) && b->n > 0;
}

// The value after "key:" at the start of a line, or NULL.
static const char *line_value(const char *text, const char *key) {
    size_t n = strlen(key);
    for (const char *s = text; s; s = strchr(s, '\n')) {
        if (*s == '\n') s++;
        if (strncmp(s, key, n) != 0) continue;
        const char *v = s + n + strspn(s + n, " \t");
        if (*v == ':') return v + 1 + strspn(v + 1, " \t");
    }
    return NULL;
}

static uint64_t line_kib(const char *text, const char *key) {   // in bytes, 0 if absent
    const char *v = line_value(text, key);
    return v ? strtoull(v, NULL, 10) * 1024 : 0;
}

static int cpu_cores;

static void count_cores(void) {
    long n = sysconf(_SC_NPROCESSORS_CONF);
    for (long i = 0; i < n; i++) {
        // "0,12" or "0-1": the hardware threads of one core. Count the core at its first thread
        char path[96];
        hp_buf b = {0};
        hp_snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%ld/topology/thread_siblings_list", i);
        if (read_sys(&b, path) && strtol(b.p, NULL, 10) == i) cpu_cores++;
        hp_buf_free(&b);
    }
}

bool hp_sample_system(hp_sys_sample *out) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    hp_buf mem = {0}, cpu = {0};
    unsigned long long t[8] = {0};
    bool ok = read_sys(&mem, "/proc/meminfo") && read_sys(&cpu, "/proc/stat")
        && sscanf(cpu.p, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &t[0], &t[1], &t[2], &t[3], &t[4], &t[5], &t[6], &t[7]) >= 4;
    if (ok) {
        out->ram_total = line_kib(mem.p, "MemTotal");
        out->ram_available = line_kib(mem.p, "MemAvailable");
        // user, nice, system, idle, iowait, irq, softirq, steal. Guest time is already part of user
        out->cpu_total = 0;
        for (size_t i = 0; i < HP_COUNT(t); i++) out->cpu_total += t[i];
        out->cpu_busy = out->cpu_total - t[3] - t[4];
        out->cpu_count = (int)sysconf(_SC_NPROCESSORS_ONLN);
        pthread_once(&once, count_cores);
        out->cpu_cores = cpu_cores && cpu_cores < out->cpu_count ? cpu_cores : out->cpu_count;
    }
    hp_buf_free(&mem);
    hp_buf_free(&cpu);
    return ok;
}

void hp_cpu_name(char *out, size_t cap) {
    hp_buf b = {0};
    const char *s = NULL;
    if (read_sys(&b, "/proc/cpuinfo")) {
        s = line_value(b.p, "model name");
        if (!s) s = line_value(b.p, "Model");   // boards with an Arm processor
        if (!s) s = line_value(b.p, "Hardware");
    }
    size_t n = s ? strcspn(s, "\n") : 0;
    char *name = n ? hp_strndup(s, n) : hp_strdup("Unknown CPU");
    hp_strcpy(out, cap, name);
    free(name);
    hp_buf_free(&b);
}

bool hp_sample_process(int64_t pid, hp_proc_sample *out) {
    char path[64], self[32] = "self";
    if (pid) hp_snprintf(self, sizeof self, "%lld", (long long)pid);
    hp_buf status = {0}, stat = {0};
    unsigned long long user = 0, kernel = 0;
    hp_snprintf(path, sizeof path, "/proc/%s/status", self);
    bool ok = read_sys(&status, path);
    hp_snprintf(path, sizeof path, "/proc/%s/stat", self);
    ok = ok && read_sys(&stat, path);
    // the name of the program comes first, in parentheses, and may itself contain ") "
    const char *s = ok ? strrchr(stat.p, ')') : NULL;
    ok = s && sscanf(s, ") %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &user, &kernel) == 2;
    if (ok) {
        // counters the kernel keeps anyway. smaps_rollup would walk all page tables of a mapped model instead.
        // After the process has ended the lines are missing, which gives 0
        out->rss = line_kib(status.p, "VmRSS");
        out->private_bytes = line_kib(status.p, "RssAnon") + line_kib(status.p, "VmSwap");
        out->cpu_us = (user + kernel) * 1000000 / (uint64_t)sysconf(_SC_CLK_TCK);
    }
    hp_buf_free(&status);
    hp_buf_free(&stat);
    return ok;
}

#endif

// ---- dynamic libraries ----------------------------------------------------

struct hp_dl {
    void *h;
};

// dir is where path is, NULL when only the system may be searched.
static void *dl_load(const char *path, const char *dir, int depth, char *msg, size_t cap) {
    void *deps[32];
    size_t n = 0;
    void *h;
    while (!(h = dlopen(path, RTLD_NOW | RTLD_LOCAL))) {
        const char *err = dlerror();
        hp_strcpy(msg, cap, err ? err : "unknown error");
        // The loader looks next to a library only when that library was linked with the run path $ORIGIN (or
        // @loader_path on macOS). On Linux help the others: load the dependency it misses from there and try again.
        // It is then found by its name, and stays loaded as long as something uses it.
        const char *end = strstr(msg, ": cannot open shared object file");
        if (!dir || !end || memchr(msg, '/', (size_t)(end - msg)) || depth == 8 || n == HP_COUNT(deps)) break;
        hp_buf dep = {0};
        hp_buf_fmt(&dep, "%s/%.*s", dir, (int)(end - msg), msg);
        deps[n] = hp_exists(dep.p) ? dl_load(dep.p, dir, depth + 1, msg, cap) : NULL;
        hp_buf_free(&dep);
        if (!deps[n]) break;
        n++;
    }
    while (n) dlclose(deps[--n]);
    return h;
}

hp_dl *hp_dl_open(const char *path, hp_err *e) {
    // a bare name such as libnvidia-ml.so.1 is only looked up in the system directories
    char *dir = strchr(path, '/') ? hp_strdup(path) : NULL;
    if (dir) *strrchr(dir, '/') = 0;
    char msg[400];
    void *h = dl_load(path, dir, 0, msg, sizeof msg);
    free(dir);
    if (!h) {
        hp_fail(e, "library_failed", "Could not load %s: %s", path, msg);
        return NULL;
    }
    hp_dl *l = hp_alloc(sizeof *l);
    l->h = h;
    return l;
}

void *hp_dl_sym(hp_dl *l, const char *name) { return dlsym(l->h, name); }

void hp_dl_close(hp_dl *l) {
    if (!l) return;
    dlclose(l->h);
    free(l);
}

// ---- misc -----------------------------------------------------------------

static void (*volatile interrupt_fn)(void);

static void on_signal(int sig) {
    (void)sig;
    int err = errno;
    if (interrupt_fn) interrupt_fn();
    errno = err;
}

void hp_on_interrupt(void (*fn)(void)) {
    static const int sigs[] = {SIGINT, SIGTERM, SIGHUP};   // SIGHUP: the terminal was closed
    interrupt_fn = fn;
    for (size_t i = 0; i < HP_COUNT(sigs); i++) {
        struct sigaction old, sa = {.sa_handler = on_signal, .sa_flags = SA_RESTART};
        sigemptyset(&sa.sa_mask);
        // nohup and shells ignore some of these on purpose for programs in the background
        if (sigaction(sigs[i], NULL, &old) == 0 && old.sa_handler != SIG_IGN) sigaction(sigs[i], &sa, NULL);
    }
}

bool hp_random(void *out, size_t n) {
    char *p = out;
    while (n) {
        size_t k = n > 256 ? 256 : n;   // the most that getentropy gives at once
        if (getentropy(p, k) != 0) return false;
        p += k;
        n -= k;
    }
    return true;
}

void hp_setenv(const char *key, const char *value) { setenv(key, value, 1); }

void hp_open_browser(const char *url) {
    if (!hp_starts(url, "http://127.0.0.1:")) return;
#ifdef __APPLE__
    const char *argv[] = {"open", url, NULL};
#else
    if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) return;   // a server without a desktop
    const char *argv[] = {"xdg-open", url, NULL};
#endif
    int limit = fd_limit(), null = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null < 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() != 0) _exit(0);   // the browser becomes an orphan, so nobody here has to wait for it
        child_prepare(null, null, null, limit);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(null);
    while (pid > 0 && waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

void hp_console_utf8(void) {}

void hp_utf8_args(int *argc, char ***argv) {   // they are UTF-8 already
    (void)argc;
    (void)argv;
}
#endif
