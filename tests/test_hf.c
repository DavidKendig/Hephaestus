// Offline by default: a fake server inside this program answers instead of Hugging Face.
// With HP_LIVE=1 it also talks to the real one and downloads a 19 MB model.
#include "check.h"
#include "hf.h"
#include "https.h"
#include "test_dir.h"

#include <stdlib.h>
#ifndef _WIN32
#include <unistd.h>
#endif

extern bool (*hp_hf_fetch)(const hp_https_req *req, hp_https_res *res, hp_err *e);
extern int64_t (*hp_hf_disk_free)(const char *path);
extern bool (*hp_hf_remove)(const char *path);
extern bool (*hp_hf_link)(const char *existing, const char *link_path);
extern int64_t hp_hf_chunk;
extern uint32_t hp_hf_retry_ms;
extern int hp_hf_give_up;

#define REV_A "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
#define REV_B "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
#define MIB (1024 * 1024)
enum { CHUNK = 64 * 1024 };

// ---- the fake server ------------------------------------------------------

typedef struct ffile {
    const char *path;
    int64_t     size;
    unsigned    seed;      // decides the content
    const char *raw;       // JSON put into the listing as it is, instead of this file
    const hp_buf *head;    // how the content begins, or NULL
} ffile;

typedef struct frepo {
    const char  *name, *revision;
    bool         gated;
    const char  *json;     // the whole answer, instead of files
    const ffile *files;
} frepo;

enum { OK_, DEAD, DROP, IGNORES_RANGE, OTHER_SIZE, CORRUPT, HANG, SHORT, OVERLONG, STATUS };

static struct {
    hp_mutex     lock;
    const frepo *repos[8];
    int          fault;
    int          fault_count;   // applies to this many file requests, -1: all
    int          status;        // for STATUS
    int          listing_status;
    int          listing_count; // for how many listings, 0: all
    hp_atomic    delay_ms;      // per 16 KiB
    int64_t      served;        // file bytes given out
    int          requests, listings, now, most;
    bool         saw_token, bad_url;
    bool         silent;        // accepts requests and never answers
} srv;

static unsigned char content(unsigned seed, int64_t i) {
    return (unsigned char)(((uint64_t)i * 2654435761u + seed * 7919u) >> 11 ^ (uint64_t)i);
}

static unsigned char byte_of(const ffile *f, int64_t i) {
    return f->head && i < (int64_t)f->head->n ? (unsigned char)f->head->p[i] : content(f->seed, i);
}

static void sha_of(const ffile *f, char out[65]) {
    hp_sha256 s;
    hp_sha256_init(&s);
    unsigned char b[4096];
    for (int64_t i = 0; i < f->size;) {
        size_t n = 0;
        while (n < sizeof b && i < f->size) b[n++] = byte_of(f, i++);
        hp_sha256_add(&s, b, n);
    }
    hp_sha256_hex(&s, out);
}

static void srv_reset(const frepo *a, const frepo *b) {
    hp_lock(&srv.lock);
    for (int i = 0; i < 8; i++) srv.repos[i] = NULL;
    srv.repos[0] = a;
    srv.repos[1] = b;
    srv.fault = OK_;
    srv.fault_count = srv.status = srv.listing_status = srv.listing_count = 0;
    hp_atomic_set(&srv.delay_ms, 0);
    srv.served = 0;
    srv.requests = srv.listings = srv.most = 0;
    srv.saw_token = false;
    hp_unlock(&srv.lock);
}

static void srv_fault(int fault, int count) {
    hp_lock(&srv.lock);
    srv.fault = fault;
    srv.fault_count = count;
    hp_unlock(&srv.lock);
}

static int64_t srv_served(void) {
    hp_lock(&srv.lock);
    int64_t n = srv.served;
    hp_unlock(&srv.lock);
    return n;
}

static hp_atomic stop_seen, slow_stop;       // a run was asked to stop. How long it then takes in ms

static bool cancelled(const hp_https_req *q, hp_err *e) {
    if (!q->cancel || !hp_atomic_get(q->cancel)) return false;
    hp_atomic_set(&stop_seen, 1);
    hp_sleep_ms((uint32_t)hp_atomic_get(&slow_stop));
    return !hp_fail(e, "cancelled", "The transfer was cancelled.");
}

static void listing_json(const frepo *r, hp_buf *b) {
    if (r->json) {
        hp_buf_str(b, r->json);
        return;
    }
    hp_buf_fmt(b, "{\"id\":\"%s\",\"sha\":\"%s\",\"gated\":%s,\"tags\":[\"gguf\",\"license:mit\"],\"siblings\":[{\"rfilename\":\"README.md\",\"size\":5}",
               r->name, r->revision, r->gated ? "\"manual\"" : "false");
    for (const ffile *f = r->files; f->path || f->raw; f++) {
        if (f->raw) {
            hp_buf_fmt(b, ",%s", f->raw);
            continue;
        }
        char sha[65];
        sha_of(f, sha);
        hp_buf_fmt(b, ",{\"rfilename\":\"%s\",\"size\":%lld,\"lfs\":{\"sha256\":\"%s\",\"size\":%lld}}", f->path, (long long)f->size, sha, (long long)f->size);
    }
    hp_buf_str(b, "]}");
}

static bool serve_file(const ffile *f, const hp_https_req *q, hp_https_res *res, int fault, int status, uint32_t delay, hp_err *e) {
    if (fault == HANG) {
        while (!cancelled(q, e)) hp_sleep_ms(20);
        return false;
    }
    if (fault == DEAD) return hp_fail(e, "network", "Could not reach the test server.");
    if (fault == STATUS) {
        res->status = status;
        return true;
    }
    int64_t from = q->range_from, to = q->range_to;
    if (from < 0 || to < from || to >= f->size) {
        res->status = 416;
        return true;
    }
    res->status = 206;
    res->total_size = fault == OTHER_SIZE ? f->size + 1 : f->size;
    if (fault == IGNORES_RANGE) {
        from = 0;
        to = f->size - 1;
        res->status = 200;
        res->total_size = -1;
    }
    if (fault == OVERLONG) to += 100;
    int64_t end = fault == DROP ? from + (to - from + 1) / 2 : fault == SHORT ? to - 10 : to + 1;
    res->content_length = fault == SHORT || fault == OVERLONG ? -1 : to - from + 1;
    unsigned char b[16384];
    while (from < end) {
        if (cancelled(q, e)) return false;
        size_t n = 0;
        while (n < sizeof b && from < end) {
            b[n] = byte_of(f, from++);
            if (fault == CORRUPT && n == 0) b[n] ^= 1;
            n++;
        }
        hp_lock(&srv.lock);
        srv.served += (int64_t)n;
        hp_unlock(&srv.lock);
        if (!q->on_data(b, n, res, q->ud)) return hp_fail(e, "stopped", "stopped");
        if (delay) hp_sleep_ms(delay);
    }
    return fault == DROP ? hp_fail(e, "network", "The connection was interrupted.") : true;
}

static bool fake_fetch(const hp_https_req *q, hp_https_res *res, hp_err *e) {
    static const char api[] = "https://huggingface.co/api/models/", web[] = "https://huggingface.co/";
    *res = (hp_https_res){.content_length = -1, .total_size = -1};
    if (cancelled(q, e)) return false;
    bool is_api = hp_starts(q->url, api);
    const char *rest = q->url + (is_api ? sizeof api : sizeof web) - 1;
    const frepo *r = NULL;
    hp_lock(&srv.lock);
    if (!hp_starts(q->url, web) || strstr(q->url, "..") || strpbrk(q->url, " \\")) srv.bad_url = true;
    if (q->bearer) srv.saw_token = true;
    for (int i = 0; i < 8; i++) {
        if (srv.repos[i] && hp_starts(rest, srv.repos[i]->name) && strchr("/?", rest[strlen(srv.repos[i]->name)])) r = srv.repos[i];
    }
    int listing_status = srv.listing_status, status = srv.status, fault = OK_;
    uint32_t delay = (uint32_t)hp_atomic_get(&srv.delay_ms);
    if (is_api) {
        srv.listings++;
        if (srv.listing_count && --srv.listing_count == 0) srv.listing_status = 0;
    } else {
        srv.requests++;
        if (srv.fault_count) {
            fault = srv.fault;
            if (srv.fault_count > 0) srv.fault_count--;
        }
        if (++srv.now > srv.most) srv.most = srv.now;
    }
    hp_unlock(&srv.lock);
    bool ok = true;
    if (srv.silent) while (!cancelled(q, e)) hp_sleep_ms(5);
    if (srv.silent) return false;
    if (is_api) {
        res->status = !r ? 401 : listing_status ? listing_status : 200;
        if (res->status == 200) {
            hp_buf b = {0};
            listing_json(r, &b);
            for (size_t i = 0; i < b.n && ok; i += 1000) ok = q->on_data(b.p + i, b.n - i < 1000 ? b.n - i : 1000, res, q->ud);
            hp_buf_free(&b);
        }
        return ok || hp_fail(e, "stopped", "stopped");
    }
    const ffile *f = NULL;
    if (r && r->files) {
        const char *s = rest + strlen(r->name);
        for (const ffile *k = r->files; k->path || k->raw; k++) {
            char want[600];
            if (k->raw) continue;
            hp_snprintf(want, sizeof want, "/resolve/%s/", r->revision);
            for (const char *c = k->path; *c; c++) hp_snprintf(want + strlen(want), sizeof want - strlen(want), strchr(" ()", *c) ? "%%%02X" : "%c", *c);
            if (strcmp(s, want) == 0) f = k;
        }
    }
    if (f) ok = serve_file(f, q, res, fault, status, delay, e);
    else res->status = 404;
    hp_lock(&srv.lock);
    srv.now--;
    hp_unlock(&srv.lock);
    return ok;
}

// ---- helpers --------------------------------------------------------------

static char root[1024];

static const char *new_dir(char out[1100], const char *name) {
    hp_snprintf(out, 1100, "%s/%s", root, name);
    CHECK(hp_mkdirs(out));
    return out;
}

typedef struct tree {
    hp_buf names;
    char   base[2000];
} tree;

static bool tree_entry(const hp_dirent *e, void *ud) {
    tree *t = ud, sub = {0};
    if (!e->is_dir) {
        hp_buf_fmt(&t->names, "%s|", e->name);
        return true;
    }
    hp_snprintf(sub.base, sizeof sub.base, "%s/%s", t->base, e->name);
    hp_buf_fmt(&t->names, "%s/(", e->name);
    hp_list_dir(sub.base, tree_entry, &sub);
    hp_buf_fmt(&t->names, "%s)", hp_buf_cstr(&sub.names));
    hp_buf_free(&sub.names);
    return true;
}

// "owner/(repo/(pack/(file|file|)))"
static void check_tree(int line, const char *dir, const char *want) {
    tree t = {0};
    hp_snprintf(t.base, sizeof t.base, "%s", dir);
    hp_list_dir(dir, tree_entry, &t);
    if (strcmp(hp_buf_cstr(&t.names), want) != 0) fprintf(stderr, "called from line %d\n", line);
    CHECK_STR(hp_buf_cstr(&t.names), want);
    hp_buf_free(&t.names);
}
#define CHECK_TREE(dir, want) check_tree(__LINE__, dir, want)

static hp_json *call_json(hp_hf *h, void (*fn)(hp_hf *, hp_jw *)) {
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    fn(h, &w);
    hp_json *v = hp_json_parse(hp_buf_cstr(&b), b.n, NULL);
    CHECK(v && v->type == HP_JARR);
    hp_buf_free(&b);
    return v;
}

static const hp_json *by_id(const hp_json *list, const char *id) {
    HP_JEACH(x, list) if (!strcmp(hp_jstr(x, "id", ""), id)) return x;
    return NULL;
}

static bool installed(hp_hf *h, const char *id) {
    hp_json *v = call_json(h, hp_hf_models);
    bool yes = by_id(v, id) != NULL;
    hp_json_free(v);
    return yes;
}

typedef struct dl {
    char    state[20], code[40], message[600], file[300];
    int64_t done, total;
} dl;

// The result is valid until the fourth call after this one.
static const dl *get(hp_hf *h, const char *id) {
    static dl ring[4];
    static int turn;
    dl d = {0};
    hp_json *v = call_json(h, hp_hf_downloads);
    const hp_json *x = by_id(v, id);
    hp_strcpy(d.state, sizeof d.state, x ? hp_jstr(x, "state", "?") : "none");
    hp_strcpy(d.code, sizeof d.code, hp_jstr(hp_jget(x, "error"), "code", ""));
    hp_strcpy(d.message, sizeof d.message, hp_jstr(hp_jget(x, "error"), "message", ""));
    hp_strcpy(d.file, sizeof d.file, hp_jstr(x, "file", ""));
    d.done = hp_jint(x, "bytes_done", -1);
    d.total = hp_jint(x, "bytes_total", -1);
    if (x) CHECK(d.done >= 0 && d.done <= d.total);
    hp_json_free(v);
    turn = (turn + 1) % 4;
    ring[turn] = d;
    return &ring[turn];
}

