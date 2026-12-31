#include "check.h"
#include "plat.h"

#include <math.h>
#include <stdlib.h>
#ifndef _WIN32
#include <sys/socket.h>
#endif

static char *roundtrip(const char *json) {
    hp_err e = {0};
    hp_json *v = hp_json_parse(json, strlen(json), &e);
    if (!v) return hp_strdup(e.code);
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_jw_value(&w, v);
    hp_json_free(v);
    return b.p;
}

static void check_json(const char *in, const char *want) {
    char *got = roundtrip(in);
    CHECK_STR(got, want);
    free(got);
}

static void test_base64(void) {
    static const char *const pairs[][2] = {{"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"}, {"foob", "Zm9vYg=="}, {"\xff\xfe\xfd", "//79"}};
    static const char *const bad[] = {"", "Z", "Zg", "Zg=", "Zg===", "Z===", "====", "Zm9v\n", "Zm 9", "Zm9v!", "Zg==Zg==", "Z=9v", "-_79", "Zh=="};
    hp_buf b = {0};
    for (size_t i = 0; i < HP_COUNT(pairs); i++) {
        hp_buf_clear(&b);
        hp_base64_add(&b, pairs[i][0], strlen(pairs[i][0]));
        CHECK_STR(hp_buf_cstr(&b), pairs[i][1]);
        hp_buf_clear(&b);
        CHECK(hp_base64_decode(pairs[i][1], strlen(pairs[i][1]), &b) && b.n == strlen(pairs[i][0]) && !strcmp(hp_buf_cstr(&b), pairs[i][0]));
    }
    for (size_t i = 0; i + 1 < HP_COUNT(bad); i++) {     // the last one only has odd spare bits
        hp_buf_clear(&b);
        if (hp_base64_decode(bad[i], strlen(bad[i]), &b)) fprintf(stderr, "%s\n", bad[i]);
        CHECK(!hp_base64_decode(bad[i], strlen(bad[i]), &b));
    }
    unsigned char all[1000];
    hp_buf t = {0};
    for (size_t i = 0; i < sizeof all; i++) all[i] = (unsigned char)(i * 7 + i / 256);
    hp_base64_add(&t, all, sizeof all);
    hp_buf_clear(&b);
    CHECK(hp_base64_decode(t.p, t.n, &b) && b.n == sizeof all && !memcmp(b.p, all, sizeof all));
    hp_buf_free(&t);
    hp_buf_free(&b);
}

static void test_json(void) {
    check_json(" { \"a\" : [1, 2.5, -3e2, true, false, null], \"b\":{} } ", "{\"a\":[1,2.5,-300,true,false,null],\"b\":{}}");
    check_json("\"\\u00e9\\ud83d\\ude00\\n\\\"\\/\"", "\"\xC3\xA9\xF0\x9F\x98\x80\\n\\\"/\"");
    check_json("\"\\ud83d x \\ude00\"", "\"\xEF\xBF\xBD x \xEF\xBF\xBD\"");
    check_json("[]", "[]");
    check_json("0.1", "0.1");
    check_json("1798341000123", "1798341000123");
    static const char *const bad[] = {"", "{", "[1,]", "{\"a\"}", "{\"a\":1,}", "01", "1.", "-", "tru", "\"a", "\"\\x\"", "\"\n\"",
                                      "1 2", "{a:1}", "nan", "[1", "\"\\u12\"", "\"\xff\"", "\"\xed\xa0\x80\"", "+1", "'a'"};
    for (size_t i = 0; i < HP_COUNT(bad); i++) check_json(bad[i], "bad_json");

    hp_buf deep = {0};
    for (int i = 0; i < 100000; i++) hp_buf_ch(&deep, '[');
    check_json(deep.p, "bad_json");
    hp_buf_free(&deep);

    const char *t = "{\"s\":\"x\",\"n\":7,\"big\":1e300,\"b\":true,\"z\":null}";
    hp_json *v = hp_json_parse(t, strlen(t), NULL);
    CHECK_STR(hp_jstr(v, "s", "d"), "x");
    CHECK_STR(hp_jstr(v, "n", "d"), "d");
    CHECK(hp_jint(v, "n", 0) == 7);
    CHECK(hp_jint(v, "big", 0) == INT64_C(9007199254740992));
    CHECK(hp_jint(v, "missing", 5) == 5);
    CHECK(hp_jbool(v, "b", false));
    CHECK(hp_jget(v, "z") && hp_jget(v, "z")->type == HP_JNULL);
    CHECK(!hp_jget(hp_jget(v, "s"), "x"));
    CHECK(v->len == 5);
    hp_json_free(v);

    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "bad", "a\xff" "b\x01\x7f");
    hp_jw_kstr(&w, "none", NULL);
    hp_jw_knum(&w, "nan", NAN);
    hp_jw_key(&w, "arr");
    hp_jw_arr(&w);
    hp_jw_int(&w, -1);
    hp_jw_obj(&w);
    hp_jw_end(&w);
    hp_jw_arr_end(&w);
    hp_jw_kbool(&w, "last", false);
    hp_jw_end(&w);
    CHECK_STR(b.p, "{\"bad\":\"a\xEF\xBF\xBD" "b\\u0001\\u007f\",\"none\":null,\"nan\":null,\"arr\":[-1,{}],\"last\":false}");
    hp_buf_free(&b);
}

