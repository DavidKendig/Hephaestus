// Tests the supervisor in model.c. This program is also the worker: model.c starts its own executable with --worker.
#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "model.h"

// ---- a worker without a model ---------------------------------------------
// The name of the "model file" decides how loading goes, the "do" field of a call how the call goes.

static hp_atomic cancel_id;
static hp_mutex lock;
static hp_cond wake;
static char *lines[64];
static int n_lines;
static hp_atomic parting;        // what the worker still says when it has been told to go: 1 ready, 2 fatal

static void say(const char *s) {
    hp_stdio_write(s, strlen(s));
}

static void read_lines(void *arg) {
    hp_buf b = {0};
    char c;
    while (hp_stdio_read(&c, 1) > 0) {
        if (c != '\n') {
            hp_buf_ch(&b, c);
            continue;
        }
        hp_json *j = hp_json_parse(hp_buf_cstr(&b), b.n, NULL);
        if (!strcmp(hp_jstr(j, "op", ""), "cancel")) hp_atomic_set(&cancel_id, (long)hp_jint(j, "id", 0));
        else {
            hp_lock(&lock);
            lines[n_lines++ % 64] = hp_strdup(b.p);
            hp_cond_signal(&wake);
            hp_unlock(&lock);
        }
        hp_json_free(j);
        hp_buf_clear(&b);
    }
    // the real one can still be in the last part of loading, or notice while reading the file that nobody wants it any more
    if (hp_atomic_get(&parting) == 1) {
        hp_sleep_ms(200);
        say("{\"ev\":\"ready\",\"info\":{\"ctx\":1}}\n");
        hp_sleep_ms(200);
    } else if (hp_atomic_get(&parting) == 2) say("{\"ev\":\"fatal\",\"code\":\"load_failed\",\"message\":\"Cancelled.\"}\n");
    _Exit(0);
}

static int fake_worker(void) {
    hp_stdio_take();
    hp_mutex_init(&lock);
    hp_cond_init(&wake);
    hp_thread_detach(hp_thread_start(read_lines, NULL));
    for (int at = 0;; at++) {
        hp_lock(&lock);
        while (at == n_lines) hp_cond_wait(&wake, &lock);
        hp_json *j = hp_json_parse(lines[at % 64], strlen(lines[at % 64]), NULL);
        hp_unlock(&lock);
        const char *op = hp_jstr(j, "op", ""), *model = hp_jstr(j, "model", ""), *what = hp_jstr(j, "do", "");
        long id = (long)hp_jint(j, "id", 0);
        char out[256];
        if (!strcmp(op, "load")) {
            say("{\"ev\":\"load\",\"progress\":0.5}\n");
            if (!strcmp(model, "bad") || (!strcmp(model, "maybe") && hp_exists("build/test_model/no-room"))) {
                say("{\"ev\":\"fatal\",\"code\":\"load_failed\",\"message\":\"No good.\"}\n");
                return 1;
            }
            if (!strcmp(model, "crash")) _Exit(77);
            if (hp_starts(model, "late-")) {
                hp_atomic_set(&parting, !strcmp(model, "late-ready") ? 1 : 2);
                hp_sleep_ms(60000);
            }
            hp_sleep_ms(!strcmp(model, "slow") ? 600 : 30);
            hp_buf b = {0};         // tells what it was asked for
            hp_buf_fmt(&b, "{\"ev\":\"ready\",\"info\":{\"ctx\":%d,\"asked\":%s}}\n", (int)hp_jint(j, "ctx", 0), lines[at % 64]);
            say(b.p);
            hp_buf_free(&b);
        } else if (!strcmp(op, "make")) {
            int n = (int)hp_jint(j, "n", 3);
            for (int i = 1; i <= n && hp_atomic_get(&cancel_id) != id; i++) {
                hp_snprintf(out, sizeof out, "{\"ev\":\"step\",\"id\":%ld,\"stage\":\"draw\",\"done\":%d,\"total\":%d}\n", id, i, n);
                say(out);
                if (n > 100) hp_sleep_ms(5);
            }
            hp_snprintf(out, sizeof out, "{\"ev\":\"file\",\"id\":%ld,\"b64\":\"QUJD\"}\n{\"ev\":\"done\",\"id\":%ld,\"finish\":\"stop\",\"stats\":{}}\n", id, id);
            say(out);
        } else if (!strcmp(what, "crash")) {
            hp_snprintf(out, sizeof out, "{\"ev\":\"text\",\"id\":%ld,\"kind\":\"content\",\"text\":\"x\",\"n\":1}\n", id);
            say(out);
            _Exit(3);
        } else {
            int n = (int)hp_jint(j, "n", 3);
            const char *finish = "stop";
            for (int i = 1; i <= n; i++) {
                if (hp_atomic_get(&cancel_id) == id) {
                    finish = "cancelled";
                    break;
                }
                hp_snprintf(out, sizeof out, "{\"ev\":\"text\",\"id\":%ld,\"kind\":\"content\",\"text\":\"%d \",\"n\":%d}\n", id, i, i);
                say(out);
                if (n > 100) hp_sleep_ms(5);
            }
            hp_snprintf(out, sizeof out, "{\"ev\":\"done\",\"id\":%ld,\"finish\":\"%s\",\"stats\":{}}\n", id, finish);
            say(out);
        }
        hp_json_free(j);
    }
}