// Waits until the download leaves the list, pauses or fails.
static dl finish(hp_hf *h, const char *id) {
    dl d = {0};
    for (uint64_t end = hp_now_ms() + 60000; hp_now_ms() < end; hp_sleep_ms(3)) {
        d = *get(h, id);
        if (!strcmp(d.state, "none") || !strcmp(d.state, "paused") || !strcmp(d.state, "failed")) return d;
    }
    CHECK(!"finished in time");
    return d;
}

static void wait_done(hp_hf *h, const char *id, int64_t bytes) {
    for (uint64_t end = hp_now_ms() + 20000; hp_now_ms() < end; hp_sleep_ms(2)) if (get(h, id)->done >= bytes) return;
    CHECK(!"progress in time");
}

static void check_install(int line, hp_hf *h, const char *id) {
    hp_err e = {0};
    if (!installed(h, id) && !hp_hf_start(h, id, &e)) fprintf(stderr, "start: %s\n", e.msg);
    dl d = finish(h, id);
    if (strcmp(d.state, "none") != 0) fprintf(stderr, "line %d: %s %s: %s\n", line, d.state, d.code, d.message);
    CHECK(installed(h, id));
}
#define INSTALL(h, id) check_install(__LINE__, h, id)

static void check_failure(int line, hp_hf *h, const char *id, const char *code) {
    CHECK(hp_hf_start(h, id, NULL));
    dl d = finish(h, id);
    if (strcmp(d.code, code) != 0) fprintf(stderr, "line %d: %s\n", line, d.message);
    CHECK_STR(d.state, "failed");
    CHECK_STR(d.code, code);
    CHECK(strlen(d.message) > 20);
}
#define FAILS(h, id, code) check_failure(__LINE__, h, id, code)

static void check_content(int line, const char *dir, const char *rel, const ffile *f) {
    char path[2000], want[65], got[65];
    hp_buf b = {0};
    hp_sha256 s;
    hp_snprintf(path, sizeof path, "%s/%s", dir, rel);
    sha_of(f, want);
    hp_sha256_init(&s);
    CHECK(hp_read_file(path, &b, 100 * MIB, NULL));
    hp_sha256_add(&s, hp_buf_cstr(&b), b.n);
    hp_sha256_hex(&s, got);
    if (strcmp(got, want) != 0) fprintf(stderr, "line %d: wrong content in %s\n", line, rel);
    CHECK_STR(got, want);
    hp_buf_free(&b);
}
#define CONTENT(dir, rel, f) check_content(__LINE__, dir, rel, f)

// All pack names of a listing, separated by spaces, or the error code
static char *packs_of(hp_hf *h, const char *repo) {
    hp_buf b = {0}, names = {0};
    hp_jw w = hp_jw_to(&b);
    hp_err e = {0};
    if (!hp_hf_repo(h, repo, &w, &e)) {
        CHECK(b.n == 0 && strlen(e.msg) > 10);
        return hp_strdup(e.code);
    }
    hp_json *v = hp_json_parse(b.p, b.n, NULL);
    int64_t last = 0;
    HP_JEACH(p, hp_jget(v, "packs")) {
        char id[700];
        hp_snprintf(id, sizeof id, "%s:%s", hp_jstr(v, "repo", ""), hp_jstr(p, "pack", ""));
        CHECK_STR(hp_jstr(p, "id", ""), id);
        CHECK(hp_jint(p, "bytes", 0) >= last);
        last = hp_jint(p, "bytes", 0);
        hp_buf_fmt(&names, "%s%s", names.n ? " " : "", hp_jstr(p, "pack", "?"));
    }
    hp_json_free(v);
    hp_buf_free(&b);
    hp_buf_ch(&names, 0);
    return names.p;
}

static int64_t pack_number(hp_hf *h, const char *repo, const char *pack, const char *key) {
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    int64_t n = -1;
    if (hp_hf_repo(h, repo, &w, NULL)) {
        hp_json *v = hp_json_parse(b.p, b.n, NULL);
        HP_JEACH(p, hp_jget(v, "packs")) if (!strcmp(hp_jstr(p, "pack", ""), pack)) n = hp_jint(p, key, hp_jbool(p, key, false));
        hp_json_free(v);
    }
    hp_buf_free(&b);
    return n;
}

static void check_packs(int line, hp_hf *h, const char *repo, const char *want) {
    char *got = packs_of(h, repo);
    if (strcmp(got, want) != 0) fprintf(stderr, "called from line %d\n", line);
    CHECK_STR(got, want);
    free(got);
}
#define PACKS(h, repo, want) check_packs(__LINE__, h, repo, want)

// ---- test data ------------------------------------------------------------

static const ffile files_a[] = {
    {"Q4/m-Q4-00001-of-00002.gguf", 1000003, 1, NULL, NULL},
    {"Q4/m-Q4-00002-of-00002.gguf", 700000, 2, NULL, NULL},
    {"Q2/m-Q2-00001-of-00002.gguf", 500000, 3, NULL, NULL},
    {"Q2/m-Q2-00002-of-00002.gguf", 700000, 2, NULL, NULL},      // the same table as in Q4
    {"m-tiny.gguf", 40000, 4, NULL, NULL},                       // smaller than one chunk
    {"m-one.gguf", CHUNK, 5, NULL, NULL},                        // exactly one
    {"mmproj-F16.gguf", 1000, 6, NULL, NULL},
    {0}};
static const frepo repo_a = {"acme/m-GGUF", REV_A, false, NULL, files_a};
#define Q4 "acme/m-GGUF:Q4"
#define Q2 "acme/m-GGUF:Q2"
#define DIR_Q4 "acme/m-GGUF/Q4"
#define INSTALLED_Q4 "Q4/(hephaestus.json|m-Q4-00001-of-00002.gguf|m-Q4-00002-of-00002.gguf|)"

static hp_hf *open_at(const char *dir) {
    hp_err e = {0};
    hp_hf *h = hp_hf_open(dir, &e);
    if (!h) fprintf(stderr, "open: %s\n", e.msg);
    CHECK(h != NULL);
    return h;
}

// ---- tests ----------------------------------------------------------------

static void test_ids(void) {
    char dir[1100];
    hp_hf *h = open_at(new_dir(dir, "ids"));
    hp_err e;
    static const char *const bad[] = {
        "", ":", "a/b", "a:b", "a/b:", "/b:c", "a/:c", "a/b/c:d", "../b:c", "a/..:c", "a/b:..", "a/b:.", "./b:c", "a/b:c/d", "a/b:c\\d",
        "a\\b:c", "a/b:c:d", "C:/x:y", "a/b:CON", "a/nul:c", "a/b:NUL.gguf", "a/b:com1", "a/b:Lpt9.x", "Aux/b:c", "a/b:c.", "a./b:c", "a/b :c",
        "a/b:c d", "a/b:\xC3\xA9", "a/b:c\n", "a/b:%2e%2e", "a/b:c?x", "a/b:~1", "a/b:.hidden", "a/b:c\x7F", "//:", "a/b:*"};
    for (size_t i = 0; i < HP_COUNT(bad); i++) {
        char path[100];
        bool (*const fns[])(hp_hf *, const char *, hp_err *) = {hp_hf_start, hp_hf_pause, hp_hf_cancel, hp_hf_delete};
        for (size_t k = 0; k < HP_COUNT(fns); k++) {
            memset(&e, 0, sizeof e);
            CHECK(!fns[k](h, bad[i], &e));
            if (strcmp(e.code, "bad_id") != 0) fprintf(stderr, "id \"%s\"\n", bad[i]);
            CHECK_STR(e.code, "bad_id");
        }
        CHECK(!hp_hf_model_path(h, bad[i], path, sizeof path, &e));
        CHECK_STR(e.code, "bad_id");
    }
    char *huge = hp_alloc(100001);
    memset(huge, 'a', 100000);
    memcpy(huge, "a/b:", 4);
    CHECK(!hp_hf_start(h, huge, &e));
    CHECK_STR(e.code, "bad_id");
    free(huge);
    static const char *const bad_repos[] = {"", "a", "a/", "/a", "a/b/c", "a/../b", "../a", "a/b?x=1", "a/b#c", "https://huggingface.co/a/b", "a/b ", "a/con"};
    for (size_t i = 0; i < HP_COUNT(bad_repos); i++) PACKS(h, bad_repos[i], "bad_repo");
    CHECK_TREE(dir, "");
    // names that only look like devices are fine
    static const char *const good[] = {"a/b:console", "nully/com:com10", "a/b:v1.0_x-y", "a-/b:-", "lpt/con1:aux_"};
    for (size_t i = 0; i < HP_COUNT(good); i++) {
        CHECK(!hp_hf_pause(h, good[i], &e));
        CHECK_STR(e.code, "download_not_found");
        CHECK(!hp_hf_delete(h, good[i], &e));
        CHECK_STR(e.code, "model_not_found");
    }
    CHECK(srv.requests == 0 && srv.listings == 0);
    hp_hf_close(h);
}

static void test_real_listing(void) {
    char dir[1100];
    hp_buf json = {0};
    hp_err e = {0};
    CHECK(hp_read_file("tests/data/hf_qwen4_repo.json", &json, MIB, &e));
    frepo r = {"unsloth/Qwen4-35B-A3B-GGUF", "", false, hp_buf_cstr(&json), NULL};
    srv_reset(&r, NULL);
    hp_hf *h = open_at(new_dir(dir, "real"));
    PACKS(h, r.name, "UD-IQ1_S UD-IQ1_M UD-IQ2_XXS UD-IQ2_XS UD-IQ2_S UD-IQ2_M UD-Q2_K_XL UD-IQ3_XXS UD-IQ3_S UD-Q3_K_XL UD-IQ4_XS UD-IQ4_NL "
                     "UD-Q4_K_S UD-Q4_K_M UD-Q4_K_XL UD-Q5_K_S UD-Q5_K_M UD-Q5_K_XL UD-Q6_K UD-Q6_K_XL Q8_0 UD-Q8_K_XL BF16");
    CHECK(pack_number(h, r.name, "UD-Q4_K_XL", "bytes") == INT64_C(36239364384));
    CHECK(pack_number(h, r.name, "UD-Q4_K_XL", "download_bytes") == INT64_C(36239364384));
    CHECK(pack_number(h, r.name, "UD-Q4_K_XL", "files") == 2 && pack_number(h, r.name, "BF16", "files") == 3);
    CHECK(pack_number(h, r.name, "UD-Q4_K_XL", "installed") == 0);
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    CHECK(hp_hf_repo(h, r.name, &w, &e));
    CHECK(hp_starts(b.p, "{\"repo\":\"unsloth/Qwen4-35B-A3B-GGUF\",\"revision\":\"3260a77d6f04ad2a5b227b1915b6a1d148140fad\",\"license\":\"apache-2.0\",\"gated\":false,\"base_models\":"));
    hp_buf_free(&b);

    // every prefix of the answer, and many damaged ones, must fail or parse cleanly
    unsigned seed = 1;
    char *copy = hp_strndup(json.p, json.n);
    r.json = copy;
    for (int i = 0; i < 300; i++) {
        memcpy(copy, json.p, json.n + 1);
        for (int k = 0; k < 20; k++) {
            seed = seed * 1103515245u + 12345u;
            copy[(seed >> 4) % json.n] = "\"{}[],:0/.-"[(seed >> 24) % 11];
        }
        if (i % 3 == 0) copy[(size_t)i * json.n / 300] = 0;
        free(packs_of(h, r.name));
    }
    free(copy);
    hp_hf_close(h);
    hp_buf_free(&json);
}

#define SHA1 "1111111111111111111111111111111111111111111111111111111111111111"
#define RAW(name, size) {.raw = "{\"rfilename\":\"" name "\",\"lfs\":{\"size\":" size ",\"sha256\":\"" SHA1 "\"}}"}