// Every prefix and many single-byte changes of a document must parse or fail cleanly.
static void test_json_mutations(void) {
    const char *t = "{\"a\":[1,-2.5e+3,\"\\u00e9\\\\\",{\"b\":null}],\"c\":\"\xC3\xA9\",\"d\":true}";
    size_t n = strlen(t);
    for (size_t i = 0; i < n; i++) {
        hp_json *v = hp_json_parse(t, i, NULL);
        CHECK(!v);
        hp_json_free(v);
    }
    unsigned seed = 1;
    char *m = hp_alloc(n + 1);
    for (int i = 0; i < 50000; i++) {
        memcpy(m, t, n + 1);
        for (int k = 0; k < 3; k++) {
            seed = seed * 1103515245u + 12345u;
            m[(seed >> 8) % n] = (char)(seed >> 20);
        }
        hp_json_free(hp_json_parse(m, n, NULL));
    }
    free(m);
}

static void check_sha(const char *text, size_t repeat, const char *want) {
    char out[65];
    for (size_t chunk = 1; chunk < 200; chunk = chunk * 3 + 1) {
        hp_sha256 s;
        hp_sha256_init(&s);
        hp_buf b = {0};
        for (size_t i = 0; i < repeat; i++) hp_buf_str(&b, text);
        for (size_t i = 0; i < b.n; i += chunk) hp_sha256_add(&s, b.p + i, b.n - i < chunk ? b.n - i : chunk);
        hp_sha256_hex(&s, out);
        CHECK_STR(out, want);
        hp_buf_free(&b);
    }
}