// ---- tests ----------------------------------------------------------------

static hp_model *m;
static const hp_load_opts opts = {.ctx = 4096, .vram_reserve_mib = 512};

static bool state_is(const char *want) {
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_model_state(m, &w);
    hp_json *j = hp_json_parse(b.p, b.n, NULL);
    bool ok = j && !strcmp(hp_jstr(j, "state", ""), want);
    hp_json_free(j);
    hp_buf_free(&b);
    return ok;
}

static int info_ctx(void) {
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_model_state(m, &w);
    hp_json *j = hp_json_parse(b.p, b.n, NULL);
    int ctx = (int)hp_jint(hp_jget(j, "info"), "ctx", 0);
    hp_json_free(j);
    hp_buf_free(&b);
    return ctx;
}

static bool wait_state(const char *want) {
    for (int i = 0; i < 1000; i++) {
        if (state_is(want)) return true;
        hp_sleep_ms(10);
    }
    fprintf(stderr, "state never became %s\n", want);
    return false;
}

static hp_call *begin_kind(hp_kind kind, const char *request, bool exclusive, hp_err *e) {
    hp_buf b = {0};
    hp_buf_str(&b, request);
    hp_call *c = hp_call_begin(m, kind, NULL, &b, exclusive, e);
    hp_buf_free(&b);
    return c;
}

static hp_call *begin(const char *request, bool exclusive, hp_err *e) {
    return begin_kind(HP_CHAT, request, exclusive, e);
}

// Reads a call to its end. Returns the finish reason or the error code.
static const char *drain(hp_call *c, hp_buf *text) {
    static _Thread_local char result[64];
    hp_err e = {0};
    for (;;) {
        hp_json *ev;
        int position;
        if (!hp_call_next(c, 5000, &ev, &position, &e)) {
            hp_strcpy(result, sizeof result, e.code);
            return result;
        }
        if (!ev) return "timeout";
        if (!strcmp(hp_jstr(ev, "ev", ""), "text")) hp_buf_str(text, hp_jstr(ev, "text", ""));
        if (!strcmp(hp_jstr(ev, "ev", ""), "file")) hp_buf_str(text, hp_jstr(ev, "b64", ""));
        bool done = !strcmp(hp_jstr(ev, "ev", ""), "done");
        hp_strcpy(result, sizeof result, hp_jstr(ev, "finish", ""));
        hp_json_free(ev);
        if (done) return result;
    }
}

static void ask(const char *request, const char *finish, const char *text) {
    hp_err e = {0};
    hp_buf b = {0};
    hp_call *c = begin(request, false, &e);
    CHECK_STR(c ? drain(c, &b) : e.code, finish);
    if (text) CHECK_STR(hp_buf_cstr(&b), text);
    hp_call_end(c);
    hp_buf_free(&b);
}