static void test_hostile_listing(void) {
    char dir[1100], base[1100];
    static const ffile hostile[] = {
        RAW("../evil.gguf", "10"), RAW("../../../evil.gguf", "10"), RAW("..\\\\evil.gguf", "10"), RAW("C:/evil.gguf", "10"), RAW("C:evil.gguf", "10"),
        RAW("/evil.gguf", "10"), RAW("//host/share/evil.gguf", "10"), RAW("a/../../evil.gguf", "10"), RAW("a/./evil.gguf", "10"), RAW("a//evil.gguf", "10"),
        RAW("NUL.gguf", "10"), RAW("con/evil.gguf", "10"), RAW("aux.x.gguf", "10"), RAW("evil.gguf.", "10"), RAW("evil .gguf", "10"), RAW("a:b.gguf", "10"),
        RAW("evil\\u0000.gguf", "10"), RAW("\\u00e9.gguf", "10"), RAW("ev\\nil.gguf", "10"), RAW(".gguf", "10"), RAW("..gguf", "10"), RAW("%2e%2e/evil.gguf", "10"),
        RAW("evil.gguf?x", "10"), RAW("..", "10"), RAW("", "10"), RAW("a/", "10"), RAW("dir/COM1.gguf", "10"),
        // unusable numbers and hashes
        RAW("zero.gguf", "0"), RAW("minus.gguf", "-5"), RAW("huge.gguf", "1e300"), RAW("text.gguf", "\"10\""),
        {.raw = "{\"rfilename\":\"nohash.gguf\",\"size\":10}"},
        {.raw = "{\"rfilename\":\"badhash.gguf\",\"lfs\":{\"size\":10,\"sha256\":\"../../../../1111111111111111111111111111111111111111111111111111\"}}"},
        {.raw = "{\"rfilename\":\"twosizes.gguf\",\"size\":11,\"lfs\":{\"size\":10,\"sha256\":\"" SHA1 "\"}}"},
        {.raw = "{\"rfilename\":7}"}, {.raw = "[]"}, {.raw = "null"}, {.raw = "\"x.gguf\""},
        // shard sets that are not complete, files listed twice
        RAW("p/miss-00001-of-00003.gguf", "10"), RAW("p/miss-00003-of-00003.gguf", "10"),
        RAW("q/twice-00001-of-00002.gguf", "10"), RAW("q/twice-00001-of-00002.gguf", "10"),
        RAW("same.gguf", "10"), RAW("same.gguf", "10"),
        RAW("r/zero-00000-of-00001.gguf", "10"), RAW("s/over-00003-of-00002.gguf", "10"), RAW("t/none-00000-of-00000.gguf", "10"),
        // the only usable ones
        RAW("good.gguf", "10"), RAW("shards/x-00001-of-00001.gguf", "20"), RAW("shorttail-1-of-2.gguf", "30"),
        {0}};
    frepo r = {"acme/m-GGUF", REV_A, false, NULL, hostile};
    srv_reset(&r, NULL);
    new_dir(base, "hostile");
    hp_hf *h = open_at(new_dir(dir, "hostile/models"));
    PACKS(h, r.name, "good shards shorttail-1-of-2");
    CHECK_TREE(base, "models/()");

    // an answer that is not a listing
    static const char *const bad[] = {"", "[]", "{", "null", "{}", "{\"sha\":\"" REV_A "\"}", "{\"sha\":\"" REV_A "\",\"siblings\":{}}",
                                      "{\"sha\":\"../../x\",\"siblings\":[]}", "<html>login</html>"};
    for (size_t i = 0; i < HP_COUNT(bad); i++) {
        r.json = bad[i];
        PACKS(h, r.name, "network");
    }
    r.json = "{\"sha\":\"" REV_A "\",\"siblings\":[]}";
    PACKS(h, r.name, "");
    // a hostile name in the answer is not used
    r.json = "{\"id\":\"../../x\",\"sha\":\"" REV_A "\",\"siblings\":[{\"rfilename\":\"k.gguf\",\"lfs\":{\"size\":10,\"sha256\":\"" SHA1 "\"}}]}";
    PACKS(h, r.name, "k");
    r.json = NULL;
    static const struct { int status; const char *code; } answers[] = {{404, "repo_not_found"}, {401, "repo_not_found"}, {403, "repo_gated"}, {429, "network"}, {500, "network"}};
    for (size_t i = 0; i < HP_COUNT(answers); i++) {
        srv.listing_status = answers[i].status;
        PACKS(h, r.name, answers[i].code);
    }
    hp_hf_close(h);
}

static void test_names(void) {
    char dir[1100];
    static const ffile flat[] = {
        RAW("Llama-3.2-1B-Instruct-Q4_K_M.gguf", "2"), RAW("Llama-3.2-1B-Instruct-IQ3_M.gguf", "1"), RAW("llama-3.2-1b-instruct.Q8_0.gguf", "3"),
        RAW("Llama-3.2-1B-Instruct.gguf", "4"), RAW("other-model.gguf", "5"), RAW("Llama-3.2-1B-Instruct-imatrix.gguf", "6"),
        RAW("Llama-3.2-1B-Instruct-mmproj-f16.gguf", "7"), RAW("MTP-x.gguf", "8"), RAW("dflash-x.gguf", "9"), RAW("a.gguf_file", "9"), {0}};
    static const ffile nested[] = {
        RAW("bert/model-f16.gguf", "1"), RAW("bert/model-f16-big.gguf", "2"), RAW("phi/model-f16.gguf", "3"), RAW("phi/model-q4.gguf", "4"),
        RAW("jina/x.gguf", "5"), RAW("deep/sub/x-00001-of-00002.gguf", "3"), RAW("deep/sub/x-00002-of-00002.gguf", "3"),
        RAW("deep/sub/x-q8-00001-of-00002.gguf", "4"), RAW("deep/sub/x-q8-00002-of-00002.gguf", "4"), RAW("one/Q4/a.gguf", "9"), RAW("two/Q4/b.gguf", "10"), {0}};
    frepo f = {"acme/Llama-3.2-1B-Instruct-GGUF", REV_A, false, NULL, flat}, n = {"acme/models", REV_A, false, NULL, nested};
    srv_reset(&f, &n);
    hp_hf *h = open_at(new_dir(dir, "names"));
    PACKS(h, f.name, "IQ3_M Q4_K_M Q8_0 Llama-3.2-1B-Instruct other-model");
    PACKS(h, n.name, "bert-model-f16 model-f16-big phi-model-f16 model-q4 jina x x-q8 one-Q4-a two-Q4-b");
    hp_hf_close(h);
}

static void test_download(void) {
    char dir[1100], path[2000];
    hp_err e = {0};
    srv_reset(&repo_a, NULL);
    hp_hf *h = open_at(new_dir(dir, "download"));
    PACKS(h, repo_a.name, "tiny one Q2 Q4");
    hp_atomic_set(&srv.delay_ms, 2);        // so that the parts overlap on a slow computer, too
    CHECK(!hp_hf_model_path(h, Q4, path, sizeof path, &e));
    CHECK_STR(e.code, "model_not_found");
    INSTALL(h, Q4);
    CHECK(srv.most > 1 && srv.most <= 4);
    CHECK(srv.served == 1700003);
    CHECK_TREE(dir, "acme/(m-GGUF/(" INSTALLED_Q4 "))");
    CONTENT(dir, DIR_Q4 "/m-Q4-00001-of-00002.gguf", &files_a[0]);
    CONTENT(dir, DIR_Q4 "/m-Q4-00002-of-00002.gguf", &files_a[1]);
    CHECK(hp_hf_model_path(h, Q4, path, sizeof path, &e));
    CHECK(hp_ends(path, "/" DIR_Q4 "/m-Q4-00001-of-00002.gguf") && hp_file_size(path) == 1000003);
    CHECK(!hp_hf_model_path(h, Q4, path, 20, &e));
    CHECK_STR(e.code, "path_too_long");
    CHECK(!hp_hf_start(h, Q4, &e));
    CHECK_STR(e.code, "already_installed");
    CHECK(!hp_hf_start(h, "ACME/M-gguf:q4", &e));      // the same folder on Windows
    CHECK_STR(e.code, "already_installed");
    CHECK(!hp_hf_pause(h, Q4, &e) && !hp_hf_cancel(h, Q4, &e));
    CHECK_STR(e.code, "download_not_found");
    INSTALL(h, "acme/m-GGUF:tiny");
    INSTALL(h, "acme/m-GGUF:one");
    CONTENT(dir, "acme/m-GGUF/tiny/m-tiny.gguf", &files_a[4]);
    CONTENT(dir, "acme/m-GGUF/one/m-one.gguf", &files_a[5]);
    CHECK(pack_number(h, repo_a.name, "Q4", "installed") == 1 && pack_number(h, repo_a.name, "Q4", "download_bytes") == 0);

    hp_json *v = call_json(h, hp_hf_models);
    const hp_json *m = by_id(v, Q4);
    CHECK(v->len == 3);
    CHECK_STR(hp_jstr(m, "repo", ""), "acme/m-GGUF");
    CHECK_STR(hp_jstr(m, "pack", ""), "Q4");
    CHECK_STR(hp_jstr(m, "license", ""), "mit");
    CHECK_STR(hp_jstr(m, "revision", ""), REV_A);
    CHECK(hp_jint(m, "bytes", 0) == 1700003 && hp_jint(m, "files", 0) == 2);
    CHECK(llabs(hp_jint(m, "installed_ms", 0) - hp_unix_ms()) < 60000);
    hp_json_free(v);

    // still there after a restart, without the network
    hp_hf_close(h);
    srv_reset(NULL, NULL);
    h = open_at(dir);
    CHECK(installed(h, Q4) && installed(h, "acme/m-GGUF:tiny"));
    CHECK_STR(get(h, Q4)->state, "none");
    CHECK(hp_hf_delete(h, Q4, &e));
    CHECK(!installed(h, Q4));
    CHECK(!hp_hf_delete(h, Q4, &e));
    CHECK_STR(e.code, "model_not_found");
    CHECK(hp_hf_delete(h, "acme/m-GGUF:tiny", &e) && hp_hf_delete(h, "acme/m-GGUF:one", &e));
    CHECK_TREE(dir, "");
    CHECK(srv.requests == 0 && srv.listings == 0);
    hp_hf_close(h);
}

// Folders deeper than the 260 characters that Windows programs used to be limited to, not only in ASCII.
static void test_long_path(void) {
    char dir[1100], deep[600], path[2000];
    hp_err e = {0};
    static const ffile files[] = {{"m-with-a-rather-long-name-that-makes-the-whole-path-even-longer-than-it-already-was.gguf", 200000, 7, NULL, NULL}, {0}};
    static const frepo r = {"acme/m-GGUF", REV_A, false, NULL, files};
    srv_reset(&r, NULL);
    hp_snprintf(deep, sizeof deep, "long \xC3\xA9/%0120d/%0120d", 1, 2);
    hp_hf *h = open_at(new_dir(dir, deep));
    const char *id = "acme/m-GGUF:with-a-rather-long-name-that-makes-the-whole-path-even-longer-than-it-already-was";
    INSTALL(h, id);
    CHECK(hp_hf_model_path(h, id, path, sizeof path, &e) && strlen(path) > 400 && hp_file_size(path) == 200000);
    hp_hf_close(h);
    h = open_at(dir);
    CHECK(installed(h, id));
    CHECK(hp_hf_delete(h, id, &e));
    CHECK_TREE(dir, "");
    hp_hf_close(h);

    memset(deep, 'x', sizeof deep);
    for (size_t i = 100; i < sizeof deep; i += 100) deep[i] = '/';
    deep[sizeof deep - 1] = 0;
    CHECK(!hp_hf_open(new_dir(dir, deep), &e));
    CHECK_STR(e.code, "models_dir");
}

static void test_pause_resume(void) {
    char dir[1100];
    hp_err e = {0};
    srv_reset(&repo_a, NULL);
    hp_atomic_set(&srv.delay_ms, 5);
    hp_hf *h = open_at(new_dir(dir, "pause"));
    CHECK(hp_hf_start(h, Q4, &e) && hp_hf_start(h, Q4, &e));
    wait_done(h, Q4, 6 * CHUNK);
    dl d = *get(h, Q4);
    CHECK_STR(d.state, "downloading");
    CHECK_STR(d.file, "m-Q4-00001-of-00002.gguf");
    CHECK(d.total == 1700003);
    uint64_t t0 = hp_now_ms();
    CHECK(hp_hf_pause(h, Q4, &e) && hp_hf_pause(h, Q4, &e));
    CHECK(hp_now_ms() - t0 < 1000);
    d = *get(h, Q4);
    CHECK_STR(d.state, "paused");
    CHECK(d.done > 0 && d.done % CHUNK == 0);
    int64_t first = srv_served();
    CHECK(first - d.done <= 4 * CHUNK);
    CHECK(pack_number(h, repo_a.name, "Q4", "download_bytes") == 1700003 - d.done);
    hp_sleep_ms(50);
    CHECK(srv_served() == first);

    // close and open again: listed as paused, continues without a new listing
    CHECK(hp_hf_start(h, Q4, &e));
    wait_done(h, Q4, d.done + 3 * CHUNK);
    t0 = hp_now_ms();
    hp_hf_close(h);
    CHECK(hp_now_ms() - t0 < 1000);
    int listings = srv.listings;
    h = open_at(dir);
    d = *get(h, Q4);
    CHECK_STR(d.state, "paused");
    CHECK(d.done >= 3 * CHUNK && d.total == 1700003);
    CHECK(!installed(h, Q4));
    hp_atomic_set(&srv.delay_ms, 0);
    srv.served = 0;
    INSTALL(h, Q4);
    CHECK(srv.served == 1700003 - d.done && srv.listings == listings);
    CHECK_TREE(dir, "acme/(m-GGUF/(" INSTALLED_Q4 "))");
    CONTENT(dir, DIR_Q4 "/m-Q4-00001-of-00002.gguf", &files_a[0]);
    CONTENT(dir, DIR_Q4 "/m-Q4-00002-of-00002.gguf", &files_a[1]);

    // cancel removes everything, both while running and while paused
    hp_atomic_set(&srv.delay_ms, 5);
    CHECK(hp_hf_start(h, Q2, &e));
    wait_done(h, Q2, CHUNK);
    CHECK(hp_hf_cancel(h, Q2, &e));
    CHECK_STR(get(h, Q2)->state, "none");
    CHECK_TREE(dir, "acme/(m-GGUF/(" INSTALLED_Q4 "))");
    CHECK(!hp_hf_cancel(h, Q2, &e));
    CHECK(hp_hf_start(h, Q2, &e));
    wait_done(h, Q2, CHUNK);
    CHECK(hp_hf_pause(h, Q2, &e) && hp_hf_cancel(h, Q2, &e));
    CHECK_TREE(dir, "acme/(m-GGUF/(" INSTALLED_Q4 "))");
    CONTENT(dir, DIR_Q4 "/m-Q4-00002-of-00002.gguf", &files_a[1]);
    hp_hf_close(h);
}