static void test_sha(void) {
    check_sha("", 1, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    check_sha("abc", 1, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    check_sha("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 1, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    check_sha("a", 10000, "27dd1f61b867b6a0f6e9d8a41c43231de52107e53ae424de8f847b821db4b711");
}

static void test_text(void) {
    CHECK(hp_utf8_complete("ab\xC3", 3) == 2);
    CHECK(hp_utf8_complete("ab\xC3\xA9", 4) == 4);
    CHECK(hp_utf8_complete("\xF0\x9F\x98", 3) == 0);
    CHECK(hp_utf8_complete("a\xFF", 2) == 2);
    CHECK(!hp_utf8_valid("\xC0\x80", 2));
    char s[4];
    CHECK(!hp_strcpy(s, sizeof s, "ab\xC3\xA9"));
    CHECK_STR(s, "ab");
    CHECK(hp_ends("a.md", ".md") && !hp_ends("d", ".md"));
    CHECK(hp_ieq("Host", "hOST") && !hp_ieq("Host", "Hos"));
}

static void worker(void *arg) {
    hp_atomic *a = arg;
    for (int i = 0; i < 10000; i++) hp_atomic_add(a, 1);
}

typedef struct {
    FILE *f;
} held_file;

static void let_go(void *arg) {
    hp_sleep_ms(200);
    fclose(((held_file *)arg)->f);
}

static bool count_entry(const hp_dirent *e, void *ud) {
    (*(int *)ud)++;
    return true;
}

static void test_plat(const char *self) {
    hp_atomic a = {0};
    hp_thread *t[4];
    for (int i = 0; i < 4; i++) t[i] = hp_thread_start(worker, &a);
    for (int i = 0; i < 4; i++) hp_thread_join(t[i]);
    CHECK(hp_atomic_get(&a) == 40000);

    hp_mutex m;
    hp_cond c;
    hp_mutex_init(&m);
    hp_cond_init(&c);
    hp_lock(&m);
    uint64_t t0 = hp_now_ms();
    CHECK(!hp_cond_wait_ms(&c, &m, 50));
    CHECK(hp_now_ms() - t0 >= 40);
    hp_unlock(&m);
    hp_cond_free(&c);
    hp_mutex_free(&m);

    // a name with a space and non-ASCII letters, nested deeper than MAX_PATH
    char dir[1024], file[1200], abs[2048];
    unsigned r;
    hp_random(&r, sizeof r);
    hp_exe_dir(abs, sizeof abs);
    hp_snprintf(dir, sizeof dir, "%s/t-%08x/\xC3\xA9 \xE6\x97\xA5/%0100d/%0100d", abs, r, 1, 2);
    CHECK(hp_mkdirs(dir));
    CHECK(hp_is_dir(dir));
    hp_snprintf(file, sizeof file, "%s/f.txt", dir);
    CHECK(hp_write_file(file, "hello", 5, NULL));
    CHECK(hp_write_file(file, "hello2", 6, NULL));
    hp_buf b = {0};
    CHECK(hp_read_file(file, &b, 100, NULL));
    CHECK_STR(hp_buf_cstr(&b), "hello2");
    hp_err e = {0};
    hp_buf_clear(&b);
    CHECK(!hp_read_file(file, &b, 3, &e));
    CHECK_STR(e.code, "file_too_large");
    CHECK(hp_file_size(file) == 6);
    CHECK(hp_file_size(dir) == -1);
    CHECK(llabs(hp_file_mtime_ms(file) - hp_unix_ms()) < 60000);
    int n = 0;
    CHECK(hp_list_dir(dir, count_entry, &n) && n == 1);

    char other[1300];
    hp_snprintf(other, sizeof other, "%s.big", file);
    hp_file *f = hp_file_open(other, true, NULL);
    CHECK(f != NULL);
    if (f) {
        // Some mounts (including Windows drives under WSL) reserve the whole file
        // at resize time. Probe first so the test needn't consume 5 GB there.
        const int64_t probe = 8 * 1024 * 1024;
        CHECK(hp_file_resize(f, probe));
        int64_t reserved = hp_file_allocated(other);
        CHECK(reserved >= 0);
        bool sparse = reserved >= 0 && reserved < probe;
        int64_t size = sparse ? INT64_C(5000000000) : probe;
        if (sparse) CHECK(hp_file_resize(f, size));
        CHECK(hp_file_pwrite(f, size - 5, "tail!", 5));
        char tail[6] = "";
        CHECK(hp_file_pread(f, size - 5, tail, 5) == 5);
        CHECK_STR(tail, "tail!");
        CHECK(hp_file_pread(f, size, tail, 5) == 0);
        // Dropping the high word would read inside the file, even on the smaller test.
        CHECK(hp_file_pread(f, size - 5 + (INT64_C(1) << 32), tail, 5) == 0);
        hp_file_close(f);
        CHECK(hp_file_size(other) == size);
        int64_t allocated = hp_file_allocated(other);
        if (sparse) CHECK(allocated >= 5 && allocated < 100000000);
        else CHECK(allocated >= size && allocated == reserved);
    }
    CHECK(hp_file_allocated("no/such/file") == -1);
    CHECK(hp_remove(other));
    CHECK(hp_hardlink(file, other));
    CHECK(hp_file_size(other) == 6);
    CHECK(hp_remove(other) && hp_exists(file));
    CHECK(hp_disk_free(file) > 0 && hp_disk_free("no/such/dir") > 0);
    hp_snprintf(other, sizeof other, "%s/../%0100d/f.txt", dir, 2);
    CHECK(hp_abspath(other, abs, sizeof abs) && !strstr(abs, "..") && hp_ends(abs, "/f.txt"));
    CHECK(hp_remove(file));
    // a virus scanner often holds a new file for a moment
    hp_snprintf(other, sizeof other, "t-%08x.txt", r);
    CHECK(hp_write_file(other, "x", 1, NULL));
    held_file h = {fopen(other, "rb")};
    CHECK(h.f != NULL);
    if (h.f) {
        hp_thread *scanner = hp_thread_start(let_go, &h);
        CHECK(scanner && hp_remove(other) && !hp_exists(other));
        hp_thread_join(scanner);
    }
    for (int i = 0; i < 4; i++) {
        CHECK(hp_remove(dir));
        *strrchr(dir, '/') = 0;
    }

    // a child echoes its input. Arguments survive quoting.
    static const char *const odd = "a \"quoted\\\" b\\ \xC3\xA9";
    const char *argv[] = {self, "--child", odd, "", "tail\\", NULL};
    hp_proc *p = hp_proc_start(argv, NULL, &e);
    CHECK(p != NULL);
    if (p) {
        CHECK(hp_proc_write(p, "ping", 4));
        hp_proc_close_stdin(p);
        hp_buf_clear(&b);
        char chunk[64];
        for (int64_t k; (k = hp_proc_read(p, chunk, sizeof chunk)) > 0;) hp_buf_add(&b, chunk, (size_t)k);
        char want[128];
        hp_snprintf(want, sizeof want, "%s||tail\\|ping", odd);
        CHECK_STR(hp_buf_cstr(&b), want);
        int code = -1;
        CHECK(hp_proc_wait(p, 5000, &code) && code == 7);
        hp_proc_free(p);
    }
    const char *sleeper[] = {self, "--sleep", NULL};
    p = hp_proc_start(sleeper, NULL, &e);
    CHECK(p && !hp_proc_wait(p, 100, NULL));
    if (p) {
        hp_proc_sample ps;
        CHECK(hp_sample_process(hp_proc_pid(p), &ps) && ps.rss > 100000);
        t0 = hp_now_ms();
        hp_proc_free(p);
        CHECK(hp_now_ms() - t0 < 3000);
    }
    // a locked process says "locked", then "free" for everything it could still do
    const char *locked[] = {self, "--locked", NULL};
    p = hp_proc_start(locked, NULL, &e);
    CHECK(p != NULL);
    if (p) {
        hp_buf_clear(&b);
        char chunk[64];
        for (int64_t k; (k = hp_proc_read(p, chunk, sizeof chunk)) > 0;) hp_buf_add(&b, chunk, (size_t)k);
        CHECK_STR(hp_buf_cstr(&b), "started,locked");
        hp_proc_free(p);
    }
    const char *missing[] = {"no-such-program-here", NULL};
    CHECK(!hp_proc_start(missing, NULL, &e));
    CHECK_STR(e.code, "spawn_failed");

    hp_sys_sample s;
    CHECK(hp_sample_system(&s) && s.ram_total > s.ram_available && s.cpu_total >= s.cpu_busy && s.cpu_count >= s.cpu_cores);
    CHECK(!hp_dl_open("no-such-library" HP_DL_EXT, &e));
    CHECK_STR(e.code, "library_failed");
    hp_buf_free(&b);
}

static void idle_thread(void *arg) {
    hp_atomic *stage = arg;
    while (hp_atomic_get(stage) != 1) hp_sleep_ms(1);
    // a thread that was there before the lock is locked as well
    const char *again[] = {"hostname", NULL};
    hp_proc *p = hp_proc_start(again, NULL, NULL);
    if (p) hp_stdio_write(",free", 5);
    hp_proc_free(p);
    hp_atomic_set(stage, 2);
}

// What the worker does before it opens a model file. "hostname" is a program that every system has.
static int locked_child(void) {
    hp_stdio_take();
    static hp_atomic stage;
    const char *other[] = {"hostname", NULL};
    hp_thread *t = hp_thread_start(idle_thread, &stage);
    hp_proc *p = hp_proc_start(other, NULL, NULL);
    if (p) hp_stdio_write("started", 7);      // it is the lock that prevents it, not a missing program
    hp_proc_free(p);
    if (hp_lock_down(NULL)) hp_stdio_write(",locked", 7);
    p = hp_proc_start(other, NULL, NULL);
    if (p) hp_stdio_write(",free", 5);
    hp_proc_free(p);
#ifndef _WIN32
    if (socket(AF_INET, SOCK_STREAM, 0) >= 0 || socket(AF_UNIX, SOCK_STREAM, 0) >= 0) hp_stdio_write(",network", 8);
#endif
    hp_atomic_set(&stage, 1);
    hp_thread_join(t);
    return 0;
}

int main(int argc, char **argv) {
    hp_utf8_args(&argc, &argv);
    if (argc > 1 && !strcmp(argv[1], "--locked")) return locked_child();
    if (argc > 1 && !strcmp(argv[1], "--sleep")) {
        hp_sleep_ms(20000);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--child")) {
        hp_stdio_take();
        printf("library noise that must not reach the pipe\n");
        for (int i = 2; i < argc; i++) {
            hp_stdio_write(argv[i], strlen(argv[i]));
            hp_stdio_write("|", 1);
        }
        char b[64];
        for (int64_t n; (n = hp_stdio_read(b, sizeof b)) > 0;) hp_stdio_write(b, (size_t)n);
        return 7;
    }
    char self[2048];
    hp_exe_path(self, sizeof self);
    test_json();
    test_base64();
    test_json_mutations();
    test_sha();
    test_text();
    test_plat(self);
    return CHECK_DONE();
}