static void test_loading(void) {
    hp_err e = {0};
    CHECK(state_is("stopped"));
    CHECK(!begin("{\"op\":\"chat\"", false, &e) && !strcmp(e.code, "no_model"));
    hp_model_load(m, "a", "good", &opts);
    CHECK(state_is("loading"));
    CHECK(hp_model_uses(m, "a") && !hp_model_uses(m, "b"));
    ask("{\"op\":\"chat\"", "stop", "1 2 3 ");            // waits for the load
    CHECK(state_is("ready"));
    char id[16];
    CHECK(hp_model_loaded(m, id, sizeof id, NULL) && !strcmp(id, "a"));
    hp_model_load(m, "b", "bad", &opts);
    CHECK(wait_state("failed"));
    CHECK(!hp_model_uses(m, "b"));
    CHECK(!begin("{\"op\":\"chat\"", false, &e) && !strcmp(e.code, "no_model") && strstr(e.msg, "No good."));
    hp_model_load(m, "c", "crash", &opts);
    hp_call *c = begin("{\"op\":\"chat\"", false, &e);     // waits for a load that never succeeds
    hp_buf b = {0};
    CHECK(c != NULL);
    if (c) CHECK_STR(drain(c, &b), "worker_crashed");
    hp_call_end(c);
    hp_buf_free(&b);
    CHECK(wait_state("failed"));
    hp_model_load(m, "a", "good", &opts);
    CHECK(wait_state("ready"));
}

static void test_cancel_and_crash(void) {
    hp_err e = {0};
    hp_json *ev;
    int position;
    hp_call *c = begin("{\"op\":\"chat\",\"n\":100000", false, &e);
    CHECK(hp_call_next(c, 5000, &ev, &position, &e) && ev && position == 0);
    hp_json_free(ev);
    CHECK(state_is("busy"));
    CHECK(!begin("{\"op\":\"bench\"", true, &e) && !strcmp(e.code, "busy"));
    uint64_t t = hp_now_ms();
    hp_call_end(c);
    CHECK(hp_now_ms() - t < 1000);
    ask("{\"op\":\"chat\"", "stop", "1 2 3 ");            // nothing of the cancelled one is left
    ask("{\"op\":\"chat\",\"do\":\"crash\"", "worker_crashed", "x");
    CHECK(wait_state("failed"));
    hp_model_load(m, "a", "good", &opts);
    ask("{\"op\":\"chat\"", "stop", "1 2 3 ");
}

static void one_client(void *arg) {
    hp_atomic *good = arg;
    hp_err e = {0};
    hp_buf b = {0};
    for (int i = 0; i < 40; i++) {
        hp_call *c = begin("{\"op\":\"chat\",\"n\":4", false, &e);
        if (!c) continue;
        hp_buf_clear(&b);
        // every third one is dropped halfway
        if (i % 3 == 2) {
            hp_json *ev;
            int position;
            hp_call_next(c, 3, &ev, &position, &e);
            hp_json_free(ev);
            hp_atomic_add(good, 1);
        } else if (!strcmp(drain(c, &b), "stop") && !strcmp(b.p, "1 2 3 4 ")) hp_atomic_add(good, 1);
        hp_call_end(c);
    }
    hp_buf_free(&b);
}

static void test_queue(void) {
    hp_err e = {0};
    hp_call *q[16];
    hp_json *ev;
    int position;
    for (int i = 0; i < 16; i++) q[i] = begin("{\"op\":\"chat\",\"n\":100000", false, &e);
    CHECK(q[15] != NULL);
    CHECK(!begin("{\"op\":\"chat\"", false, &e) && !strcmp(e.code, "queue_full"));
    CHECK(hp_call_next(q[3], 10, &ev, &position, &e) && !ev && position == 3);
    hp_call_end(q[1]);
    CHECK(hp_call_next(q[3], 10, &ev, &position, &e) && !ev && position == 2);
    // a reload ends the running call, and the waiting ones go to the new model
    CHECK(hp_call_next(q[0], 5000, &ev, &position, &e) && ev);
    hp_json_free(ev);
    hp_model_load(m, "a", "slow", &opts);
    hp_buf b = {0};
    CHECK_STR(drain(q[0], &b), "model_unloaded");
    hp_call_end(q[0]);
    CHECK(hp_call_next(q[2], 5000, &ev, &position, &e) && ev && position == 0);
    hp_json_free(ev);
    for (int i = 2; i < 16; i++) hp_call_end(q[i]);
    hp_buf_free(&b);

    hp_atomic good = {0};
    hp_thread *t[8];
    for (int i = 0; i < 8; i++) t[i] = hp_thread_start(one_client, &good);
    for (int i = 0; i < 8; i++) hp_thread_join(t[i]);
    CHECK(hp_atomic_get(&good) == 320);
}