static void pause_q4(void *h) { CHECK(hp_hf_pause(h, Q4, NULL)); }
static void cancel_q4(void *h) { CHECK(hp_hf_cancel(h, Q4, NULL)); }

// What somebody asks for while a pause is still taking effect counts, because it was asked for later.
static void test_start_during_pause(void) {
    char dir[1100];
    srv_reset(&repo_a, NULL);
    hp_atomic_set(&srv.delay_ms, 40);
    hp_hf *h = open_at(new_dir(dir, "again"));
    CHECK(hp_hf_start(h, Q4, NULL));
    wait_done(h, Q4, CHUNK);
    hp_atomic_set(&slow_stop, 60);
    for (int i = 0; i < 6; i++) {
        hp_atomic_set(&stop_seen, 0);
        hp_thread *t = hp_thread_start(pause_q4, h);
        for (int k = 0; k < 5000 && !hp_atomic_get(&stop_seen); k++) hp_sleep_ms(1);
        CHECK(hp_hf_start(h, Q4, NULL));
        hp_thread_join(t);
        const char *state = get(h, Q4)->state;
        CHECK(!strcmp(state, "starting") || !strcmp(state, "downloading"));
        for (int k = 0; k < 400 && strcmp(get(h, Q4)->state, "downloading") != 0; k++) hp_sleep_ms(5);
        hp_sleep_ms(20);
        CHECK_STR(get(h, Q4)->state, "downloading");
    }
    // starting it while it is being cancelled
    hp_atomic_set(&stop_seen, 0);
    hp_thread *t = hp_thread_start(cancel_q4, h);
    for (int k = 0; k < 5000 && !hp_atomic_get(&stop_seen); k++) hp_sleep_ms(1);
    CHECK(hp_hf_start(h, Q4, NULL));
    hp_thread_join(t);
    hp_atomic_set(&slow_stop, 0);
    // if the start came after the cancel, that is a new download
    if (strcmp(get(h, Q4)->state, "none") != 0) CHECK(hp_hf_cancel(h, Q4, NULL));
    CHECK_STR(get(h, Q4)->state, "none");
    hp_hf_close(h);
    CHECK_TREE(dir, "");
}

static void test_queue(void) {
    char dir[1100];
    srv_reset(&repo_a, NULL);
    hp_atomic_set(&srv.delay_ms, 5);
    hp_hf *h = open_at(new_dir(dir, "queue"));
    CHECK(hp_hf_start(h, Q4, NULL));
    wait_done(h, Q4, CHUNK);
    CHECK(hp_hf_start(h, "acme/m-GGUF:one", NULL) && hp_hf_start(h, "acme/m-GGUF:tiny", NULL) && hp_hf_start(h, Q2, NULL));
    hp_sleep_ms(30);
    CHECK_STR(get(h, "acme/m-GGUF:one")->state, "starting");
    CHECK_STR(get(h, "acme/m-GGUF:tiny")->state, "starting");
    CHECK(hp_hf_pause(h, "acme/m-GGUF:one", NULL) && hp_hf_cancel(h, "acme/m-GGUF:tiny", NULL));
    CHECK_STR(get(h, "acme/m-GGUF:one")->state, "paused");
    CHECK_STR(get(h, Q4)->state, "downloading");
    CHECK(srv.listings == 1);
    // the next one starts by itself
    CHECK(hp_hf_pause(h, Q4, NULL));
    INSTALL(h, Q2);
    CHECK_STR(get(h, "acme/m-GGUF:one")->state, "paused");
    // a waiting one that never ran is known after a restart
    hp_hf_close(h);
    h = open_at(dir);
    CHECK_STR(get(h, "acme/m-GGUF:one")->state, "paused");
    CHECK_STR(get(h, "acme/m-GGUF:tiny")->state, "none");
    INSTALL(h, "acme/m-GGUF:one");
    hp_hf_close(h);
}

static void test_faults(void) {
    char dir[1100], sub[40];
    hp_err e = {0};
    // passing trouble
    static const struct { int fault, count, status; } passing[] = {
        {DROP, 20, 0}, {DEAD, 5, 0}, {IGNORES_RANGE, 3, 0}, {SHORT, 5, 0}, {OVERLONG, 3, 0}, {STATUS, 2, 403}, {STATUS, 6, 503}};
    for (size_t i = 0; i < HP_COUNT(passing); i++) {
        srv_reset(&repo_a, NULL);
        srv.status = passing[i].status;
        srv_fault(passing[i].fault, passing[i].count);
        hp_snprintf(sub, sizeof sub, "faults%d", (int)i);
        hp_hf *h = open_at(new_dir(dir, sub));
        INSTALL(h, Q4);
        CONTENT(dir, DIR_Q4 "/m-Q4-00001-of-00002.gguf", &files_a[0]);
        CHECK_TREE(dir, "acme/(m-GGUF/(" INSTALLED_Q4 "))");
        hp_hf_close(h);
    }

    // permanent trouble leaves something that can be continued
    static const struct { int fault, status; const char *code; } permanent[] = {
        {DEAD, 0, "network"}, {IGNORES_RANGE, 0, "network"}, {OTHER_SIZE, 0, "size_changed"}, {STATUS, 401, "repo_gated"},
        {STATUS, 403, "repo_gated"}, {STATUS, 404, "revision_gone"}, {STATUS, 416, "size_changed"}, {STATUS, 500, "network"}};
    srv_reset(&repo_a, NULL);
    hp_atomic_set(&srv.delay_ms, 3);
    hp_hf *h = open_at(new_dir(dir, "permanent"));
    CHECK(hp_hf_start(h, Q4, &e));
    wait_done(h, Q4, 5 * CHUNK);
    CHECK(hp_hf_pause(h, Q4, &e));
    int64_t done = get(h, Q4)->done;
    CHECK(done > 0);
    for (size_t i = 0; i < HP_COUNT(permanent); i++) {
        srv.status = permanent[i].status;
        srv_fault(permanent[i].fault, -1);
        srv.requests = 0;
        FAILS(h, Q4, permanent[i].code);
        CHECK(srv.requests <= 4 * 8);
        CHECK(get(h, Q4)->done == done);
    }
    dl d = *get(h, Q4);
    CHECK(strstr(d.message, "8 attempts") != NULL);
    CHECK(hp_hf_pause(h, Q4, &e));                 // changes nothing
    CHECK_STR(get(h, Q4)->state, "failed");
    srv_fault(OK_, 0);
    srv.served = 0;
    INSTALL(h, Q4);
    CHECK(srv.served == 1700003 - done);
    CONTENT(dir, DIR_Q4 "/m-Q4-00001-of-00002.gguf", &files_a[0]);

    // an outage: the reason is shown while it is still being tried, and it goes on by itself
    hp_hf_give_up = 1000000;
    CHECK(hp_hf_delete(h, Q4, &e));
    CHECK(hp_hf_start(h, Q4, &e));
    wait_done(h, Q4, 5 * CHUNK);
    CHECK_STR(get(h, Q4)->code, "");
    srv_fault(DEAD, -1);
    for (uint64_t end = hp_now_ms() + 20000; hp_now_ms() < end && !get(h, Q4)->code[0];) hp_sleep_ms(2);
    d = *get(h, Q4);
    CHECK_STR(d.state, "downloading");
    CHECK_STR(d.code, "network");
    CHECK(strstr(d.message, "Could not reach") != NULL);
    srv_fault(OK_, 0);
    INSTALL(h, Q4);
    hp_hf_give_up = 8;

    // no such pack, no such repository
    FAILS(h, "acme/m-GGUF:Q9", "pack_not_found");
    FAILS(h, "acme/none:Q9", "repo_not_found");
    CHECK(hp_hf_cancel(h, "acme/m-GGUF:Q9", &e) && hp_hf_cancel(h, "acme/none:Q9", &e));
    CHECK_TREE(dir, "acme/(m-GGUF/(" INSTALLED_Q4 "))");
    hp_hf_close(h);

    // the listing survives a short outage, but not a long one
    srv.listing_status = 503;
    srv.listing_count = 3;
    h = open_at(new_dir(dir, "listing"));
    INSTALL(h, Q4);
    srv.listing_status = 503;
    srv.listings = 0;
    FAILS(h, Q2, "network");
    CHECK(srv.listings == 4);
    hp_hf_close(h);

    // a request that hangs does not hold up pause or close
    srv_reset(&repo_a, NULL);
    srv_fault(HANG, -1);
    h = open_at(new_dir(dir, "hang"));
    CHECK(hp_hf_start(h, Q4, &e));
    while (strcmp(get(h, Q4)->state, "downloading") != 0) hp_sleep_ms(2);
    uint64_t t0 = hp_now_ms();
    CHECK(hp_hf_pause(h, Q4, &e));
    CHECK(hp_hf_start(h, Q4, &e));
    hp_sleep_ms(30);
    hp_hf_close(h);
    CHECK(hp_now_ms() - t0 < 2000);
}

static void test_hash_mismatch(void) {
    char dir[1100];
    srv_reset(&repo_a, NULL);
    srv_fault(CORRUPT, 1);
    hp_hf *h = open_at(new_dir(dir, "hash"));
    FAILS(h, Q4, "hash_mismatch");
    // only the damaged file is gone
    CHECK_TREE(dir, "acme/(m-GGUF/(Q4/(hephaestus.part.json|m-Q4-00002-of-00002.gguf.part|m-Q4-00002-of-00002.gguf.part.map|)))");
    CHECK(get(h, Q4)->done == 700000);
    CHECK(!installed(h, Q4));
    srv.served = 0;
    INSTALL(h, Q4);
    CHECK(srv.served == 1000003);
    CONTENT(dir, DIR_Q4 "/m-Q4-00001-of-00002.gguf", &files_a[0]);
    hp_hf_close(h);
}

static void test_new_revision(void) {
    char dir[1100];
    static const ffile changed[] = {
        {"Q4/m-Q4-00001-of-00002.gguf", 1000003, 9, NULL, NULL}, {"Q4/m-Q4-00002-of-00002.gguf", 700000, 2, NULL, NULL}, {0}};
    static const frepo repo_b = {"acme/m-GGUF", REV_B, false, NULL, changed};
    srv_reset(&repo_a, NULL);
    hp_atomic_set(&srv.delay_ms, 3);
    hp_hf *h = open_at(new_dir(dir, "revision"));
    CHECK(hp_hf_start(h, Q4, NULL));
    wait_done(h, Q4, 1000003 + 4 * CHUNK);
    CHECK(hp_hf_pause(h, Q4, NULL));
    int64_t kept = get(h, Q4)->done - 1000003;      // of the second file, which stays the same
    CHECK(kept > 0);
    srv_reset(&repo_b, NULL);
    FAILS(h, Q4, "revision_gone");
    INSTALL(h, Q4);
    CHECK(srv.served == 1700003 - kept);
    CONTENT(dir, DIR_Q4 "/m-Q4-00001-of-00002.gguf", &changed[0]);
    CONTENT(dir, DIR_Q4 "/m-Q4-00002-of-00002.gguf", &changed[1]);
    CHECK_TREE(dir, "acme/(m-GGUF/(" INSTALLED_Q4 "))");
    hp_hf_close(h);
}

static bool no_link(const char *a, const char *b) { return false; }

static void test_reuse(void) {
    char dir[1100], a[2000], b[2000];
    hp_err e = {0};
    srv_reset(&repo_a, NULL);
    hp_hf *h = open_at(new_dir(dir, "reuse"));
    INSTALL(h, Q4);
    CHECK(pack_number(h, repo_a.name, "Q2", "bytes") == 1200000);
    CHECK(pack_number(h, repo_a.name, "Q2", "download_bytes") == 500000);
    srv.served = 0;
    INSTALL(h, Q2);
    CHECK(srv.served == 500000);
    CONTENT(dir, "acme/m-GGUF/Q2/m-Q2-00002-of-00002.gguf", &files_a[3]);

    // one physical file: a change through one name shows under the other
    hp_snprintf(a, sizeof a, "%s/acme/m-GGUF/Q2/m-Q2-00002-of-00002.gguf", dir);
    hp_snprintf(b, sizeof b, "%s/%s/m-Q4-00002-of-00002.gguf", dir, DIR_Q4);
    char byte = 0, orig = 0;
    hp_file *f = hp_file_open(a, true, NULL), *g = hp_file_open(b, false, NULL);
    CHECK(hp_file_pread(f, 5, &orig, 1) == 1);
    CHECK(hp_file_pwrite(f, 5, "Z", 1) && hp_file_pread(g, 5, &byte, 1) == 1 && byte == 'Z');
    CHECK(hp_file_pwrite(f, 5, &orig, 1));
    hp_file_close(f);
    hp_file_close(g);

    // deleting one pack leaves the other alone
    CHECK(hp_hf_delete(h, Q4, &e));
    CHECK(installed(h, Q2) && hp_hf_model_path(h, Q2, a, sizeof a, &e));
    CONTENT(dir, "acme/m-GGUF/Q2/m-Q2-00002-of-00002.gguf", &files_a[3]);
    CHECK_TREE(dir, "acme/(m-GGUF/(Q2/(hephaestus.json|m-Q2-00001-of-00002.gguf|m-Q2-00002-of-00002.gguf|)))");
    // a partial download with a shared file can be cancelled as well
    hp_atomic_set(&srv.delay_ms, 3);
    CHECK(hp_hf_start(h, Q4, &e));
    wait_done(h, Q4, 700000 + CHUNK);
    CHECK(hp_hf_cancel(h, Q4, &e));
    CONTENT(dir, "acme/m-GGUF/Q2/m-Q2-00002-of-00002.gguf", &files_a[3]);
    hp_atomic_set(&srv.delay_ms, 0);

    // a drive without hard links
    hp_hf_link = no_link;
    srv.served = 0;
    INSTALL(h, Q4);
    CHECK(srv.served == 1700003);
    hp_hf_link = hp_hardlink;
    CONTENT(dir, DIR_Q4 "/m-Q4-00002-of-00002.gguf", &files_a[1]);

#ifdef _WIN32
    // a file that another program holds: nothing is lost
    FILE *held = fopen(b, "rb");
    CHECK(held && !hp_hf_delete(h, Q4, &e));
    CHECK_STR(e.code, "file_in_use");
    CHECK(installed(h, Q4) && hp_hf_model_path(h, Q4, a, sizeof a, &e));
    if (held) fclose(held);
#endif
    CHECK(hp_hf_delete(h, Q4, &e) && hp_hf_delete(h, Q2, &e));
    CHECK_TREE(dir, "");
    hp_hf_close(h);
}

static int64_t fake_free;
static int64_t get_fake_free(const char *path) { return fake_free; }

static void test_disk_full(void) {
    char dir[1100];
    srv_reset(&repo_a, NULL);
    hp_hf_disk_free = get_fake_free;
    fake_free = INT64_C(2001700002);              // one byte less than needed
    hp_hf *h = open_at(new_dir(dir, "disk"));
    FAILS(h, Q4, "disk_full");
    CHECK(strstr(get(h, Q4)->message, "2.0 GB") != NULL);
    CHECK(srv.requests == 0);
    fake_free++;
    INSTALL(h, Q4);
    fake_free = INT64_C(2000500000);              // enough, because the second file is shared
    INSTALL(h, Q2);
    hp_hf_close(h);

    // a drive without sparse files: the unfinished file has its full size, so its space is not needed again
    char part[1300];
    hp_buf all = {0};
    hp_atomic_set(&srv.delay_ms, 5);
    fake_free = INT64_MAX;
    h = open_at(new_dir(dir, "disk2"));
    CHECK(hp_hf_start(h, Q4, NULL));
    wait_done(h, Q4, CHUNK);
    CHECK(hp_hf_pause(h, Q4, NULL));
    int64_t done = get(h, Q4)->done;
    hp_snprintf(part, sizeof part, "%s/" DIR_Q4 "/m-Q4-00001-of-00002.gguf.part", dir);
    CHECK(done < 1000003 && hp_read_file(part, &all, MIB, NULL) && hp_remove(part) && hp_write_file(part, all.p, all.n, NULL));
    CHECK(hp_file_size(part) == 1000003 && hp_file_allocated(part) >= 1000003);
    hp_buf_free(&all);
    hp_atomic_set(&srv.delay_ms, 0);
    fake_free = INT64_C(2000699999);
    FAILS(h, Q4, "disk_full");
    fake_free++;
    INSTALL(h, Q4);
    hp_hf_disk_free = hp_disk_free;
    hp_hf_close(h);
}

// Another program has a file open for a moment, as virus scanners do. Only Windows then refuses to rename or delete it.
static void hold(void *path) {
    FILE *f = fopen(path, "rb");
    hp_sleep_ms(300);
    if (f) fclose(f);
}

static void test_held(void) {
    char dir[1100], path[1300];
    srv_reset(&repo_a, NULL);
    hp_hf *h = open_at(new_dir(dir, "held"));
    INSTALL(h, Q4);
    hp_snprintf(path, sizeof path, "%s/" DIR_Q4 "/m-Q4-00001-of-00002.gguf", dir);
    hp_thread *t = hp_thread_start(hold, path);
    hp_sleep_ms(50);
    CHECK(hp_hf_delete(h, Q4, NULL));
    hp_thread_join(t);
    CHECK_TREE(dir, "");
    hp_atomic_set(&srv.delay_ms, 5);
    CHECK(hp_hf_start(h, Q4, NULL));
    wait_done(h, Q4, CHUNK);
    CHECK(hp_hf_pause(h, Q4, NULL));
    strcat(path, ".part");
    t = hp_thread_start(hold, path);
    hp_sleep_ms(50);
    CHECK(hp_hf_cancel(h, Q4, NULL));
    hp_thread_join(t);
    CHECK_TREE(dir, "");
    hp_hf_close(h);

    // what a crash left behind while files were being deleted
    hp_snprintf(path, sizeof path, "%s/" DIR_Q4, dir);
    CHECK(hp_mkdirs(path));
    static const char *const left[] = {"m.gguf.deleted", "m.gguf.part.deleted", "hephaestus.json.tmp", "hephaestus.part.json.123-4.tmp",
                                       "m.gguf.part.map.123-45.tmp"};
    for (size_t i = 0; i < HP_COUNT(left); i++) {
        hp_snprintf(path, sizeof path, "%s/" DIR_Q4 "/%s", dir, left[i]);
        CHECK(hp_write_file(path, "x", 1, NULL));
    }
    static const char *const theirs[] = {"notes.gguf", "big.gguf.tmp"};
    for (size_t i = 0; i < HP_COUNT(theirs); i++) {
        hp_snprintf(path, sizeof path, "%s/acme/other/x/%s", dir, theirs[i]);
        CHECK(hp_mkdirs(path) && hp_remove(path) && hp_write_file(path, "x", 1, NULL));
    }
    hp_snprintf(path, sizeof path, "%s/acme/other/empty", dir);
    CHECK(hp_mkdirs(path));
    h = open_at(dir);
    CHECK_TREE(dir, "acme/(other/(empty/()x/(big.gguf.tmp|notes.gguf|)))");      // not ours
    hp_hf_close(h);
}

// Deleting one model to make room for another: the download waits until the space is free.
static char full_while[1300];
static hp_atomic removing;
static int64_t free_afterwards(const char *path) { return hp_is_dir(full_while) ? 0 : INT64_MAX; }
static bool slow_remove(const char *path) {
    hp_atomic_set(&removing, 1);
    hp_sleep_ms(200);
    return hp_remove(path);
}
static void delete_q4(void *h) { CHECK(hp_hf_delete(h, Q4, NULL)); }

static void test_make_room(void) {
    char dir[1100];
    srv_reset(&repo_a, NULL);
    hp_hf *h = open_at(new_dir(dir, "room"));
    INSTALL(h, Q4);
    hp_snprintf(full_while, sizeof full_while, "%s/" DIR_Q4, dir);
    hp_hf_disk_free = free_afterwards;
    hp_hf_remove = slow_remove;
    hp_thread *t = hp_thread_start(delete_q4, h);
    while (!hp_atomic_get(&removing)) hp_sleep_ms(1);
    INSTALL(h, Q2);
    hp_thread_join(t);
    hp_hf_disk_free = hp_disk_free;
    hp_hf_remove = hp_remove;
    CHECK(installed(h, Q2) && !installed(h, Q4));
    hp_hf_close(h);
}

static bool link_dir(const char *target, const char *at) {
#ifdef _WIN32
    char c[4096];
    hp_snprintf(c, sizeof c, "mklink /J \"%s\" \"%s\" >nul", at, target);
    for (char *s = c + 10; *s; s++) if (*s == '/') *s = '\\';
    return system(c) == 0;
#else
    return symlink(target, at) == 0;
#endif
}

static bool unlink_dir(const char *at) {
#ifdef _WIN32
    char c[2048];
    hp_snprintf(c, sizeof c, "rmdir \"%s\"", at);
    for (char *s = c; *s; s++) if (*s == '/') *s = '\\';
    return system(c) == 0;
#else
    return unlink(at) == 0;
#endif
}

// Parts of the models folder can lie on another drive, behind a link. The link must stay, whatever is deleted.
static void test_links(void) {
    char dir[1100], drive[1100], a[2000], b[2000], away[2000];
    srv_reset(&repo_a, NULL);
    hp_hf *h = open_at(new_dir(dir, "links"));
    new_dir(drive, "links-drive");
    CHECK(hp_mkdirs(drive));
    INSTALL(h, Q4);
    hp_hf_close(h);
    hp_snprintf(a, sizeof a, "%s/" DIR_Q4, dir);
    hp_snprintf(b, sizeof b, "%s/Q4", drive);
    hp_snprintf(away, sizeof away, "%s/away", drive);
    CHECK(hp_rename(a, b) && link_dir(b, a));
    h = open_at(dir);
    CHECK(installed(h, Q4));
    hp_hf_close(h);
    // the drive is missing at one start
    CHECK(hp_rename(b, away));
    h = open_at(dir);
    CHECK(!installed(h, Q4));
    hp_hf_close(h);
    CHECK(hp_rename(away, b));
    h = open_at(dir);
    CHECK(installed(h, Q4));
    CHECK(!hp_remove(a));
    CHECK(hp_hf_delete(h, Q4, NULL));
    CHECK(hp_is_dir(a) && hp_is_dir(b));
    CHECK_TREE(drive, "Q4/()");
    INSTALL(h, Q4);                 // goes to the other drive again
    hp_hf_close(h);
    hp_snprintf(b, sizeof b, "%s/Q4/hephaestus.json", drive);
    CHECK(hp_exists(b) && unlink_dir(a) && hp_exists(b));
}

// Ending the program must not wait for a server that does not answer.
static void list_a(void *h) { PACKS(h, repo_a.name, "cancelled"); }

static void test_stop(void) {
    char dir[1100];
    srv_reset(&repo_a, NULL);
    hp_hf *h = open_at(new_dir(dir, "stop"));
    srv.silent = true;
    hp_thread *t = hp_thread_start(list_a, h);
    hp_sleep_ms(50);
    uint64_t t0 = hp_now_ms();
    hp_hf_stop(h);
    hp_thread_join(t);
    CHECK(hp_now_ms() - t0 < 1000);
    srv.silent = false;
    hp_hf_close(h);
}

static void test_damage(void) {
    char dir[1100], path[2000];
    hp_err e = {0};
    srv_reset(&repo_a, NULL);
    hp_hf *h = open_at(new_dir(dir, "damage"));
    INSTALL(h, Q4);
    hp_snprintf(path, sizeof path, "%s/%s/m-Q4-00002-of-00002.gguf", dir, DIR_Q4);
    CHECK(hp_remove(path));
    char first[2000];
    CHECK(!hp_hf_model_path(h, Q4, first, sizeof first, &e));
    CHECK_STR(e.code, "model_damaged");
    CHECK(!installed(h, Q4));
    CHECK_STR(get(h, Q4)->state, "paused");
    srv.served = 0;
    INSTALL(h, Q4);
    CHECK(srv.served == 700000);
    hp_hf_close(h);

    // the same, noticed at the start: a truncated file
    hp_file *f = hp_file_open(path, true, NULL);
    CHECK(hp_file_resize(f, 100));
    hp_file_close(f);
    h = open_at(dir);
    CHECK(!installed(h, Q4));
    CHECK(get(h, Q4)->done == 1000003);
    INSTALL(h, Q4);
    CONTENT(dir, DIR_Q4 "/m-Q4-00002-of-00002.gguf", &files_a[1]);
    hp_hf_close(h);

    // descriptions that were changed by hand are not trusted
    char json[2000];
    hp_snprintf(json, sizeof json, "%s/%s/hephaestus.json", dir, DIR_Q4);
    static const char *const bad[] = {
        "", "{}", "[]", "{\"repo\":\"acme/m-GGUF\",\"pack\":\"Q4\"}", "{\"repo\":\"acme/m-GGUF\",\"pack\":\"Q4\",\"files\":[{}],\"revision\":\"" REV_A "\"}",
        "{\"repo\":\"acme/other\",\"pack\":\"Q4\",\"revision\":\"" REV_A "\",\"files\":[{\"path\":\"Q4/m-Q4-00001-of-00002.gguf\",\"size\":1000003,\"sha256\":\"" SHA1 "\"}]}",
        "{\"repo\":\"acme/m-GGUF\",\"pack\":\"Q4\",\"revision\":\"" REV_A "\",\"files\":[{\"path\":\"../../../x.gguf\",\"size\":10,\"sha256\":\"" SHA1 "\"}]}"};
    for (size_t i = 0; i < HP_COUNT(bad); i++) {
        CHECK(hp_write_file(json, bad[i], strlen(bad[i]), NULL));
        h = open_at(dir);
        CHECK(!installed(h, Q4));
        CHECK_STR(get(h, Q4)->state, "none");
        hp_hf_close(h);
    }
    // finished files without a description are checked instead of fetched again
    h = open_at(dir);
    srv.served = 0;
    INSTALL(h, Q4);
    CHECK(srv.served == 0);
    hp_hf_close(h);
    // but only accepted when their content is right
    f = hp_file_open(path, true, NULL);
    CHECK(hp_file_pwrite(f, 1000, "XXXX", 4));
    hp_file_close(f);
    CHECK(hp_remove(json));
    h = open_at(dir);
    FAILS(h, Q4, "hash_mismatch");
    INSTALL(h, Q4);
    CHECK(srv.served == 700000);
    CONTENT(dir, DIR_Q4 "/m-Q4-00002-of-00002.gguf", &files_a[1]);
    hp_hf_close(h);

    // a map that does not belong to the data
    hp_atomic_set(&srv.delay_ms, 3);
    h = open_at(dir);
    CHECK(hp_hf_start(h, Q2, NULL));
    wait_done(h, Q2, 700000 + 4 * CHUNK);
    hp_hf_close(h);
    hp_snprintf(path, sizeof path, "%s/acme/m-GGUF/Q2/m-Q2-00001-of-00002.gguf.part.map", dir);
    f = hp_file_open(path, true, NULL);
    CHECK(hp_file_pwrite(f, 20, "9", 1));
    hp_file_close(f);
    h = open_at(dir);
    CHECK(get(h, Q2)->done == 700000);
    hp_atomic_set(&srv.delay_ms, 0);
    INSTALL(h, Q2);
    CONTENT(dir, "acme/m-GGUF/Q2/m-Q2-00001-of-00002.gguf", &files_a[2]);
    CONTENT(dir, DIR_Q4 "/m-Q4-00002-of-00002.gguf", &files_a[1]);
    hp_hf_close(h);
}