static bool stays(const char *want, int ms) {
    for (int i = 0; i < ms / 10; i++) {
        if (!state_is(want)) return false;
        hp_sleep_ms(10);
    }
    return true;
}

// Cancelling or replacing a load: what the old worker still says must not be believed.
static void test_parting_words(void) {
    static const char *const files[] = {"late-ready", "late-fatal"};
    for (int i = 0; i < 2; i++) {
        hp_err e = {0};
        hp_model_sample s = {0};
        hp_model_load(m, "late", files[i], &opts);
        for (int k = 0; k < 300 && (hp_model_sample_now(m, &s), !s.pid); k++) hp_sleep_ms(10);
        hp_sleep_ms(100);
        CHECK(state_is("loading"));
        hp_model_unload(m);
        CHECK(stays("stopped", 700));
        CHECK(!begin("{\"op\":\"chat\"", false, &e) && !strcmp(e.code, "no_model"));

        hp_model_load(m, "late", files[i], &opts);
        for (int k = 0; k < 300 && (hp_model_sample_now(m, &s), !s.pid); k++) hp_sleep_ms(10);
        hp_sleep_ms(100);
        hp_model_load(m, "slow", "slow", &opts);
        hp_call *c = begin("{\"op\":\"chat\"", false, &e);
        for (int k = 0; k < 10; k++) {
            hp_model_sample_now(m, &s);         // before the state: loading may end in between
            bool loading = !strcmp(s.phase, "load");
            if (state_is("loading")) CHECK(loading);
            hp_sleep_ms(10);
        }
        while (state_is("loading")) hp_sleep_ms(5);
        CHECK(state_is("ready") || state_is("busy"));
        CHECK(info_ctx() == opts.ctx);          // the old worker says 1
        hp_buf b = {0};
        CHECK_STR(c ? drain(c, &b) : e.code, "stop");
        CHECK_STR(hp_buf_cstr(&b), "1 2 3 ");
        hp_buf_free(&b);
        hp_call_end(c);
        CHECK(hp_model_uses(m, "SLOW"));
    }
}

// Unloaded because nobody used it: the next call loads it again, with the settings of that moment.
static void test_asleep(void) {
    hp_err e = {0};
    hp_model_sample s;
    char id[16];
    hp_load_opts other = opts;
    other.ctx = 8192;
    hp_model_load(m, "m", "maybe", &opts);
    CHECK(wait_state("ready"));
    hp_model_settings(m, &other, 300);
    ask("{\"op\":\"chat\",\"n\":120", "stop", NULL);       // takes longer than that, and is not cut off
    CHECK(state_is("ready"));
    CHECK(wait_state("stopped"));
    CHECK(!hp_model_loaded(m, id, sizeof id, NULL) && hp_model_offered(m, id, sizeof id) && !strcmp(id, "m"));
    for (int i = 0; i < 300 && (hp_model_sample_now(m, &s), s.pid); i++) hp_sleep_ms(10);
    CHECK(s.pid == 0);
    // a try that fails does not end it: the memory may be free again for the next one
    CHECK(hp_write_file("build/test_model/no-room", "", 0, NULL));
    ask("{\"op\":\"chat\"", "load_failed", NULL);
    CHECK(wait_state("failed"));
    ask("{\"op\":\"chat\"", "load_failed", NULL);
    CHECK(hp_remove("build/test_model/no-room"));
    hp_model_settings(m, &other, 0);
    ask("{\"op\":\"chat\"", "stop", "1 2 3 ");
    hp_load_opts now;
    CHECK(hp_model_loaded(m, id, sizeof id, &now) && now.ctx == 8192);
    // unloaded on purpose, or deleted: it stays away
    hp_model_settings(m, &opts, 1);
    CHECK(wait_state("stopped"));
    hp_model_unload(m);
    CHECK(!hp_model_offered(m, id, sizeof id) && !*id);
    CHECK(!begin("{\"op\":\"chat\"", false, &e) && !strcmp(e.code, "no_model"));
    hp_model_settings(m, &opts, 0);
    hp_model_load(m, "m", "maybe", &opts);
    CHECK(wait_state("ready"));
    hp_model_settings(m, &opts, 1);
    CHECK(wait_state("stopped"));
    CHECK(hp_model_forget(m, "M"));
    CHECK(!begin("{\"op\":\"chat\"", false, &e) && !strcmp(e.code, "no_model"));
    hp_model_settings(m, &opts, 0);
    hp_model_load(m, "a", "good", &opts);
    CHECK(!hp_model_forget(m, "a"));
    CHECK(wait_state("ready"));
    CHECK(!hp_model_forget(m, "A"));
}