// ---- image and video AIs --------------------------------------------------
// A set of files from several repositories, each with its own revision. sets[] takes the place of the list in media.c.

#define REV_C "cccccccccccccccccccccccccccccccccccccccc"
#define PIC "acme/pic:Q8"
#define FILM "acme/film:Q8"
#define DIR_PIC "acme/pic/Q8"
#define TREE_PIC "pic/(Q8/(ae.safetensors|hephaestus.json|pic-Q8.gguf|text-Q8.gguf|))"
enum { SIZE_PIC = 600000, SIZE_TEXT = 300000, SIZE_VAE = 200000, SIZE_FILM = 250000, ALL_PIC = SIZE_PIC + SIZE_TEXT + SIZE_VAE };

static const ffile files_pic[] = {{"pic-Q8.gguf", SIZE_PIC, 21, NULL, NULL}, {"pic2-Q8.gguf", SIZE_PIC, 22, NULL, NULL}, {0}},
                   files_text[] = {{"text-Q8.gguf", SIZE_TEXT, 23, NULL, NULL}, {0}},
                   files_parts[] = {{"split_files/vae/ae.safetensors", SIZE_VAE, 24, NULL, NULL}, {"new/ae.safetensors", SIZE_VAE, 25, NULL, NULL}, {0}},
                   files_film[] = {{"film-Q8.gguf", SIZE_FILM, 26, NULL, NULL}, {0}};
static const frepo repo_pic = {"acme/pic", REV_A, false, NULL, files_pic}, repo_text = {"other/text", REV_B, false, NULL, files_text},
                   repo_parts = {"third/parts", REV_C, false, NULL, files_parts}, repo_film = {"acme/film", REV_B, false, NULL, files_film};
static hp_media sets[2];

static hp_media_file media_file(const char *role, const frepo *r, const ffile *f) {
    static char shas[16][65];
    static int n;
    char *sha = shas[n++ % 16];
    sha_of(f, sha);
    return (hp_media_file){role, r->name, r->revision, f->path, f->size, sha};
}

static void use_sets(void) {
    sets[0] = (hp_media){.id = PIC, .kind = HP_IMAGE, .name = "Test Pic", .about = "Makes pictures.", .license = "MIT", .license_url = "https://x/", .terms = "Ask first.",
                         .files = {media_file("a", &repo_pic, &files_pic[0]), media_file("b", &repo_text, &files_text[0]), media_file("c", &repo_parts, &files_parts[0])},
                         .sizes = {{64, 32}, {32, 64}}};
    sets[1] = (hp_media){.id = FILM, .kind = HP_VIDEO, .name = "Test Film", .about = "Makes films.", .license = "MIT", .license_url = "https://x/",
                         .files = {media_file("a", &repo_film, &files_film[0]), media_file("b", &repo_text, &files_text[0])}, .sizes = {{32, 32}}, .fps = 8, .max_seconds = 4};
    hp_media_list = sets;
    hp_media_count = HP_COUNT(sets);
    srv_reset(&repo_pic, &repo_text);
    srv.repos[2] = &repo_parts;
    srv.repos[3] = &repo_film;
    srv.repos[4] = &repo_a;
}

static int64_t media_number(hp_hf *h, const char *id, const char *key) {
    hp_json *v = call_json(h, hp_hf_media);
    const hp_json *m = by_id(v, id);
    int64_t n = hp_jint(m, key, hp_jbool(m, key, false));
    hp_json_free(v);
    return n;
}

// The first installed AI of a kind, "" if there is none.
static const char *first_of(hp_hf *h, hp_kind kind) {
    static char id[100];
    if (!hp_hf_find(h, "", kind, id, sizeof id)) id[0] = 0;
    return id;
}

static void test_media_set(void) {
    char dir[1100], path[2000];
    hp_err e = {0};
    use_sets();
    hp_hf *h = open_at(new_dir(dir, "media"));
    hp_json *v = call_json(h, hp_hf_media);
    const hp_json *m = by_id(v, PIC), *film = by_id(v, FILM);
    CHECK(v->len == 2 && hp_jint(m, "bytes", 0) == ALL_PIC && hp_jint(m, "download_bytes", 0) == ALL_PIC && !hp_jbool(m, "installed", true));
    CHECK_STR(hp_jstr(m, "kind", ""), "image");
    CHECK_STR(hp_jstr(m, "name", ""), "Test Pic");
    CHECK_STR(hp_jstr(m, "about", ""), "Makes pictures.");
    CHECK_STR(hp_jstr(m, "license", ""), "MIT");
    CHECK_STR(hp_jstr(m, "license_url", ""), "https://x/");
    CHECK_STR(hp_jstr(m, "terms", ""), "Ask first.");
    CHECK(hp_jget(m, "sizes") && hp_jget(m, "sizes")->len == 2 && hp_jint(m, "max_seconds", 9) == 0);
    CHECK_STR(hp_jget(m, "sizes") ? hp_jget(m, "sizes")->child->str : "", "64x32");
    CHECK_STR(hp_jstr(film, "kind", ""), "video");
    CHECK(hp_jget(film, "terms")->type == HP_JNULL && hp_jint(film, "max_seconds", 0) == 4);
    hp_json_free(v);

    // Interrupted in the last file, and continued after a restart. The server only knows the addresses with the right
    // repository and revision for each file, and nobody asks it for a list.
    hp_atomic_set(&srv.delay_ms, 5);
    CHECK(hp_hf_start(h, PIC, &e));
    wait_done(h, PIC, SIZE_PIC + SIZE_TEXT + CHUNK);
    CHECK_STR(get(h, PIC)->file, "ae.safetensors");
    CHECK(hp_hf_pause(h, PIC, &e));
    dl d = *get(h, PIC);
    CHECK_STR(d.state, "paused");
    CHECK(d.total == ALL_PIC && d.done > SIZE_PIC + SIZE_TEXT && media_number(h, PIC, "download_bytes") == ALL_PIC - d.done);
    CHECK(!*first_of(h, HP_IMAGE));
    hp_hf_close(h);
    h = open_at(dir);
    CHECK_STR(get(h, PIC)->state, "paused");
    CHECK(get(h, PIC)->done == d.done);
    hp_atomic_set(&srv.delay_ms, 0);
    srv.served = 0;
    INSTALL(h, PIC);
    CHECK(srv.served == ALL_PIC - d.done && srv.listings == 0);
    CHECK_TREE(dir, "acme/(" TREE_PIC ")");
    CONTENT(dir, DIR_PIC "/pic-Q8.gguf", &files_pic[0]);
    CONTENT(dir, DIR_PIC "/text-Q8.gguf", &files_text[0]);
    CONTENT(dir, DIR_PIC "/ae.safetensors", &files_parts[0]);
    CHECK(media_number(h, PIC, "installed") == 1 && media_number(h, PIC, "download_bytes") == 0);
    CHECK(hp_hf_model_path(h, PIC, path, sizeof path, &e) && hp_ends(path, "/" DIR_PIC) && hp_is_dir(path));
    CHECK(!hp_hf_start(h, "Acme/PIC:q8", &e));
    CHECK_STR(e.code, "already_installed");

    // next to a chat model
    INSTALL(h, "acme/m-GGUF:tiny");
    v = call_json(h, hp_hf_models);
    m = by_id(v, PIC);
    CHECK(v->len == 2 && hp_jint(m, "files", 0) == 3 && hp_jint(m, "bytes", 0) == ALL_PIC);
    CHECK_STR(hp_jstr(m, "kind", ""), "image");
    CHECK_STR(hp_jstr(m, "name", ""), "Test Pic");
    CHECK_STR(hp_jstr(m, "license", ""), "MIT");
    CHECK_STR(hp_jstr(m, "revision", ""), REV_A);
    CHECK_STR(hp_jstr(by_id(v, "acme/m-GGUF:tiny"), "kind", ""), "chat");
    CHECK(hp_jget(by_id(v, "acme/m-GGUF:tiny"), "name")->type == HP_JNULL);
    hp_json_free(v);
    CHECK_STR(first_of(h, HP_CHAT), "acme/m-GGUF:tiny");
    CHECK_STR(first_of(h, HP_IMAGE), PIC);
    CHECK_STR(first_of(h, HP_VIDEO), "");
    CHECK(hp_hf_find(h, "ACME/Pic:q8", HP_IMAGE, path, sizeof path));
    CHECK_STR(path, PIC);
    CHECK(!hp_hf_find(h, FILM, HP_VIDEO, path, sizeof path));

    // still there after a restart, without the network
    hp_hf_close(h);
    srv_reset(NULL, NULL);
    h = open_at(dir);
    CHECK_STR(first_of(h, HP_IMAGE), PIC);
    CHECK_STR(get(h, PIC)->state, "none");
    CHECK(hp_hf_delete(h, PIC, &e) && hp_hf_delete(h, "acme/m-GGUF:tiny", &e));
    CHECK_TREE(dir, "");
    CHECK(srv.requests == 0 && srv.listings == 0);
    hp_hf_close(h);
}

static void test_media_shared(void) {
    char dir[1100];
    hp_err e = {0};
    use_sets();
    hp_hf *h = open_at(new_dir(dir, "media-shared"));
    INSTALL(h, PIC);
    CHECK(media_number(h, FILM, "bytes") == SIZE_FILM + SIZE_TEXT && media_number(h, FILM, "download_bytes") == SIZE_FILM);
    srv.served = 0;
    INSTALL(h, FILM);
    CHECK(srv.served == SIZE_FILM);
    CHECK_STR(first_of(h, HP_VIDEO), FILM);
    CHECK(hp_hf_delete(h, PIC, &e));
    CONTENT(dir, "acme/film/Q8/text-Q8.gguf", &files_text[0]);
    CHECK(media_number(h, PIC, "download_bytes") == ALL_PIC - SIZE_TEXT);
    // A damaged shared file may still have the right length. Reinstalling must repair it.
    char damaged[1300];
    hp_snprintf(damaged, sizeof damaged, "%s/acme/film/Q8/text-Q8.gguf", dir);
    hp_file *f = hp_file_open(damaged, true, &e);
    CHECK(f && hp_file_pwrite(f, 0, "broken", 6));
    if (f) hp_file_close(f);
    srv.served = 0;
    INSTALL(h, PIC);
    CHECK(srv.served == ALL_PIC);
    CONTENT(dir, DIR_PIC "/text-Q8.gguf", &files_text[0]);
    CHECK(hp_hf_delete(h, FILM, &e));
    srv.served = 0;
    INSTALL(h, FILM);
    CHECK(srv.served == SIZE_FILM);
    CONTENT(dir, "acme/film/Q8/text-Q8.gguf", &files_text[0]);
    hp_hf_close(h);
    h = open_at(dir);
    CHECK_STR(first_of(h, HP_VIDEO), FILM);
    hp_hf_close(h);
}

static void test_preserve_neighbors(void) {
    char dir[1100], path[1400];
    const char *keep[] = {"mine.safetensors", "other.gguf", "pic-Q8.gguf.backup", "hephaestus.notes", "ae.safetensors.notes",
                          "hephaestus.notes.tmp", "pic-Q8.gguf.part.map.backup.tmp", "hephaestus.json.notes.tmp"};
    use_sets();
    hp_hf *h = open_at(new_dir(dir, "media-neighbors"));
    INSTALL(h, PIC);
    for (size_t i = 0; i < HP_COUNT(keep); i++) {
        hp_snprintf(path, sizeof path, "%s/" DIR_PIC "/%s", dir, keep[i]);
        CHECK(hp_write_file(path, "keep", 4, NULL));
    }
    CHECK(hp_hf_delete(h, PIC, NULL));
    hp_hf_close(h);
    h = open_at(dir);
    hp_atomic_set(&srv.delay_ms, 5);
    CHECK(hp_hf_start(h, PIC, NULL));
    wait_done(h, PIC, CHUNK);
    CHECK(hp_hf_cancel(h, PIC, NULL));
    hp_hf_close(h);
    h = open_at(dir);
    CHECK_STR(first_of(h, HP_IMAGE), "");
    for (size_t i = 0; i < HP_COUNT(keep); i++) {
        hp_snprintf(path, sizeof path, "%s/" DIR_PIC "/%s", dir, keep[i]);
        CHECK(hp_file_size(path) == 4);
    }
    hp_hf_close(h);
}

static bool never_remove(const char *path) { return false; }

static void test_media_trouble(void) {
    char dir[1100], path[1300];
    hp_err e = {0};
    use_sets();
    hp_hf *h = open_at(new_dir(dir, "media-trouble"));
    // one of the files is gone: asking again would not help, a newer list would
    static const frepo moved = {"third/parts", REV_A, false, NULL, files_parts};
    srv.repos[2] = &moved;
    FAILS(h, PIC, "revision_gone");
    CHECK(strstr(get(h, PIC)->message, "ae.safetensors from third/parts. A newer version of Hephaestus may offer a replacement.") != NULL);
    CHECK(get(h, PIC)->done == SIZE_PIC + SIZE_TEXT && srv.listings == 0);
    srv.repos[2] = &repo_parts;
    srv.served = 0;
    INSTALL(h, PIC);
    CHECK(srv.served == SIZE_VAE);

    // deleting is interrupted after the renaming, and the next start finishes it
    hp_hf_remove = never_remove;
    CHECK(hp_hf_delete(h, PIC, &e) && !installed(h, PIC));
    hp_hf_remove = hp_remove;
    CHECK_TREE(dir, "acme/(pic/(Q8/(ae.safetensors.deleted|pic-Q8.gguf.deleted|text-Q8.gguf.deleted|)))");
    hp_hf_close(h);
    h = open_at(dir);
    CHECK_TREE(dir, "");
    // the same for a download, and what a crash can leave behind
    hp_atomic_set(&srv.delay_ms, 5);
    CHECK(hp_hf_start(h, PIC, &e));
    wait_done(h, PIC, SIZE_PIC + SIZE_TEXT + CHUNK);
    hp_hf_remove = never_remove;
    CHECK(hp_hf_cancel(h, PIC, &e));
    hp_hf_remove = hp_remove;
    CHECK_TREE(dir, "acme/(pic/(Q8/(ae.safetensors.part.deleted|pic-Q8.gguf.part.deleted|text-Q8.gguf.part.deleted|)))");
    hp_hf_close(h);
    hp_snprintf(path, sizeof path, "%s/" DIR_PIC "/ae.safetensors.part.map.1f.tmp", dir);
    CHECK(hp_write_file(path, "x", 1, NULL));
    hp_snprintf(path, sizeof path, "%s/" DIR_PIC "/mine.safetensors", dir);
    CHECK(hp_write_file(path, "x", 1, NULL));
    h = open_at(dir);
    CHECK_TREE(dir, "acme/(pic/(Q8/(mine.safetensors|)))");
    hp_hf_close(h);
}

// This version works with other files than the one that installed the set.
static void test_media_outdated(void) {
    char dir[1100], path[2000];
    hp_err e = {0};
    use_sets();
    hp_hf *h = open_at(new_dir(dir, "media-outdated"));
    INSTALL(h, PIC);
    hp_hf_close(h);
    // one file under a new name, one with the same name and new content, one as before
    sets[0].files[0] = media_file("a", &repo_pic, &files_pic[1]);
    sets[0].files[2] = media_file("c", &repo_parts, &files_parts[1]);
    h = open_at(dir);
    CHECK(!installed(h, PIC) && !*first_of(h, HP_IMAGE) && media_number(h, PIC, "installed") == 0);
    CHECK(!hp_hf_model_path(h, PIC, path, sizeof path, &e));
    CHECK_STR(get(h, PIC)->state, "paused");
    CHECK(media_number(h, PIC, "download_bytes") == SIZE_PIC + SIZE_VAE);
    srv.served = 0;
    INSTALL(h, PIC);
    CHECK(srv.served == SIZE_PIC + SIZE_VAE && srv.listings == 0);
    CHECK_TREE(dir, "acme/(pic/(Q8/(ae.safetensors|hephaestus.json|pic2-Q8.gguf|text-Q8.gguf|)))");
    CONTENT(dir, DIR_PIC "/pic2-Q8.gguf", &files_pic[1]);
    CONTENT(dir, DIR_PIC "/ae.safetensors", &files_parts[1]);
    CONTENT(dir, DIR_PIC "/text-Q8.gguf", &files_text[0]);
    hp_hf_close(h);
    // the same in the middle of a download, and once more in the middle of the repair
    use_sets();
    h = open_at(new_dir(dir, "media-outdated2"));
    hp_atomic_set(&srv.delay_ms, 5);
    CHECK(hp_hf_start(h, PIC, &e));
    wait_done(h, PIC, SIZE_PIC + SIZE_TEXT + CHUNK);
    hp_hf_close(h);
    sets[0].files[0] = media_file("a", &repo_pic, &files_pic[1]);
    h = open_at(dir);
    CHECK_STR(get(h, PIC)->state, "paused");
    CHECK(hp_hf_start(h, PIC, &e));
    wait_done(h, PIC, SIZE_TEXT + 6 * CHUNK);
    hp_hf_close(h);
    hp_atomic_set(&srv.delay_ms, 0);
    h = open_at(dir);
    CHECK_STR(get(h, PIC)->state, "paused");
    INSTALL(h, PIC);
    CHECK_TREE(dir, "acme/(pic/(Q8/(ae.safetensors|hephaestus.json|pic2-Q8.gguf|text-Q8.gguf|)))");
    CONTENT(dir, DIR_PIC "/pic2-Q8.gguf", &files_pic[1]);
    CONTENT(dir, DIR_PIC "/ae.safetensors", &files_parts[0]);
    hp_hf_close(h);
}

// Only the sets of this program may contain such files. llama.cpp could not read them, and nobody has tried them.
static void test_no_safetensors_for_chat(void) {
    char dir[1100], path[1300], json[600], sha[65];
    static const ffile mixed[] = {{"model.safetensors", 5000, 31, NULL, NULL}, {"Q4/m-Q4.gguf", 5000, 32, NULL, NULL}, {"Q4/m-Q4.safetensors", 5000, 33, NULL, NULL}, {0}};
    static const frepo r = {"acme/m-GGUF", REV_A, false, NULL, mixed};
    use_sets();
    srv_reset(&r, NULL);
    hp_hf *h = open_at(new_dir(dir, "no-safetensors"));
    PACKS(h, r.name, "Q4");
    CHECK(pack_number(h, r.name, "Q4", "files") == 1);
    INSTALL(h, Q4);
    CHECK_TREE(dir, "acme/(m-GGUF/(Q4/(hephaestus.json|m-Q4.gguf|)))");
    FAILS(h, "acme/m-GGUF:model", "pack_not_found");
    hp_hf_close(h);
    // nor when the description on the disk says so
    hp_snprintf(path, sizeof path, "%s/" DIR_Q4 "/m-Q4.safetensors", dir);
    CHECK(hp_write_file(path, "12345", 5, NULL));
    sha_of(&mixed[2], sha);
    hp_snprintf(json, sizeof json, "{\"repo\":\"acme/m-GGUF\",\"pack\":\"Q4\",\"revision\":\"" REV_A "\",\"files\":[{\"path\":\"m-Q4.safetensors\",\"size\":5,\"sha256\":\"%s\"}]}", sha);
    hp_snprintf(path, sizeof path, "%s/" DIR_Q4 "/hephaestus.json", dir);
    CHECK(hp_write_file(path, json, strlen(json), NULL));
    h = open_at(dir);
    CHECK(!installed(h, Q4) && !*first_of(h, HP_CHAT));
    hp_hf_close(h);
}

// ---- LoRAs ----------------------------------------------------------------

#define LORA_ID "art/styles:lora-Oil-painting--v2-"
static hp_buf klein_head, wide_head, model_head;
enum { SIZE_LORA = 300000 };

// The start of a .safetensors file with layers of FLUX.2 klein.
static void lora_head(hp_buf *b, const char *end, int width) {
    hp_buf j = {0};
    hp_buf_ch(&j, '{');
    for (int i = 0; i < 20; i++) hp_buf_fmt(&j, "%s\"diffusion_model.single_blocks.%d.linear1.%s\":{\"dtype\":\"F16\",\"shape\":[16,%d],\"data_offsets\":[0,1]}", i ? "," : "", i, end, width);
    hp_buf_ch(&j, '}');
    hp_buf_clear(b);
    for (int i = 0; i < 8; i++) hp_buf_ch(b, (char)(j.n >> 8 * i));
    hp_buf_add(b, j.p, j.n);
    hp_buf_free(&j);
}

static hp_json *repo_json(hp_hf *h, const char *name) {
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    CHECK(hp_hf_repo(h, name, &w, NULL));
    hp_json *v = hp_json_parse(hp_buf_cstr(&b), b.n, NULL);
    CHECK(v != NULL);
    hp_buf_free(&b);
    return v;
}

static void test_loras(void) {
    static const ffile files[] = {{"Oil painting (v2).safetensors", SIZE_LORA, 31, NULL, &klein_head}, {"too/wide.safetensors", SIZE_LORA, 32, NULL, &wide_head},
                                  {"model.safetensors", SIZE_LORA, 33, NULL, &model_head}, {"noise.safetensors", SIZE_LORA, 34, NULL, NULL},
                                  {"m-Q4.gguf", 5000, 35, NULL, NULL}, {"../up.safetensors", 5000, 36, NULL, NULL}, {0}};
    static const frepo repo = {"art/styles", REV_A, false, NULL, files};
    const hp_media *klein = hp_media_find("leejet/FLUX.2-klein-4B-GGUF:image-Q8_0"), *other = hp_media_find("leejet/Z-Image-Turbo-GGUF:image-Q8_0");
    char dir[1100], path[1300];
    hp_err e = {0};
    lora_head(&klein_head, "lora_A.weight", 3072);
    lora_head(&wide_head, "lora_A.weight", 4096);
    lora_head(&model_head, "weight", 3072);
    srv_reset(&repo, NULL);
    hp_hf *h = open_at(new_dir(dir, "loras"));
    hp_json *v = repo_json(h, repo.name);
    const hp_json *list = hp_jget(v, "loras"), *x = by_id(list, LORA_ID);
    CHECK(list && list->len == 4 && hp_jget(v, "packs")->len == 1);
    CHECK_STR(hp_jstr(x, "file", ""), "Oil painting (v2).safetensors");
    CHECK(hp_jint(x, "bytes", 0) == SIZE_LORA && !hp_jbool(x, "installed", true) && by_id(list, "art/styles:lora-too-wide"));
    hp_json_free(v);

    // what does not fit is refused after its first bytes
    static const char *const no[][2] = {{"art/styles:lora-too-wide", "lora_unfit"}, {"art/styles:lora-model", "not_a_lora"}, {"art/styles:lora-noise", "not_a_lora"}};
    for (size_t i = 0; i < HP_COUNT(no); i++) {
        srv.served = 0;
        CHECK(hp_hf_start(h, no[i][0], &e));
        dl d = finish(h, no[i][0]);
        CHECK_STR(d.state, "failed");
        CHECK_STR(d.code, no[i][1]);
        CHECK(srv_served() <= 256 * 1024 && !installed(h, no[i][0]));
        CHECK(hp_hf_cancel(h, no[i][0], &e));
        d = finish(h, no[i][0]);
        CHECK_STR(d.state, "none");
    }
    CHECK(hp_hf_start(h, LORA_ID, &e));
    dl d = finish(h, LORA_ID);
    CHECK_STR(d.state, "none");
    CHECK_STR(d.code, "");
    hp_hf_close(h);
    for (int again = 0; again < 2; again++) {        // also after a restart
        h = open_at(dir);
        v = call_json(h, hp_hf_loras);
        x = by_id(v, LORA_ID);
        CHECK(v->len == 1 && x);
        CHECK_STR(hp_jstr(x, "name", ""), "Oil painting (v2)");
        CHECK_STR(hp_jstr(x, "license", ""), "mit");
        const hp_json *fits = hp_jget(x, "fits");
        CHECK(fits && fits->len == 1);
        CHECK_STR(fits && fits->child ? fits->child->str : "", klein->id);
        hp_json_free(v);
        CHECK(!installed(h, LORA_ID));               // it is no model that could be loaded
        char id[300];
        CHECK(!hp_hf_find(h, "", HP_CHAT, id, sizeof id) && !hp_hf_find(h, LORA_ID, HP_CHAT, id, sizeof id) && !hp_hf_model_path(h, LORA_ID, path, sizeof path, NULL));
        CHECK(hp_hf_lora_path(h, LORA_ID, klein, path, sizeof path, &e) && hp_file_size(path) == SIZE_LORA);
        CHECK(!hp_hf_lora_path(h, LORA_ID, other, path, sizeof path, &e));
        CHECK_STR(e.code, "bad_request");
        CHECK(!hp_hf_lora_path(h, "art/styles:lora-none", klein, path, sizeof path, &e));
        CHECK_STR(e.code, "model_not_found");
        if (again) {
            CHECK(hp_hf_delete(h, LORA_ID, &e));
            v = call_json(h, hp_hf_loras);
            CHECK(!v->len);
            hp_json_free(v);
        }
        hp_hf_close(h);
    }
    CHECK_TREE(dir, "");
    CHECK(!srv.bad_url);
    hp_buf_free(&klein_head);
    hp_buf_free(&wide_head);
    hp_buf_free(&model_head);
}