// ---- image and video AIs --------------------------------------------------

static const hp_media media[] = {
    {.id = "Own/Pictures:Q8", .kind = HP_IMAGE}, {.id = "Own/Others:Q8", .kind = HP_IMAGE}, {.id = "Own/Films:Q8", .kind = HP_VIDEO}};
#define PICTURES "Own/Pictures:Q8"
#define FILMS "Own/Films:Q8"
#define MAKE "{\"op\":\"make\""

// A member of the state as JSON text, or of the info in it. Valid until the next call.
static const char *shown(const char *key, bool in_info) {
    static hp_buf out;
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_model_state(m, &w);
    hp_json *j = hp_json_parse(b.p, b.n, NULL);
    const hp_json *v = hp_jget(in_info ? hp_jget(j, "info") : j, key);
    hp_buf_clear(&out);
    w = hp_jw_to(&out);
    if (v) hp_jw_value(&w, v);
    hp_json_free(j);
    hp_buf_free(&b);
    return hp_buf_cstr(&out);
}

static void refuses(int line, hp_kind kind, const char *code, const char *msg) {
    hp_err e = {0};
    hp_call *c = begin_kind(kind, "{\"op\":\"x\"", false, &e);
    if (c || strcmp(e.code, code) != 0 || strcmp(e.msg, msg) != 0) fprintf(stderr, "called from line %d\n", line);
    CHECK(!c);
    CHECK_STR(e.code, code);
    CHECK_STR(e.msg, msg);
    hp_call_end(c);
}
#define REFUSES(kind, code, msg) refuses(__LINE__, kind, code, msg)

static void make(hp_kind kind) {
    hp_err e = {0};
    hp_buf b = {0};
    hp_call *c = begin_kind(kind, MAKE, false, &e);
    CHECK_STR(c ? drain(c, &b) : e.msg, "stop");
    CHECK_STR(hp_buf_cstr(&b), "QUJD");
    hp_call_end(c);
    hp_buf_free(&b);
}