static void test_token(void) {
    char dir[1100];
    frepo gated = repo_a;
    gated.gated = true;
    srv_reset(&gated, NULL);
    hp_hf *h = open_at(new_dir(dir, "token"));
    PACKS(h, repo_a.name, "tiny one Q2 Q4");
    FAILS(h, Q4, "repo_gated");
    CHECK(srv.requests == 0 && !srv.saw_token);
    hp_hf_close(h);
    hp_setenv("HF_TOKEN", "bad\r\nX-Evil: 1");
    h = open_at(dir);
    PACKS(h, repo_a.name, "tiny one Q2 Q4");
    CHECK(!srv.saw_token);
    hp_hf_close(h);
    hp_setenv("HF_TOKEN", " hf_test \n");
    h = open_at(dir);
    INSTALL(h, Q4);
    CHECK(srv.saw_token);
    srv.listing_status = 401;
    PACKS(h, repo_a.name, "repo_gated");
    hp_hf_close(h);
    hp_setenv("HF_TOKEN", "");
}

// ---- a process that is killed ---------------------------------------------

static int crash_child(const char *dir) {
    srv_reset(&repo_a, NULL);
    hp_atomic_set(&srv.delay_ms, 4);
    hp_hf *h = hp_hf_open(dir, NULL);
    if (!h || !hp_hf_start(h, Q4, NULL)) return 1;
    hp_sleep_ms(30000);
    return 0;
}

// Starts this program again and kills it once it has finished more than the given number of chunks.
static void kill_child(const char *self, const char *mode, const char *dir, const char *map, int64_t chunks) {
    const char *argv[] = {self, mode, dir, NULL};
    hp_proc *p = hp_proc_start(argv, NULL, NULL);
    CHECK(p != NULL);
    for (uint64_t end = hp_now_ms() + 15000; p && hp_now_ms() < end; hp_sleep_ms(5)) {
        hp_buf b = {0};
        int64_t bits = 0;
        if (hp_exists(map) && hp_read_file(map, &b, 1000, NULL)) {
            for (size_t i = 128; i < b.n; i++) for (int k = 0; k < 8; k++) bits += b.p[i] >> k & 1;
        }
        hp_buf_free(&b);
        if (bits > chunks) break;
    }
    if (p) hp_proc_kill(p);
    hp_proc_free(p);
}

static void test_crash(const char *self) {
    char dir[1100], map[1300];
    new_dir(dir, "crash");
    srv_reset(&repo_a, NULL);
    hp_snprintf(map, sizeof map, "%s/%s/m-Q4-00001-of-00002.gguf.part.map", dir, DIR_Q4);
    int64_t before = 0;
    for (int round = 0; round < 3; round++) {
        kill_child(self, "--crash", dir, map, before / CHUNK + 1);
        hp_hf *h = open_at(dir);
        dl d = *get(h, Q4);
        CHECK_STR(d.state, "paused");
        CHECK(d.done > before);
        before = d.done;
        hp_hf_close(h);
    }
    hp_hf *h = open_at(dir);
    INSTALL(h, Q4);
    CHECK(srv.served == 1700003 - before);
    CONTENT(dir, DIR_Q4 "/m-Q4-00001-of-00002.gguf", &files_a[0]);
    CONTENT(dir, DIR_Q4 "/m-Q4-00002-of-00002.gguf", &files_a[1]);
    CHECK_TREE(dir, "acme/(m-GGUF/(" INSTALLED_Q4 "))");
    hp_hf_close(h);
}

// ---- many threads ---------------------------------------------------------

typedef struct stress {
    hp_hf    *h;
    unsigned  seed;
    hp_atomic *end;
} stress;

static void stress_thread(void *arg) {
    stress *s = arg;
    static const char *const ids[] = {Q4, Q2, "acme/m-GGUF:tiny", "acme/m-GGUF:one", "acme/m-GGUF:none"};
    char path[2000];
    while (!hp_atomic_get(s->end)) {
        s->seed = s->seed * 1103515245u + 12345u;
        const char *id = ids[(s->seed >> 16) % HP_COUNT(ids)];
        hp_buf b = {0};
        hp_jw w = hp_jw_to(&b);
        switch ((s->seed >> 24) % 12) {
        case 0: case 1: case 2: hp_hf_start(s->h, id, NULL); break;
        case 3: hp_hf_pause(s->h, id, NULL); break;
        case 4: hp_hf_cancel(s->h, id, NULL); break;
        case 5: hp_hf_delete(s->h, id, NULL); break;
        case 6: hp_hf_model_path(s->h, id, path, sizeof path, NULL); break;
        case 7: hp_hf_repo(s->h, repo_a.name, &w, NULL); break;
        case 8: hp_hf_models(s->h, &w); break;
        default: hp_hf_downloads(s->h, &w); hp_sleep_ms(1); break;
        }
        if (b.n) {
            hp_json *v = hp_json_parse(b.p, b.n, NULL);
            if (!v) hp_atomic_set(s->end, 2);
            hp_json_free(v);
        }
        hp_buf_free(&b);
    }
}

static void test_threads(void) {
    char dir[1100];
    srv_reset(&repo_a, NULL);
    hp_atomic_set(&srv.delay_ms, 1);
    hp_log_level(HP_LOG_ERROR);
    hp_hf *h = open_at(new_dir(dir, "threads"));
    stress s[8];
    hp_thread *t[8];
    hp_atomic end = {0};
    for (int i = 0; i < 8; i++) {
        s[i] = (stress){h, (unsigned)i * 7919u + 1, &end};
        t[i] = hp_thread_start(stress_thread, &s[i]);
    }
    hp_sleep_ms(6000);
    CHECK(hp_atomic_get(&end) == 0);
    hp_atomic_set(&end, 1);
    for (int i = 0; i < 8; i++) hp_thread_join(t[i]);
    // whatever is left must still work
    hp_atomic_set(&srv.delay_ms, 0);
    INSTALL(h, Q4);
    INSTALL(h, Q2);
    CONTENT(dir, DIR_Q4 "/m-Q4-00001-of-00002.gguf", &files_a[0]);
    CONTENT(dir, DIR_Q4 "/m-Q4-00002-of-00002.gguf", &files_a[1]);
    CONTENT(dir, "acme/m-GGUF/Q2/m-Q2-00001-of-00002.gguf", &files_a[2]);
    hp_hf_close(h);
    hp_log_level(HP_LOG_WARN);
}

// ---- the real network -----------------------------------------------------

static void test_https_offline(void) {
    static const char *const bad[] = {"", "http://huggingface.co/", "ftp://x", "https://", "https:///x", "https://user@host/", "https://a b/", "https://host:0/",
                                      "https://host:99999/", "https://host:x/", "https://host\\@evil/", "https://h/\r\nX: y", "https://[::1]/", "file:///c:/x", "//host/"};
    hp_err e;
    hp_https_res res;
    for (size_t i = 0; i < HP_COUNT(bad); i++) {
        hp_https_req q = {.url = bad[i], .range_from = -1};
        memset(&e, 0, sizeof e);
        CHECK(!hp_https_get(&q, &res, &e));
        CHECK_STR(e.code, "bad_url");
    }
    hp_https_req q = {.url = "https://localhost/", .bearer = "a\r\nb", .range_from = -1};
    CHECK(!hp_https_get(&q, &res, &e));
    CHECK_STR(e.code, "bad_token");
}

#define LIVE_REPO "ggml-org/models-moved"
#define LIVE_ID LIVE_REPO ":stories15M-q4_0"
enum { LIVE_SIZE = 19077344, LIVE_CHUNK = 512 * 1024 };

static int live_child(const char *dir) {
    hp_hf_chunk = LIVE_CHUNK;
    hp_hf *h = hp_hf_open(dir, NULL);
    if (!h || !hp_hf_start(h, LIVE_ID, NULL)) return 1;
    hp_sleep_ms(60000);
    return 0;
}

static void test_live(const char *self) {
    char dir[1100], path[2000];
    hp_err e = {0};
    hp_hf_fetch = hp_https_get;
    hp_hf_chunk = LIVE_CHUNK;
    hp_hf_retry_ms = 1000;
    hp_hf *h = open_at(new_dir(dir, "live"));
    PACKS(h, "ggml-org/no-such-repository-here", "repo_not_found");
    char *names = packs_of(h, "unsloth/Qwen4-35B-A3B-GGUF");
    printf("live packs: %s\n", names);
    CHECK(strstr(names, "UD-Q4_K_XL") && strstr(names, "BF16") && !strstr(names, "mtp") && !strstr(names, "engram"));
    free(names);
    CHECK(pack_number(h, LIVE_REPO, "stories15M-q4_0", "bytes") == LIVE_SIZE);

    CHECK(hp_hf_start(h, LIVE_ID, &e));
    wait_done(h, LIVE_ID, 2 * MIB);
    uint64_t t0 = hp_now_ms();
    CHECK(hp_hf_pause(h, LIVE_ID, &e));
    dl d = *get(h, LIVE_ID);
    printf("live: paused in %d ms with %lld bytes, state %s\n", (int)(hp_now_ms() - t0), (long long)d.done, d.state);
    CHECK(hp_now_ms() - t0 < 1500);
    hp_hf_close(h);

    CHECK(!strcmp(d.state, "paused") && d.done >= MIB && d.done < LIVE_SIZE / 2);
    hp_snprintf(path, sizeof path, "%s/ggml-org/models-moved/stories15M-q4_0/stories15M-q4_0.gguf.part.map", dir);
    kill_child(self, "--live", dir, path, d.done / LIVE_CHUNK + 2);
    int64_t before = d.done;
    h = open_at(dir);
    d = *get(h, LIVE_ID);
    printf("live: after the crash: %s, %lld bytes\n", d.state, (long long)d.done);
    CHECK(!strcmp(d.state, "paused") && d.done > before && d.done < LIVE_SIZE);
    INSTALL(h, LIVE_ID);
    CHECK(hp_hf_model_path(h, LIVE_ID, path, sizeof path, &e));
    CHECK(hp_file_size(path) == LIVE_SIZE);
    hp_sha256 s;
    char hex[65];
    hp_buf b = {0};
    CHECK(hp_read_file(path, &b, 100 * MIB, &e));
    hp_sha256_init(&s);
    hp_sha256_add(&s, hp_buf_cstr(&b), b.n);
    hp_sha256_hex(&s, hex);
    printf("live: %s, starts with %.4s\n", hex, hp_buf_cstr(&b));
    CHECK(hp_starts(hex, "66967fbece") && hp_starts(hp_buf_cstr(&b), "GGUF"));
    hp_buf_free(&b);
    hp_hf_close(h);
}

int main(int argc, char **argv) {
    char self[1024];
    hp_utf8_args(&argc, &argv);
    hp_exe_path(self, sizeof self);
    hp_setenv("HF_TOKEN", "");
    if (argc == 3 && !strcmp(argv[1], "--live")) return live_child(argv[2]);
    hp_mutex_init(&srv.lock);
    hp_hf_fetch = fake_fetch;
    hp_hf_chunk = CHUNK;
    hp_hf_retry_ms = 5;
    hp_hf_give_up = 8;
    hp_log_level(HP_LOG_ERROR);
    if (argc == 3 && !strcmp(argv[1], "--crash")) return crash_child(argv[2]);

    make_test_dir(root, sizeof root, "hf");
    test_ids();
    test_real_listing();
    test_hostile_listing();
    test_names();
    test_download();
    test_long_path();
    test_pause_resume();
    test_start_during_pause();
    test_queue();
    test_faults();
    test_hash_mismatch();
    test_new_revision();
    test_reuse();
    test_disk_full();
    test_held();
    test_links();
    test_make_room();
    test_stop();
    test_damage();
    test_loras();                // before the next one, which puts its own media AIs in the list
    test_media_set();
    test_media_shared();
    test_preserve_neighbors();
    test_media_trouble();
    test_media_outdated();
    test_no_safetensors_for_chat();
    test_token();
    test_crash(self);
    test_threads();
    test_https_offline();
    CHECK(!srv.bad_url);
    const char *live = getenv("HP_LIVE");
    if (live && *live == '1') test_live(self);
    remove_test_dir();
    return CHECK_DONE();
}