static void test_kinds(void) {
    hp_err e = {0};
    hp_json *ev = NULL;
    int position;
    hp_model_sample s = {0};
    // each kind gets its own line and engine
    hp_model_load(m, "a", "good", &opts);
    CHECK_STR(shown("kind", false), "\"chat\"");
    CHECK(wait_state("ready"));
    CHECK_STR(shown("asked", true), "{\"op\":\"load\",\"engine\":\"engine\",\"model\":\"good\",\"cache_dir\":\"\",\"ctx\":4096,\"draft_tokens\":0,"
                                    "\"memory\":\"light\",\"vram_reserve_mib\":512,\"threads\":0}");
    REFUSES(HP_IMAGE, "wrong_model", "A chat model is loaded. Load an image AI first.");
    REFUSES(HP_VIDEO, "wrong_model", "A chat model is loaded. Load a video AI first.");
    hp_model_load(m, PICTURES, "slow", &opts);
    CHECK_STR(shown("kind", false), "\"image\"");
    REFUSES(HP_CHAT, "wrong_model", "An image AI is loading. Load a chat model first.");
    make(HP_IMAGE);                                     // waits for the load
    CHECK_STR(shown("model_id", false), "\"" PICTURES "\"");
    CHECK_STR(shown("asked", true), "{\"op\":\"load\",\"kind\":\"image\",\"id\":\"" PICTURES "\",\"engine\":\"engine-media\",\"model\":\"slow\","
                                    "\"memory\":\"light\",\"vram_reserve_mib\":512,\"threads\":0}");
    REFUSES(HP_CHAT, "wrong_model", "An image AI is loaded. Load a chat model first.");
    REFUSES(HP_VIDEO, "wrong_model", "An image AI is loaded. Load a video AI first.");
    CHECK(state_is("ready"));                           // and it stays

    // A different image AI cannot receive a request validated for the first one's sizes,
    // whether it takes over just before enqueue or while the request is waiting.
    hp_buf request = {0};
    hp_buf_str(&request, MAKE);
    hp_call *pending = hp_call_begin(m, HP_IMAGE, PICTURES, &request, false, &e);
    CHECK(pending != NULL);
    hp_model_load(m, "Own/Others:Q8", "good", &opts);
    CHECK(wait_state("ready"));
    CHECK(pending && !hp_call_next(pending, 0, &ev, &position, &e) && !strcmp(e.code, "model_unloaded"));
    hp_call_end(pending);
    CHECK(!hp_call_begin(m, HP_IMAGE, PICTURES, &request, false, &e) && !strcmp(e.code, "model_unloaded"));
    hp_buf_free(&request);
    hp_model_load(m, PICTURES, "good", &opts);
    CHECK(wait_state("ready"));

    // drawing is a phase without a count
    hp_call *c = begin_kind(HP_IMAGE, MAKE ",\"n\":100000", false, &e);
    CHECK(c && hp_call_next(c, 5000, &ev, &position, &e) && ev && position == 0);
    CHECK_STR(hp_jstr(ev, "ev", ""), "step");
    hp_json_free(ev);
    hp_model_sample_now(m, &s);
    CHECK_STR(s.phase, "draw");
    CHECK(s.tokens == 0 && state_is("busy"));
    hp_call_end(c);
    hp_model_sample_now(m, &s);
    CHECK_STR(s.phase, "idle");
    make(HP_IMAGE);

    // only what matters for this kind asks for a reload
    hp_load_opts other = opts;
    other.ctx = 8192;
    other.draft_tokens = 2;
    hp_model_settings(m, &other, 0);
    CHECK_STR(shown("reload_required", false), "false");
    other.threads = 3;
    hp_model_settings(m, &other, 0);
    CHECK_STR(shown("reload_required", false), "true");
    other = opts;
    other.memory = HP_FAST;
    hp_model_settings(m, &other, 0);
    CHECK_STR(shown("reload_required", false), "true");
    hp_model_settings(m, &opts, 0);
    CHECK_STR(shown("reload_required", false), "false");
    hp_model_load(m, FILMS, "good", &opts);
    make(HP_VIDEO);
    CHECK_STR(shown("kind", false), "\"video\"");
    REFUSES(HP_IMAGE, "wrong_model", "A video AI is loaded. Load an image AI first.");
    hp_model_load(m, "a", "good", &opts);
    ask("{\"op\":\"chat\"", "stop", "1 2 3 ");
    other.memory = HP_LIGHT;
    other.ctx = 8192;
    hp_model_settings(m, &other, 0);
    CHECK_STR(shown("reload_required", false), "true");
    hp_model_settings(m, &opts, 0);
    hp_model_unload(m);
    CHECK_STR(shown("kind", false), "null");
    CHECK(wait_state("stopped"));
    REFUSES(HP_CHAT, "no_model", "No chat model is loaded. Load one first.");
    REFUSES(HP_IMAGE, "no_model", "No image AI is loaded. Load one first.");
}

// Calls that wait while another kind takes over will never be answered. Those for the new one will.
static void test_other_kind_takes_over(void) {
    hp_err e = {0};
    hp_json *ev;
    int position;
    hp_buf b = {0};
    hp_model_load(m, "a", "good", &opts);
    CHECK(wait_state("ready"));
    hp_call *running = begin("{\"op\":\"chat\",\"n\":100000", false, &e), *waiting = begin("{\"op\":\"chat\"", false, &e);
    CHECK(hp_call_next(running, 5000, &ev, &position, &e) && ev);
    hp_json_free(ev);
    hp_model_load(m, PICTURES, "slow", &opts);
    hp_call *next = begin_kind(HP_IMAGE, MAKE, false, &e);
    CHECK(next != NULL);
    CHECK_STR(drain(waiting, &b), "wrong_model");
    CHECK(!hp_call_next(waiting, 0, &ev, &position, &e));
    CHECK_STR(e.msg, "An image AI is loading. Load a chat model first.");
    CHECK_STR(drain(running, &b), "model_unloaded");
    hp_call_end(running);
    hp_call_end(waiting);
    hp_buf_clear(&b);
    CHECK_STR(next ? drain(next, &b) : "", "stop");
    CHECK_STR(hp_buf_cstr(&b), "QUJD");
    hp_call_end(next);
    hp_buf_free(&b);
}

// The next call wakes an AI that sleeps, but only one that can answer it.
static void test_asleep_kinds(void) {
    static const struct { const char *id; hp_kind kind, other; const char *text; } both[] = {
        {PICTURES, HP_IMAGE, HP_CHAT, "No chat model is loaded. Load one first."}, {"a", HP_CHAT, HP_IMAGE, "No image AI is loaded. Load one first."}};
    char id[32];
    for (size_t i = 0; i < HP_COUNT(both); i++) {
        hp_model_load(m, both[i].id, "maybe", &opts);
        CHECK(wait_state("ready"));
        hp_model_settings(m, &opts, 1);
        CHECK(wait_state("stopped"));
        hp_model_settings(m, &opts, 0);
        CHECK_STR(shown("asleep", false), "true");
        REFUSES(both[i].other, "no_model", both[i].text);
        REFUSES(HP_VIDEO, "no_model", "No video AI is loaded. Load one first.");
        CHECK(stays("stopped", 100));
        CHECK(hp_model_offered(m, id, sizeof id) && !strcmp(id, both[i].id));
        // the same after a try that failed
        CHECK(hp_write_file("build/test_model/no-room", "", 0, NULL));
        hp_err e = {0};
        hp_buf b = {0};
        hp_call *c = begin_kind(both[i].kind, MAKE, false, &e);
        CHECK_STR(c ? drain(c, &b) : e.msg, "load_failed");
        hp_call_end(c);
        CHECK(wait_state("failed") && hp_remove("build/test_model/no-room"));
        REFUSES(both[i].other, "no_model", both[i].text);
        CHECK(state_is("failed"));
        make(both[i].kind);
        CHECK(state_is("ready"));
        hp_buf_free(&b);
    }
}

static void test_unload(void) {
    hp_err e = {0};
    hp_model_sample s;
    hp_model_sample_now(m, &s);
    hp_proc_sample p;
    int64_t pid = s.pid;
    CHECK(pid > 0 && hp_sample_process(pid, &p));
    hp_call *c = begin("{\"op\":\"chat\",\"n\":100000", false, &e);
    hp_json *ev;
    int position;
    CHECK(hp_call_next(c, 5000, &ev, &position, &e) && ev);
    hp_json_free(ev);
    hp_model_unload(m);
    CHECK(state_is("stopped"));
    hp_buf b = {0};
    CHECK_STR(drain(c, &b), "model_unloaded");
    hp_buf_free(&b);
    hp_call_end(c);
    CHECK(!begin("{\"op\":\"chat\"", false, &e) && !strcmp(e.code, "no_model"));
    for (int i = 0; i < 300 && (hp_model_sample_now(m, &s), s.pid); i++) hp_sleep_ms(10);
    CHECK(s.pid == 0);
    // closing with a call under way
    hp_model_load(m, "a", "good", &opts);
    CHECK(wait_state("ready"));
    c = begin("{\"op\":\"chat\",\"n\":100000", false, &e);
    CHECK(hp_call_next(c, 5000, &ev, &position, &e) && ev);
    hp_json_free(ev);
    hp_model_shutdown(m);
    hp_buf d = {0};
    CHECK_STR(drain(c, &d), "model_unloaded");
    hp_buf_free(&d);
    hp_call_end(c);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--worker")) return fake_worker();
    hp_mkdirs("build/test_model");
    hp_media_list = media;
    hp_media_count = HP_COUNT(media);
    m = hp_model_open(&(hp_model_cfg){"engine", "engine-media", "", "build/test_model/worker.log"});
    hp_model_settings(m, &opts, 0);
    test_loading();
    test_cancel_and_crash();
    test_queue();
    test_parting_words();
    test_asleep();
    test_kinds();
    test_other_kind_takes_over();
    test_asleep_kinds();
    test_unload();
    hp_model_close(m);
    return CHECK_DONE();
}
