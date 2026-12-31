// Tests the server as a whole, over HTTP, with a stand-in for the worker: app.c starts this program again with --worker.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock;
#define close closesocket
#define poll WSAPoll
#else
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock;
#endif
#include <stdlib.h>

#include "app.h"
#include "check.h"
#include "engine_build.h"
#include "test_dir.h"

// ---- the worker -----------------------------------------------------------
// A chat gets as many words as it may have tokens, one every 20 ms. What an image or video AI does depends on the prompt.

static hp_atomic cancel_id;
enum { BIG = 30 << 20 };         // characters of base64 in a large result

typedef struct job {
    long id;
    int words, reading_ms;
} job;

static void say(const char *fmt, ...) {
    hp_buf b = {0};
    va_list ap;
    va_start(ap, fmt);
    hp_buf_vfmt(&b, fmt, ap);
    va_end(ap);
    hp_buf_ch(&b, '\n');
    hp_stdio_write(b.p, b.n);
    hp_buf_free(&b);
}

static void work(void *arg) {
    job *j = arg;
    const char *finish = "stop";
    int n = 0;
    for (int t = 0; t < j->reading_ms; t += 100) {
        say("{\"ev\":\"prompt\",\"id\":%ld,\"done\":%d,\"total\":%d}", j->id, t, j->reading_ms);
        hp_sleep_ms(100);
        if (hp_atomic_get(&cancel_id) == j->id) j->reading_ms = j->words = 0;
    }
    say("{\"ev\":\"text\",\"id\":%ld,\"kind\":\"reasoning\",\"text\":\"Hm\",\"n\":1}", j->id);
    while (n < j->words) {
        if (hp_atomic_get(&cancel_id) == j->id) {
            finish = "cancelled";
            break;
        }
        say("{\"ev\":\"text\",\"id\":%ld,\"kind\":\"content\",\"text\":\"w%d \",\"n\":%d}", j->id, n + 1, n + 2);
        n++;
        hp_sleep_ms(20);
    }
    say("{\"ev\":\"done\",\"id\":%ld,\"finish\":\"%s\",\"stats\":{\"read_tokens\":5,\"made_tokens\":%d,\"gen_tok_s\":50}}", j->id, finish, n + 1);
    free(j);
}

static char big_at(int64_t i) {
    return "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"[(i * 7 + i / 1000) & 63];
}

static bool step(long id, const char *stage, int done, int total, uint32_t ms) {
    say("{\"ev\":\"step\",\"id\":%ld,\"stage\":\"%s\",\"done\":%d,\"total\":%d}", id, stage, done, total);
    hp_sleep_ms(ms);
    return hp_atomic_get(&cancel_id) != id;
}

static void make(void *arg) {
    hp_json *j = arg;
    long id = (long)hp_jint(j, "id", 0);
    int frames = (int)hp_jint(j, "frames", -1);
    const char *prompt = hp_jstr(j, "prompt", ""), *b64 = "QUJD";
    hp_buf big = {0};
    int tells = 3 + 100 * (hp_jget(j, "image") != NULL);         // a third one: 10 for each LoRA, and a strength of 0.5
    HP_JEACH(l, hp_jget(j, "loras")) tells += (hp_exists(hp_jstr(l, "path", "")) ? 10 : 0) + (hp_jnum(l, "strength", 0) == 0.5);
    bool go = step(id, "read", 0, 0, 5);
    if (!strcmp(prompt, "quiet")) for (int i = 0; i < 60 && go; i++, go = hp_atomic_get(&cancel_id) != id) hp_sleep_ms(100);
    int steps = !strcmp(prompt, "slow") ? 200 : 3;
    for (int i = 1; i <= steps && go; i++) go = step(id, "draw", i, steps, steps > 3 ? 50 : 5);
    if (go && !strcmp(prompt, "crash")) _Exit(3);
    if (go && !strcmp(prompt, "fail")) {
        say("{\"ev\":\"error\",\"id\":%ld,\"code\":\"engine_failed\",\"message\":\"Out of video memory.\"}", id);
        hp_json_free(j);
        return;
    }
    go = go && step(id, "decode", 0, 0, 5) && step(id, "pack", 0, 0, 0);
    if (!strcmp(prompt, "broken")) b64 = "QU\\\",\\\"x\\\":\\\"JD";
    if (go && !strcmp(prompt, "big")) {
        hp_buf_reserve(&big, BIG);
        for (int64_t i = 0; i < BIG; i++) big.p[i] = big_at(i);
        big.p[BIG] = 0;
        b64 = big.p;
    }
    if (go && strcmp(prompt, "nothing") != 0) {
        say("{\"ev\":\"file\",\"id\":%ld,\"type\":\"%s\",\"width\":%d,\"height\":%d,\"frames\":%d,\"fps\":16,\"b64\":\"%s\"}", id,
            frames ? "video/webm" : "image/png", (int)hp_jint(j, "width", 0), (int)hp_jint(j, "height", 0), frames, b64);
    }
    hp_buf_free(&big);
    // the times tell what was asked for
    say("{\"ev\":\"done\",\"id\":%ld,\"finish\":\"%s\",\"stats\":{\"seed\":%lld,\"read_ms\":%d,\"draw_ms\":%d,\"decode_ms\":%d,\"total_ms\":9}}",
        id, go ? "stop" : "cancelled", (long long)hp_jint(j, "seed", -1), frames, (int)strlen(prompt), tells);
    hp_json_free(j);
}

static int fake_worker(void) {
    hp_stdio_take();
    hp_buf b = {0};
    for (char c; hp_stdio_read(&c, 1) > 0;) {
        if (c != '\n') {
            hp_buf_ch(&b, c);
            continue;
        }
        hp_json *j = hp_json_parse(b.p, b.n, NULL);
        const char *op = hp_jstr(j, "op", "");
        if (!strcmp(op, "load")) {
            hp_sleep_ms(150);
            if (hp_jget(j, "kind")) say("{\"ev\":\"ready\",\"info\":{\"description\":\"%s\",\"threads\":3}}", hp_jstr(j, "model", ""));
            else say("{\"ev\":\"ready\",\"info\":{\"ctx\":%d,\"draft_tokens\":2,\"threads\":3}}", (int)hp_jint(j, "ctx", 0));
        } else if (!strcmp(op, "make")) {
            hp_thread_detach(hp_thread_start(make, j));
            j = NULL;
        } else if (!strcmp(op, "cancel")) hp_atomic_set(&cancel_id, (long)hp_jint(j, "id", 0));
        else {
            job *w = hp_alloc(sizeof *w);
            w->id = (long)hp_jint(j, "id", 0);
            w->words = (int)hp_jint(j, "max_tokens", 3);
            w->reading_ms = hp_jint(j, "seed", 0) == 7 ? 6000 : 0;
            hp_thread_detach(hp_thread_start(work, w));
        }
        hp_json_free(j);
        hp_buf_clear(&b);
    }
    _Exit(0);
}

// ---- a client -------------------------------------------------------------

static int port;
static char root[1024];
static hp_app *app;
static hp_http *http;

static sock request(const char *method, const char *path, const char *body) {
    sock s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    hp_buf b = {0};
    hp_buf_fmt(&b, "%s %s HTTP/1.1\r\nHost: localhost:%d\r\nConnection: close\r\n", method, path, port);
    if (body) hp_buf_fmt(&b, "Content-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s", strlen(body), body);
    else hp_buf_str(&b, "\r\n");
    CHECK(connect(s, (struct sockaddr *)&a, sizeof a) == 0 && send(s, b.p, (int)b.n, 0) == (int)b.n);
    hp_buf_free(&b);
    return s;
}

static int status;       // of the last answer
static hp_buf answer;    // its body

static const char *receive(sock s) {
    char b[8192];
    hp_buf_clear(&answer);
    for (int n; (n = (int)recv(s, b, sizeof b, 0)) > 0;) hp_buf_add(&answer, b, (size_t)n);
    close(s);
    status = 0;
    sscanf(hp_buf_cstr(&answer), "HTTP/1.1 %d", &status);
    const char *body = strstr(hp_buf_cstr(&answer), "\r\n\r\n");
    return body ? body + 4 : "";
}

static const char *get(const char *path) { return receive(request("GET", path, NULL)); }
static const char *post(const char *path, const char *body) { return receive(request("POST", path, body)); }

// The error code of a refused request, "" for one that worked.
static const char *refused(const char *path, const char *body) {
    static char code[40];
    const char *text = post(path, body);
    hp_json *j = hp_json_parse(text, strlen(text), NULL);
    hp_strcpy(code, sizeof code, hp_jstr(hp_jget(j, "error"), "code", ""));
    CHECK(j && (status == 200) == !code[0]);
    hp_json_free(j);
    return code;
}

static hp_json *state(void) {
    const char *text = get("/api/state");
    hp_json *j = hp_json_parse(text, strlen(text), NULL);
    CHECK(j && status == 200);
    return j;
}

static bool wait_state(const char *want) {
    for (int i = 0; i < 500; i++) {
        hp_json *j = state();
        bool ok = !strcmp(hp_jstr(hp_jget(j, "worker"), "state", ""), want);
        hp_json_free(j);
        if (ok) return true;
        hp_sleep_ms(10);
    }
    return false;
}

static void file(const char *name, const char *text) {
    char path[1300];
    hp_snprintf(path, sizeof path, "%s/%s", root, name);
    CHECK(hp_write_file(path, text, strlen(text), NULL));
}

static bool config_has(const char *text) {
    char path[1300];
    hp_buf b = {0};
    hp_snprintf(path, sizeof path, "%s/data/config.json", root);
    bool ok = hp_read_file(path, &b, 1 << 20, NULL) && strstr(hp_buf_cstr(&b), text);
    hp_buf_free(&b);
    return ok;
}

static void add_model(const char *pack) {
    char path[1300], text[600];
    hp_snprintf(path, sizeof path, "%s/data/models/Own/Fake-GGUF/%s", root, pack);
    CHECK(hp_mkdirs(path));
    hp_snprintf(path, sizeof path, "data/models/Own/Fake-GGUF/%s/m-%s.gguf", pack, pack);
    file(path, "12345");
    hp_snprintf(text, sizeof text, "{\"repo\":\"Own/Fake-GGUF\",\"pack\":\"%s\",\"revision\":\"%040d\",\"installed_ms\":1,\"files\":"
                "[{\"path\":\"m-%s.gguf\",\"size\":5,\"sha256\":\"%064d\"}]}", pack, 1, pack, 2);
    hp_snprintf(path, sizeof path, "data/models/Own/Fake-GGUF/%s/hephaestus.json", pack);
    file(path, text);
}

// ---- the image and video AIs of these tests

#define REV "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
#define SHA "1111111111111111111111111111111111111111111111111111111111111111"
#define FILES {{"vae_path", "Own/Parts", REV, "some/folder/part.safetensors", 5, SHA}}
#define PICTURES "Own/Pictures:Q8"
#define SMALL "Own/Small-Pictures:Q8"
#define FILMS "Own/Films:Q8"
static const hp_media media[] = {
    {.id = PICTURES, .kind = HP_IMAGE, .name = "Test Pictures", .files = FILES, .sizes = {{1024, 1024}, {1280, 720}}},
    {.id = SMALL, .kind = HP_IMAGE, .name = "Small Pictures", .files = FILES, .sizes = {{512, 512}}, .edits = true, .blocks = {{"layers", 2}}, .width = 8},
    {.id = FILMS, .kind = HP_VIDEO, .name = "Test Films", .files = FILES, .sizes = {{832, 480}, {480, 832}}, .fps = 16, .max_seconds = 5},
};

static void add_media(const char *repo) {
    char path[1300], text[600];
    hp_snprintf(path, sizeof path, "%s/data/models/Own/%s/Q8", root, repo);
    CHECK(hp_mkdirs(path));
    hp_snprintf(path, sizeof path, "data/models/Own/%s/Q8/part.safetensors", repo);
    file(path, "12345");
    hp_snprintf(text, sizeof text, "{\"repo\":\"Own/%s\",\"pack\":\"Q8\",\"revision\":\"" REV "\",\"installed_ms\":1,\"files\":[{\"repo\":\"Own/Parts\","
                "\"revision\":\"" REV "\",\"path\":\"some/folder/part.safetensors\",\"size\":5,\"sha256\":\"" SHA "\"}]}", repo);
    hp_snprintf(path, sizeof path, "data/models/Own/%s/Q8/hephaestus.json", repo);
    file(path, text);
}

static void start(void) {
    hp_err e = {0};
    app = hp_app_open(&(hp_app_cfg){.root = root}, &e);
    if (app) http = hp_http_start(&(hp_http_cfg){.max_body = 1 << 20, .max_conns = 32, .handler = hp_app_handle, .ud = app}, &e);
    if (!app || !http) {
        fprintf(stderr, "%s\n", e.msg);
        exit(1);
    }
    port = hp_http_port(http);
}

static void stop(void) {
    hp_app_shutdown(app);
    hp_http_stop(http);
    hp_app_close(app);
}

// ---- tests ----------------------------------------------------------------

static void test_load(void) {
    CHECK_STR(refused("/api/model/load", "{}"), "no_model");
    CHECK_STR(refused("/api/model/load", "{\"model_id\":\"Own/Fake-GGUF:Q4\"}"), "model_not_found");
    stop();
    add_model("Q2");
    add_model("Q4");
    start();
    CHECK_STR(refused("/api/model/load", "{}"), "engine_missing");
    CHECK(status == 409 && wait_state("stopped"));
    char path[1200];
    CHECK(hp_snprintf(path, sizeof path, "%s/engine", root) && hp_mkdirs(path));
    file("engine/hephaestus-engine.json", "{\"build\":\"" HP_ENGINE_BUILD "\"}");
    file("engine/" HP_DL_PREFIX "ggml-base" HP_DL_EXT, "stub");
    file("engine/" HP_DL_PREFIX "ggml" HP_DL_EXT, "stub");
    file("engine/" HP_DL_PREFIX "llama" HP_DL_EXT, "stub");
    CHECK_STR(refused("/api/bench", "{}"), "no_model");
    // nothing was used before: the first one
    CHECK_STR(refused("/api/model/load", "{}"), "");
    CHECK_STR(refused("/api/bench", "{}"), "no_model");
    CHECK(wait_state("ready"));
    // whatever the spelling, it is the same model
    CHECK_STR(refused("/api/model/load", "{\"model_id\":\"own/fake-gguf:q4\"}"), "");
    CHECK(wait_state("ready"));
    hp_json *j = state();
    CHECK_STR(hp_jstr(hp_jget(j, "worker"), "model_id", ""), "Own/Fake-GGUF:Q4");
    hp_json_free(j);
    CHECK_STR(refused("/api/model/delete", "{\"model_id\":\"OWN/fake-gguf:Q4\"}"), "model_in_use");
    // empty is the same as not given: the one used last, not the first one
    CHECK_STR(refused("/api/model/load", "{\"model_id\":\"\"}"), "");
    CHECK(wait_state("ready"));
    j = state();
    CHECK_STR(hp_jstr(hp_jget(j, "worker"), "model_id", ""), "Own/Fake-GGUF:Q4");
    hp_json_free(j);
    CHECK_STR(refused("/api/model/unload", "{}"), "");
    CHECK(wait_state("stopped"));
    CHECK_STR(refused("/api/model/delete", "{\"model_id\":\"OWN/fake-gguf:Q4\"}"), "");
    // the one used last is gone: another one
    CHECK_STR(refused("/api/model/load", "{}"), "");
    CHECK(wait_state("ready"));
    CHECK(strstr(get("/v1/models"), "Own/Fake-GGUF:Q2") != NULL);
}

#define ASK(more) "{\"messages\":[{\"role\":\"user\",\"content\":\"Hi\"}]" more "}"

static void test_chat(void) {
    // no tools: a request that brings some is refused, and one that says it has none is a normal one
    CHECK_STR(refused("/v1/chat/completions", ASK(",\"tools\":[{\"type\":\"function\",\"function\":{\"name\":\"run\"}}]")), "tools_not_allowed");
    CHECK_STR(refused("/v1/chat/completions", ASK(",\"functions\":[{\"name\":\"run\"}]")), "tools_not_allowed");
    CHECK_STR(refused("/v1/chat/completions", ASK(",\"tool_choice\":\"required\"")), "tools_not_allowed");
    CHECK_STR(refused("/v1/chat/completions", ASK(",\"web_search_options\":{}")), "tools_not_allowed");
    CHECK_STR(refused("/v1/chat/completions", "{\"messages\":[{\"role\":\"tool\",\"content\":\"x\"}]}"), "tools_not_allowed");
    CHECK_STR(refused("/v1/chat/completions", "{\"messages\":[{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"id\":\"1\"}]}]}"), "tools_not_allowed");
    CHECK_STR(refused("/v1/chat/completions", "{\"messages\":[{\"role\":\"assistant\",\"content\":\"\",\"function_call\":{\"name\":\"run\"}}]}"), "tools_not_allowed");
    CHECK_STR(refused("/v1/chat/completions", "{\"messages\":[{\"role\":\"user\",\"content\":\"Hi\"},{\"role\":\"assistant\",\"content\":\"Hello\","
                                               "\"function_call\":null,\"tool_calls\":null},{\"role\":\"user\",\"content\":\"More\"}],\"max_tokens\":1}"), "");
    CHECK_STR(refused("/v1/chat/completions", ASK(",\"tools\":[],\"tool_choice\":\"none\",\"max_tokens\":1")), "");
    const char *t = post("/v1/chat/completions", ASK(",\"max_tokens\":16"));
    hp_json *j = hp_json_parse(t, strlen(t), NULL);
    const hp_json *c = hp_jget(j, "choices");
    CHECK(status == 200 && c && c->len == 1);
    CHECK_STR(hp_jstr(c ? c->child : NULL, "finish_reason", ""), "stop");
    CHECK_STR(hp_jstr(hp_jget(c ? c->child : NULL, "message"), "reasoning_content", ""), "Hm");
    CHECK(hp_starts(hp_jstr(hp_jget(c ? c->child : NULL, "message"), "content", ""), "w1 w2 w3 "));
    CHECK(hp_jint(hp_jget(j, "usage"), "completion_tokens", 0) == 17 && hp_jint(hp_jget(j, "usage"), "total_tokens", 0) == 22);
    hp_json_free(j);

    // null is the same as not given
    t = post("/v1/chat/completions", ASK(",\"max_tokens\":16,\"max_completion_tokens\":null"));
    j = hp_json_parse(t, strlen(t), NULL);
    CHECK(status == 200 && hp_jint(hp_jget(j, "usage"), "completion_tokens", 0) == 17);
    hp_json_free(j);

    // Streamed. Usual clients look at choices[0] of every chunk, so there must be one unless they asked for more.
    for (int usage = 0; usage < 2; usage++) {
        char *copy = hp_strdup(post("/v1/chat/completions", usage ? ASK(",\"max_tokens\":16,\"stream\":true,\"stream_options\":{\"include_usage\":true}")
                                                                  : ASK(",\"max_tokens\":16,\"stream\":true")));
        int chunks = 0, empty = 0, with_usage = 0, ends = 0;
        bool last = false;
        for (char *s = copy, *next; s; s = next) {
            if ((next = strstr(s, "\n\n")) != NULL) {
                *next = 0;
                next += 2;
            }
            if (!hp_starts(s, "data: ")) continue;
            last = !strcmp(s + 6, "[DONE]");
            if (last) continue;
            j = hp_json_parse(s + 6, strlen(s + 6), NULL);
            c = hp_jget(j, "choices");
            chunks++;
            empty += c && !c->len;
            with_usage += hp_jget(j, "usage") != NULL;
            ends += c && c->len && !strcmp(hp_jstr(c->child, "finish_reason", ""), "stop");
            hp_json_free(j);
        }
        CHECK(last && chunks == 18 + usage && empty == usage && ends == 1 && with_usage == 1);
        free(copy);
    }
}

// The model must be free again soon after a client has left, however it asked.
static void test_leaving(void) {
    static const char *const asked[] = {ASK(",\"max_tokens\":1000"), ASK(",\"max_tokens\":1000,\"stream\":true"),
                                        ASK(",\"max_tokens\":16,\"seed\":7"), ASK(",\"max_tokens\":16,\"seed\":7,\"stream\":true")};     // reads for 6 s
    for (size_t i = 0; i < HP_COUNT(asked); i++) {
        sock s = request("POST", "/v1/chat/completions", asked[i]);
        CHECK(wait_state("busy"));
        hp_sleep_ms(200);
        close(s);
        uint64_t t = hp_now_ms();
        CHECK(wait_state("ready") && hp_now_ms() - t < 1500);
    }
}

// A sign of life while a long text is read, also for clients that do not ask for the progress.
static void test_keep_alive(void) {
    const char *t = post("/v1/chat/completions", ASK(",\"max_tokens\":16,\"seed\":7,\"stream\":true"));
    CHECK(status == 200 && hp_starts(t, ":\n\ndata: "));
}

// ---- images and videos

#define IMAGES "/v1/images/generations"
#define VIDEOS "/v1/videos/generations"

static bool model_is(const char *id) {
    hp_json *j = state();
    bool ok = !strcmp(hp_jstr(hp_jget(j, "worker"), "model_id", ""), id);
    if (!ok) fprintf(stderr, "the model is %s\n", hp_jstr(hp_jget(j, "worker"), "model_id", "none"));
    hp_json_free(j);
    return ok;
}

static const hp_json *with_id(const hp_json *list, const char *id) {
    HP_JEACH(x, list) if (!strcmp(hp_jstr(x, "id", ""), id)) return x;
    return NULL;
}

static bool load(const char *body, const char *id) {
    CHECK_STR(refused("/api/model/load", body), "");
    return wait_state("ready") && model_is(id);
}

static void test_media_state(void) {
    CHECK_STR(refused("/api/mode", "{\"mode\":\"image\"}"), "");
    CHECK_STR(refused("/api/model/load", "{}"), "no_model");
    CHECK(strstr(answer.p, "No image AI is installed. Download one first.") != NULL);
    CHECK_STR(refused("/api/mode", "{\"mode\":\"video\"}"), "");
    CHECK_STR(refused("/api/model/load", "{}"), "no_model");
    CHECK(strstr(answer.p, "No video AI is installed. Download one first.") != NULL);
    CHECK_STR(refused("/api/mode/settings", "{\"mode\":\"image\",\"max_tokens\":100}"), "bad_setting");
    CHECK_STR(refused("/api/mode/settings", "{\"mode\":\"music\",\"max_tokens\":100}"), "mode_not_available");
    CHECK_STR(refused("/api/mode", "{\"mode\":\"music\"}"), "mode_not_available");
    hp_json *j = state();
    const hp_json *modes = hp_jget(j, "modes"), *image = with_id(modes, "image"), *music = with_id(modes, "music"), *engine = hp_jget(j, "media_engine");
    CHECK_STR(hp_jstr(with_id(modes, "code"), "kind", ""), "chat");
    CHECK_STR(hp_jstr(image, "kind", ""), "image");
    CHECK(hp_jbool(image, "available", false) && hp_jget(image, "note")->type == HP_JNULL && !hp_jget(image, "effort") && !hp_jget(image, "max_tokens"));
    CHECK_STR(hp_jstr(with_id(modes, "video"), "kind", ""), "video");
    CHECK(music && hp_jget(music, "kind")->type == HP_JNULL && !hp_jbool(music, "available", true));
    CHECK(!hp_jbool(engine, "ok", true) && hp_ends(hp_jstr(engine, "dir", ""), "/engine-media"));
    CHECK_STR(hp_jstr(engine, "name", ""), "stable-diffusion.cpp " HP_MEDIA_ENGINE_BUILD);
#ifdef _WIN32
    CHECK(strstr(hp_jstr(engine, "error", ""), "scripts\\get-engine.cmd -Media") != NULL);
#elif defined(__APPLE__)
    CHECK(strstr(hp_jstr(engine, "error", ""), "macOS") != NULL);
#else
    CHECK(strstr(hp_jstr(engine, "error", ""), "scripts/get-engine.sh media") != NULL);
#endif
    CHECK(hp_jbool(hp_jget(j, "engine"), "ok", false));
    CHECK(hp_jget(image, "default_model_id") && hp_jget(image, "default_model_id")->type == HP_JNULL);
    CHECK(hp_jget(j, "media")->len == 3 && !hp_jbool(with_id(hp_jget(j, "media"), PICTURES), "installed", true));
    hp_json_free(j);

    // A broken installation must not evict the active model or update the last used AI.
    stop();
    add_media("Pictures");
    start();
    CHECK(load("{\"model_id\":\"Own/Fake-GGUF:Q2\"}", "Own/Fake-GGUF:Q2"));
    CHECK_STR(refused("/api/model/load", "{\"model_id\":\"" PICTURES "\"}"), "engine_missing");
    CHECK(status == 409 && model_is("Own/Fake-GGUF:Q2"));
    char path[1200];
    hp_snprintf(path, sizeof path, "%s/engine-media", root);
    CHECK(hp_mkdirs(path));
    file("engine-media/hephaestus-engine.json", "{\"build\":\"master-1-1234567\"}");
    j = state();
    CHECK(strstr(hp_jstr(hp_jget(j, "media_engine"), "error", ""), "another version") != NULL);
    hp_json_free(j);
    CHECK_STR(refused("/api/model/load", "{\"model_id\":\"" PICTURES "\"}"), "engine_mismatch");
    CHECK(status == 409 && model_is("Own/Fake-GGUF:Q2"));
    file("engine-media/hephaestus-engine.json", "{\"build\":\"" HP_MEDIA_ENGINE_BUILD "\"}");
    CHECK_STR(refused("/api/model/load", "{\"model_id\":\"" PICTURES "\"}"), "engine_missing");
    CHECK(status == 409 && model_is("Own/Fake-GGUF:Q2") && config_has("\"last_image\":null"));
    CHECK_STR(refused("/v1/chat/completions", ASK(",\"max_tokens\":1")), "");
    file("engine-media/" HP_DL_PREFIX "ggml-base" HP_DL_EXT, "stub");
    file("engine-media/" HP_DL_PREFIX "ggml" HP_DL_EXT, "stub");
    file("engine-media/" HP_DL_PREFIX "stable-diffusion" HP_DL_EXT, "stub");
    j = state();
    CHECK(hp_jbool(hp_jget(j, "media_engine"), "ok", false) && hp_jget(hp_jget(j, "media_engine"), "error")->type == HP_JNULL);
    CHECK(hp_jbool(hp_jget(j, "engine"), "ok", false));
    hp_json_free(j);
}

// One AI is loaded at a time, and the last one used is remembered for each kind.
static void test_media_load(void) {
    stop();
    add_media("Small-Pictures");
    add_media("Films");
    start();
    hp_json *j = state();
    const hp_json *films = with_id(hp_jget(j, "models"), FILMS), *offer = with_id(hp_jget(j, "media"), FILMS);
    CHECK_STR(hp_jstr(j, "mode", ""), "video");                      // also from the file
    CHECK_STR(hp_jstr(with_id(hp_jget(j, "modes"), "image"), "default_model_id", ""), PICTURES);
    CHECK_STR(hp_jstr(films, "kind", ""), "video");
    CHECK_STR(hp_jstr(films, "name", ""), "Test Films");
    CHECK_STR(hp_jstr(with_id(hp_jget(j, "models"), "Own/Fake-GGUF:Q2"), "kind", ""), "chat");
    CHECK(hp_jbool(offer, "installed", false) && hp_jint(offer, "max_seconds", 0) == 5 && hp_jint(offer, "download_bytes", 9) == 0);
    CHECK_STR(hp_jget(offer, "sizes")->child->str, "832x480");
    hp_json_free(j);

    CHECK(load("{}", FILMS));
    j = state();
    CHECK_STR(hp_jstr(hp_jget(j, "worker"), "kind", ""), "video");
    CHECK(hp_ends(hp_jstr(hp_jget(hp_jget(j, "worker"), "info"), "description", ""), "/data/models/Own/Films/Q8"));       // its folder, not a file
    hp_json_free(j);
    CHECK_STR(refused("/api/model/delete", "{\"model_id\":\"" FILMS "\"}"), "model_in_use");
    CHECK_STR(refused("/api/mode", "{\"mode\":\"image\"}"), "");
    CHECK(model_is(FILMS));                                          // choosing a mode loads nothing
    CHECK(load("{}", PICTURES));                                    // the first image AI
    CHECK(load("{\"model_id\":\"own/small-pictures:q8\"}", SMALL));
    CHECK(load("{\"model_id\":\"Own/Fake-GGUF:Q2\"}", "Own/Fake-GGUF:Q2"));
    j = state();
    CHECK_STR(hp_jstr(with_id(hp_jget(j, "modes"), "image"), "default_model_id", ""), SMALL);
    hp_json_free(j);
    CHECK(load("{}", SMALL));                                       // the last one of the active kind
    CHECK(config_has("\"last_model\":\"Own/Fake-GGUF:Q2\",\"last_image\":\"" SMALL "\",\"last_video\":\"" FILMS "\""));
    CHECK(!config_has("\"id\":\"image\""));                         // nothing to remember about these modes
    stop();
    start();
    CHECK(load("{}", SMALL));
    CHECK_STR(refused("/api/mode", "{\"mode\":\"video\"}"), "");
    CHECK(load("{}", FILMS));
    CHECK_STR(refused("/api/mode", "{\"mode\":\"code\"}"), "");
    CHECK(load("{}", "Own/Fake-GGUF:Q2"));
}

static hp_json *made(const char *path, const char *body) {
    const char *t = post(path, body);
    hp_json *j = hp_json_parse(t, strlen(t), NULL);
    CHECK(status == 200 && j && hp_starts(t, "{\"created\":"));
    return j;
}

static void test_wrong_kind(void) {
    CHECK(load("{\"model_id\":\"Own/Fake-GGUF:Q2\"}", "Own/Fake-GGUF:Q2"));
    // the active mode is not what answers a chat, the loaded model is
    CHECK_STR(refused("/api/mode", "{\"mode\":\"image\"}"), "");
    CHECK_STR(refused("/v1/chat/completions", ASK(",\"max_tokens\":1")), "");
    CHECK_STR(refused("/v1/chat/completions", ASK(",\"max_tokens\":1,\"mode\":\"code\"")), "");
    CHECK_STR(refused("/v1/chat/completions", ASK(",\"max_tokens\":1,\"mode\":\"image\"")), "bad_request");
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"x\"}"), "wrong_model");
    CHECK(status == 409 && strstr(answer.p, "A chat model is loaded. Load an image AI first.") != NULL);
    CHECK_STR(refused(VIDEOS, "{\"prompt\":\"x\",\"size\":\"1x1\",\"seconds\":99}"), "wrong_model");
    CHECK(load("{\"model_id\":\"" PICTURES "\"}", PICTURES));
    CHECK_STR(refused("/v1/chat/completions", ASK("")), "wrong_model");
    CHECK(status == 409);
    CHECK_STR(refused("/v1/chat/completions", ASK(",\"stream\":true")), "wrong_model");
    CHECK_STR(refused("/api/bench", "{}"), "wrong_model");
    CHECK_STR(refused(VIDEOS, "{\"prompt\":\"x\"}"), "wrong_model");
    CHECK(model_is(PICTURES) && strstr(get("/v1/models"), PICTURES) != NULL);
    CHECK_STR(refused("/api/model/unload", "{}"), "");
    CHECK(wait_state("stopped"));
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"x\"}"), "no_model");
    CHECK(status == 409 && strstr(answer.p, "No image AI is loaded. Load one first.") != NULL);
    CHECK_STR(refused("/v1/chat/completions", ASK("")), "no_model");
}

static void test_make(void) {
    CHECK(load("{\"model_id\":\"" PICTURES "\"}", PICTURES));
    hp_json *j = made(IMAGES, "{\"prompt\":\"A \\\"boat\\\"\",\"seed\":7}");
    const hp_json *x = hp_jget(j, "data") ? hp_jget(j, "data")->child : NULL, *t = hp_jget(j, "timings");
    CHECK_STR(hp_jstr(j, "model", ""), PICTURES);
    CHECK(llabs(hp_jint(j, "created", 0) - hp_unix_ms() / 1000) < 60 && hp_jget(j, "data")->len == 1);
    CHECK_STR(hp_jstr(x, "b64_json", ""), "QUJD");
    CHECK_STR(hp_jstr(x, "content_type", ""), "image/png");
    CHECK(hp_jint(x, "width", 0) == 1024 && hp_jint(x, "height", 0) == 1024 && hp_jint(x, "seed", 0) == 7 && !hp_jget(x, "seconds") && !hp_jget(x, "fps"));
    CHECK(hp_jint(t, "read_ms", -1) == 0 && hp_jint(t, "draw_ms", 0) == 8 && hp_jint(t, "decode_ms", 0) == 3 && hp_jint(t, "total_ms", 0) == 9 && hp_jget(t, "queue_ms"));
    hp_json_free(j);
    // everything that says no more than the default
    j = made(IMAGES, "{\"prompt\":\"x\",\"size\":\"auto\",\"seed\":null,\"n\":1,\"response_format\":\"b64_json\",\"model\":\"other\",\"image\":null,\"images\":[],"
                     "\"mask\":\"\",\"tools\":[],\"quality\":\"high\",\"stream\":false}");
    x = hp_jget(j, "data")->child;
    int64_t seed = hp_jint(x, "seed", -1);
    CHECK(hp_jint(x, "width", 0) == 1024 && seed >= 0 && seed <= INT64_C(9007199254740991));
    hp_json_free(j);
    j = made(IMAGES, "{\"prompt\":\"x\",\"size\":\"1280x720\",\"seed\":9007199254740991}");
    x = hp_jget(j, "data")->child;
    CHECK(hp_jint(x, "width", 0) == 1280 && hp_jint(x, "height", 0) == 720 && hp_jint(x, "seed", 0) == INT64_C(9007199254740991));
    hp_json_free(j);
    j = made(IMAGES, "{\"prompt\":\"x\"}");
    CHECK(hp_jint(hp_jget(j, "data")->child, "seed", seed) != seed);        // random
    hp_json_free(j);

    CHECK(load("{\"model_id\":\"" FILMS "\"}", FILMS));
    j = made(VIDEOS, "{\"prompt\":\"x\",\"size\":\"480x832\",\"seconds\":2,\"seed\":0}");
    x = hp_jget(j, "data")->child;
    CHECK_STR(hp_jstr(x, "content_type", ""), "video/webm");
    CHECK(hp_jint(x, "width", 0) == 480 && hp_jint(x, "height", 0) == 832 && hp_jint(x, "seconds", 0) == 2 && hp_jint(x, "fps", 0) == 16);
    CHECK(hp_jint(x, "seed", 1) == 0 && hp_jint(hp_jget(j, "timings"), "read_ms", 0) == 33);        // frames
    hp_json_free(j);
    j = made(VIDEOS, "{\"prompt\":\"x\"}");
    CHECK(hp_jint(hp_jget(j, "data")->child, "seconds", 0) == 5 && hp_jint(hp_jget(j, "timings"), "read_ms", 0) == 81);
    hp_json_free(j);
}

// A picture of 1280 x 720 as far as its first bytes tell
#define PNG "iVBORw0KGgoAAAANSUhEUgAABQAAAALQCAIAAAAA"
#define LORA_ID "Own/Style:lora-soft"

static void add_lora(void) {
    char path[1300], text[600];
    const char *head = "{\"layers.0.x.lora_A.weight\":{\"dtype\":\"F16\",\"shape\":[2,8]},\"layers.1.x.lora_A.weight\":{\"dtype\":\"F16\",\"shape\":[2,8]}}";
    hp_buf b = {0};
    hp_snprintf(path, sizeof path, "%s/data/models/Own/Style/lora-soft", root);
    CHECK(hp_mkdirs(path));
    for (int i = 0; i < 8; i++) hp_buf_ch(&b, (char)(i ? 0 : strlen(head)));
    hp_buf_str(&b, head);
    hp_buf_str(&b, "12345678");
    hp_snprintf(path, sizeof path, "%s/data/models/Own/Style/lora-soft/soft.safetensors", root);
    CHECK(strlen(head) < 256 && hp_write_file(path, b.p, b.n, NULL));
    hp_snprintf(text, sizeof text, "{\"repo\":\"Own/Style\",\"pack\":\"lora-soft\",\"revision\":\"" REV "\",\"installed_ms\":1,\"trigger\":\"soft light\",\"files\":"
                "[{\"path\":\"soft.safetensors\",\"size\":%d,\"sha256\":\"" SHA "\"}]}", (int)b.n);
    file("data/models/Own/Style/lora-soft/hephaestus.json", text);
    hp_buf_free(&b);
}

static void test_make_edit(void) {
    stop();
    add_lora();
    start();
    hp_json *j = state();
    const hp_json *l = hp_jget(j, "loras") ? hp_jget(j, "loras")->child : NULL, *little = with_id(hp_jget(j, "media"), SMALL);
    CHECK_STR(hp_jstr(l, "id", ""), LORA_ID);
    CHECK_STR(hp_jstr(l, "trigger", ""), "soft light");
    CHECK(hp_jget(l, "fits") && hp_jget(l, "fits")->len == 1 && !strcmp(hp_jget(l, "fits")->child->str, SMALL));
    CHECK(hp_jbool(little, "edits", false) && hp_jbool(little, "takes_loras", false) && !hp_jbool(with_id(hp_jget(j, "media"), PICTURES), "edits", true));
    hp_json_free(j);
    CHECK_STR(refused("/api/model/load", "{\"model_id\":\"" LORA_ID "\"}"), "model_not_found");

    CHECK(load("{\"model_id\":\"" PICTURES "\"}", PICTURES));
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"x\",\"image\":\"" PNG "\"}"), "no_editing");
    CHECK(status == 400 && strstr(answer.p, "Load Small Pictures for that.") != NULL);
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"x\",\"loras\":[{\"id\":\"" LORA_ID "\"}]}"), "bad_request");
    CHECK(load("{\"model_id\":\"" SMALL "\"}", SMALL));
    static const struct { const char *more; int w, h, tells; } good[] = {
        {"\"image\":\"" PNG "\"", 1280, 720, 103}, {"\"image\":\"data:image/png;base64," PNG "\",\"size\":\"auto\"", 1280, 720, 103},
        {"\"image\":\"" PNG "\",\"size\":\"512x512\"", 512, 512, 103}, {"\"image\":\"\",\"loras\":[]", 512, 512, 3},
        {"\"loras\":[{\"id\":\"" LORA_ID "\",\"strength\":0.5}]", 512, 512, 14}, {"\"image\":\"" PNG "\",\"loras\":[{\"id\":\"own/style:LORA-soft\"}]", 1280, 720, 113}};
    for (size_t i = 0; i < HP_COUNT(good); i++) {
        char body[700];
        hp_snprintf(body, sizeof body, "{\"prompt\":\"x\",%s}", good[i].more);
        j = made(IMAGES, body);
        const hp_json *x = hp_jget(j, "data") ? hp_jget(j, "data")->child : NULL;
        if (hp_jint(x, "width", 0) != good[i].w || hp_jint(hp_jget(j, "timings"), "decode_ms", 0) != good[i].tells) fprintf(stderr, "%s: %s\n", body, answer.p);
        CHECK(hp_jint(x, "width", 0) == good[i].w && hp_jint(x, "height", 0) == good[i].h && hp_jint(hp_jget(j, "timings"), "decode_ms", 0) == good[i].tells);
        hp_json_free(j);
    }
    static const char *const bad[][2] = {
        {"\"image\":\"iVBOR\"", "bad_image"}, {"\"image\":\"R0lGODlhAQABAAAAACw=\"", "bad_image"}, {"\"image\":\"http://x/y.png\"", "bad_image"}, {"\"image\":7", "bad_request"},
        {"\"image\":[\"" PNG "\"]", "bad_request"}, {"\"image\":\"iVBORw0KGgoAAAANSUhEUgAAAAgAAAAICAIAAAAA\"", "bad_image"},              // 8 x 8
        {"\"image\":\"iVBORw0KGgoAAAANSUhEUgAAJxAAACcQCAIAAAAA\"", "bad_image"}, {"\"image\":\"iVBORw0KGgoAAAANSUhEUgAAA+gAAABkCAIAAAAA\"", "bad_image"},   // 100 megapixels, 1000 x 100
        {"\"loras\":7", "bad_request"}, {"\"loras\":[{}]", "bad_request"}, {"\"loras\":[{\"id\":\"Own/Style:lora-none\"}]", "model_not_found"},
        {"\"loras\":[{\"id\":\"" LORA_ID "\",\"strength\":2.1}]", "bad_request"}, {"\"loras\":[{\"id\":\"" LORA_ID "\",\"strength\":\"1\"}]", "bad_request"},
        {"\"loras\":[{\"id\":\"" LORA_ID "\"},{\"id\":\"own/STYLE:lora-soft\"}]", "bad_request"}, {"\"loras\":[{\"id\":\"" SMALL "\"}]", "model_not_found"},
        {"\"loras\":[{\"id\":\"a\"},{\"id\":\"b\"},{\"id\":\"c\"},{\"id\":\"d\"},{\"id\":\"e\"}]", "bad_request"}};
    for (size_t i = 0; i < HP_COUNT(bad); i++) {
        char body[700];
        hp_snprintf(body, sizeof body, "{\"prompt\":\"x\",%s}", bad[i][0]);
        const char *got = refused(IMAGES, body);
        if (strcmp(got, bad[i][1]) != 0) fprintf(stderr, "%s\n", body);
        CHECK_STR(got, bad[i][1]);
    }
    CHECK(load("{\"model_id\":\"" FILMS "\"}", FILMS));
    CHECK_STR(refused(VIDEOS, "{\"prompt\":\"x\",\"image\":\"" PNG "\"}"), "bad_request");
    CHECK_STR(refused(VIDEOS, "{\"prompt\":\"x\",\"loras\":[{\"id\":\"" LORA_ID "\"}]}"), "bad_request");
}

static void test_make_refuses(void) {
    static const char *const both[] = {
        "{}", "{\"prompt\":null}", "{\"prompt\":\"\"}", "{\"prompt\":7}", "{\"prompt\":[\"x\"]}", "{\"prompt\":\"a\\u0000b\"}",
        "{\"prompt\":\"x\",\"size\":\"1024x1025\"}", "{\"prompt\":\"x\",\"size\":1024}", "{\"prompt\":\"x\",\"size\":\"\"}",
        "{\"prompt\":\"x\",\"seed\":-1}", "{\"prompt\":\"x\",\"seed\":1.5}", "{\"prompt\":\"x\",\"seed\":\"7\"}", "{\"prompt\":\"x\",\"seed\":9007199254740992}",
        "{\"prompt\":\"x\",\"seed\":1e999}", "{\"prompt\":\"x\",\"n\":2}", "{\"prompt\":\"x\",\"n\":\"1\"}", "{\"prompt\":\"x\",\"response_format\":\"url\"}",
        "{\"prompt\":\"x\",\"response_format\":{\"type\":\"b64_json\"}}",
        "{\"prompt\":\"x\",\"images\":[{\"image_url\":\"data:\"}]}", "{\"prompt\":\"x\",\"mask\":\"iVBOR\"}",
        "{\"prompt\":\"x\",\"init_image\":\"iVBOR\"}", "{\"prompt\":\"x\",\"reference_images\":[\"a\"]}", "{\"prompt\":\"x\",\"input_reference\":\"a\"}",
        "{\"prompt\":\"x\",\"negative_prompt\":\"people\"}", "[]", "\"x\""};
    static const char *const seconds[] = {"0", "6", "2.5", "\"2\"", "-1", "true"};
    char body[200];
    for (int video = 0; video < 2; video++) {
        const char *path = video ? VIDEOS : IMAGES;
        CHECK(load(video ? "{\"model_id\":\"" FILMS "\"}" : "{\"model_id\":\"" PICTURES "\"}", video ? FILMS : PICTURES));
        for (size_t i = 0; i < HP_COUNT(both); i++) {
            CHECK_STR(refused(path, both[i]), "bad_request");
            if (status != 400) fprintf(stderr, "%s\n", both[i]);
        }
        for (size_t i = 0; i < HP_COUNT(seconds); i++) {
            hp_snprintf(body, sizeof body, "{\"prompt\":\"x\",\"seconds\":%s}", seconds[i]);
            CHECK_STR(refused(path, body), "bad_request");
        }
        CHECK_STR(refused(path, "{\"prompt\":"), "bad_json");
        CHECK_STR(refused(path, "{\"prompt\":\"\xff\"}"), "bad_json");
        CHECK_STR(refused(path, "{\"prompt\":\"x\",\"tools\":[{\"type\":\"function\"}]}"), "tools_not_allowed");
        CHECK_STR(refused(path, "{\"prompt\":\"x\",\"mcp_servers\":[{\"url\":\"x\"}]}"), "tools_not_allowed");
    }
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"x\",\"seconds\":2}"), "bad_request");       // a picture has no length
    CHECK(load("{\"model_id\":\"" SMALL "\"}", SMALL));
    // the sizes are those of the AI that will answer
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"x\",\"size\":\"1024x1024\"}"), "bad_request");
    CHECK(strstr(answer.p, "Small Pictures makes these sizes: 512x512.") != NULL);
    CHECK_STR(refused("/api/model/load", "{\"model_id\":\"" PICTURES "\"}"), "");
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"x\",\"size\":\"512x512\"}"), "bad_request");
    CHECK(strstr(answer.p, "1024x1024, 1280x720.") != NULL);
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"x\",\"size\":\"1024x1024\"}"), "");        // waits for the load
    // 8000 bytes are fine, one more is not
    hp_buf b = {0};
    for (int more = 0; more < 2; more++) {
        hp_buf_clear(&b);
        hp_buf_fmt(&b, "{\"prompt\":\"%0*d\"}", 8000 + more, 1);
        CHECK_STR(refused(IMAGES, b.p), more ? "bad_request" : "");
    }
    hp_buf_free(&b);
}

typedef struct events {
    int progress, queued, results, errors, comments;
    char phases[200], code[40], message[200];
    bool done;                   // [DONE] was the last one
    int64_t size;                // of the last base64, if it is the right one
} events;

static events events_of(const char *body) {
    events v = {0};
    char last[20] = "";
    for (const char *s = body, *end; (end = strstr(s, "\n\n")) != NULL; s = end + 2) {
        v.comments += *s == ':';
        if (!hp_starts(s, "data: ")) continue;
        v.done = hp_starts(s, "data: [DONE]\n");
        if (v.done) continue;
        hp_json *j = hp_json_parse(s + 6, (size_t)(end - s - 6), NULL);
        const hp_json *p = hp_jget(j, "progress"), *e = hp_jget(j, "error"), *data = hp_jget(j, "data");
        CHECK(j != NULL);
        v.progress += p != NULL;
        v.queued += p && !strcmp(hp_jstr(p, "phase", ""), "queued") && hp_jint(p, "position", 0) > 0;
        v.errors += e != NULL;
        v.results += data != NULL;
        hp_strcpy(v.code, sizeof v.code, hp_jstr(e, "code", ""));
        hp_strcpy(v.message, sizeof v.message, hp_jstr(e, "message", ""));
        if (p && strcmp(last, hp_jstr(p, "phase", "")) != 0) {
            hp_strcpy(last, sizeof last, hp_jstr(p, "phase", ""));
            hp_snprintf(v.phases + strlen(v.phases), sizeof v.phases - strlen(v.phases), "%s ", last);
        }
        const hp_json *b64 = hp_jget(data ? data->child : NULL, "b64_json");
        if (b64) v.size = (int64_t)b64->len;
        if (v.size == BIG) for (int64_t i = 0; i < BIG; i++) if (b64->str[i] != big_at(i)) v.size = -1;
        CHECK(!data || hp_jget(j, "timings"));
        hp_json_free(j);
    }
    return v;
}

static void test_make_stream(void) {
    CHECK(load("{\"model_id\":\"" PICTURES "\"}", PICTURES));
    events v = events_of(post(IMAGES, "{\"prompt\":\"x\",\"stream\":true}"));
    CHECK(status == 200 && v.done && v.results == 1 && !v.errors && v.size == 4);
    CHECK_STR(v.phases, "read draw decode pack ");
    CHECK(v.progress == 6);
    CHECK(strstr(answer.p, "data: {\"progress\":{\"phase\":\"draw\",\"done\":2,\"total\":3}}\n\n") != NULL);
    // a failure: with its status if nothing was sent, as an event otherwise
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"fail\"}"), "engine_failed");
    CHECK(status == 500 && strstr(answer.p, "Out of video memory.") != NULL);
    v = events_of(post(IMAGES, "{\"prompt\":\"fail\",\"stream\":true}"));
    CHECK(status == 200 && v.done && !v.results && v.errors == 1);
    CHECK_STR(v.code, "engine_failed");
    CHECK_STR(v.message, "Out of video memory.");
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"nothing\"}"), "engine_failed");
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"broken\"}"), "engine_failed");       // what is not base64 is not passed on
    // the process that ends in the middle takes nothing with it
    v = events_of(post(IMAGES, "{\"prompt\":\"crash\",\"stream\":true}"));
    CHECK(v.done && !v.results && v.errors == 1);
    CHECK_STR(v.code, "worker_crashed");
    CHECK(wait_state("failed") && load("{}", PICTURES));
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"crash\"}"), "worker_crashed");
    CHECK(status == 500 && load("{}", PICTURES));
    // a wrong request is an ordinary error, with or without a stream
    CHECK_STR(refused(IMAGES, "{\"prompt\":\"\",\"stream\":true}"), "bad_request");

    // two at once: the second one learns that it has to wait
    sock first = request("POST", IMAGES, "{\"prompt\":\"slow\",\"stream\":true}");
    CHECK(wait_state("busy"));
    sock second = request("POST", IMAGES, "{\"prompt\":\"x\",\"stream\":true}");
    hp_sleep_ms(1300);
    hp_json *j = state();
    CHECK(hp_jint(hp_jget(j, "worker"), "active", 0) == 1 && hp_jint(hp_jget(j, "worker"), "queued", 0) == 1);
    hp_json_free(j);
    close(first);
    v = events_of(receive(second));
    CHECK(status == 200 && v.done && v.queued == 1 && v.results == 1);

    // another AI of the same kind does not get a request that was checked for this one
    first = request("POST", IMAGES, "{\"prompt\":\"slow\"}");
    CHECK(wait_state("busy"));
    second = request("POST", IMAGES, "{\"prompt\":\"x\",\"size\":\"1280x720\"}");
    hp_sleep_ms(200);
    CHECK_STR(refused("/api/model/load", "{\"model_id\":\"" SMALL "\"}"), "");
    receive(first);
    CHECK(status == 503 && strstr(answer.p, "model_unloaded") != NULL);
    receive(second);
    CHECK(status == 503 && strstr(answer.p, "Another AI was loaded in the meantime.") != NULL);
    CHECK(wait_state("ready"));
}

static void test_make_leaving(void) {
    static const char *const asked[] = {"{\"prompt\":\"slow\"}", "{\"prompt\":\"slow\",\"stream\":true}", "{\"prompt\":\"quiet\"}", "{\"prompt\":\"quiet\",\"stream\":true}"};
    CHECK(load("{\"model_id\":\"" PICTURES "\"}", PICTURES));
    for (size_t i = 0; i < HP_COUNT(asked); i++) {
        sock s = request("POST", IMAGES, asked[i]);
        CHECK(wait_state("busy"));
        hp_sleep_ms(200);
        close(s);
        uint64_t t = hp_now_ms();
        CHECK(wait_state("ready") && hp_now_ms() - t < 1500);
    }
    // a sign of life while nothing happens
    events v = events_of(post(IMAGES, "{\"prompt\":\"quiet\",\"stream\":true}"));
    CHECK(v.done && v.results == 1 && v.comments >= 1);
}

// Results of 30 MB, for fast and slow clients, and for one that leaves in the middle.
static void test_make_big(void) {
    CHECK(load("{\"model_id\":\"" PICTURES "\"}", PICTURES));
    hp_json *j = made(IMAGES, "{\"prompt\":\"big\"}");
    const hp_json *b64 = hp_jget(hp_jget(j, "data")->child, "b64_json");
    bool same = b64 && b64->len == BIG;
    for (int64_t i = 0; i < BIG && same; i++) same = b64->str[i] == big_at(i);
    CHECK(same && hp_jget(j, "timings"));
    hp_json_free(j);
    events v = events_of(post(IMAGES, "{\"prompt\":\"big\",\"stream\":true}"));
    CHECK(status == 200 && v.done && v.results == 1 && v.size == BIG);

    for (int stream = 0; stream < 2; stream++) {
        const char *body = stream ? "{\"prompt\":\"big\",\"stream\":true}" : "{\"prompt\":\"big\"}";
        sock slow = request("POST", IMAGES, body);
        CHECK(wait_state("busy") && wait_state("ready"));
        // it has not read anything yet, and that does not keep the AI from others
        uint64_t t = hp_now_ms();
        hp_json_free(made(IMAGES, "{\"prompt\":\"x\"}"));
        CHECK(hp_now_ms() - t < 1000);
        char *b = hp_alloc(1 << 18);
        hp_buf_clear(&answer);
        for (int n; (n = (int)recv(slow, b, 1 << 18, 0)) > 0; hp_sleep_ms(8)) hp_buf_add(&answer, b, (size_t)n);
        free(b);
        close(slow);
        const char *text = strstr(hp_buf_cstr(&answer), "\r\n\r\n");
        CHECK(text && answer.n > BIG);
        if (text && stream) {
            v = events_of(text + 4);
            CHECK(v.done && v.size == BIG);
        } else if (text) {
            j = hp_json_parse(text + 4, strlen(text + 4), NULL);
            CHECK(j && hp_jget(hp_jget(j, "data")->child, "b64_json")->len == BIG);
            hp_json_free(j);
        }
        slow = request("POST", IMAGES, body);
        CHECK(wait_state("busy") && wait_state("ready"));
        close(slow);
        hp_json_free(made(IMAGES, "{\"prompt\":\"x\"}"));
    }
}

// An AI that was unloaded because nobody used it comes back for a request that it can answer, and only for that.
static void test_make_asleep(void) {
    static const struct { const char *id, *load, *path, *body, *other, *other_body, *need; } both[] = {
        {PICTURES, "{\"model_id\":\"" PICTURES "\"}", IMAGES, "{\"prompt\":\"x\",\"size\":\"1280x720\"}", "/v1/chat/completions", ASK(",\"max_tokens\":1"), "No chat model"},
        {"Own/Fake-GGUF:Q2", "{\"model_id\":\"Own/Fake-GGUF:Q2\"}", "/v1/chat/completions", ASK(",\"max_tokens\":1"), IMAGES, "{\"prompt\":\"x\"}", "No image AI"}};
    for (size_t i = 0; i < HP_COUNT(both); i++) {
        CHECK(load(both[i].load, both[i].id));
        hp_model_settings(app->model, &app->opts, 1);        // the shortest time that can be set is a minute
        CHECK(wait_state("stopped"));
        hp_model_settings(app->model, &app->opts, 0);
        CHECK(strstr(get("/v1/models"), both[i].id) != NULL);
        CHECK_STR(refused(both[i].other, both[i].other_body), "no_model");
        CHECK(strstr(answer.p, both[i].need) != NULL);
        CHECK_STR(refused(IMAGES, "{\"prompt\":\"x\",\"size\":\"7x7\"}"), i ? "no_model" : "bad_request");
        hp_json *j = state();
        CHECK(hp_jbool(hp_jget(j, "worker"), "asleep", false));
        CHECK_STR(hp_jstr(hp_jget(j, "worker"), "kind", ""), i ? "chat" : "image");
        CHECK_STR(hp_jstr(hp_jget(j, "worker"), "model_id", ""), both[i].id);
        hp_json_free(j);
        CHECK_STR(refused(both[i].path, both[i].body), "");
        CHECK(wait_state("ready") && model_is(both[i].id));
    }
}

static void test_draw_metrics(void) {
    CHECK(load("{\"model_id\":\"" PICTURES "\"}", PICTURES));
    get("/api/metrics");
    sock s = request("POST", IMAGES, "{\"prompt\":\"slow\"}");
    CHECK(wait_state("busy"));
    bool drew = false;
    for (int i = 0; i < 40 && !drew; i++) {
        hp_sleep_ms(100);
        const char *t = get("/api/metrics");
        hp_json *j = hp_json_parse(t, strlen(t), NULL);
        HP_JEACH(x, hp_jget(j, "samples")) if (!strcmp(hp_jstr(x, "phase", ""), "draw")) drew = hp_jnum(x, "tok_s", -1) == 0;
        hp_json_free(j);
    }
    CHECK(drew);
    close(s);
    CHECK(wait_state("ready"));
}

// A file of the version before images: one last model, notes instead of kinds.
static void test_older_config(void) {
    stop();
    file("data/config.json", "{\"mode\":\"code\",\"modes\":[{\"id\":\"chat\",\"name\":\"Chat\",\"available\":true,\"note\":null,\"context_id\":null,\"effort\":\"high\","
         "\"temperature\":0.5,\"max_tokens\":2048},{\"id\":\"code\",\"name\":\"Code\",\"available\":true,\"note\":null,\"context_id\":\"coding.md\",\"effort\":\"xhigh\","
         "\"temperature\":null,\"max_tokens\":16384}],\"settings\":{\"ctx\":32768,\"memory\":\"light\",\"vram_reserve_mib\":1024,\"draft_tokens\":-1,"
         "\"threads\":0,\"idle_unload_min\":0},\"contexts_dir\":null,\"last_model\":\"Own/Fake-GGUF:Q3\"}\n");
    add_model("Q3");
    start();
    hp_json *j = state();
    const hp_json *modes = hp_jget(j, "modes");
    CHECK_STR(hp_jstr(j, "mode", ""), "code");
    CHECK_STR(hp_jstr(with_id(modes, "chat"), "effort", ""), "high");
    CHECK(hp_jint(with_id(modes, "chat"), "max_tokens", 0) == 2048 && hp_jbool(with_id(modes, "image"), "available", false));
    hp_json_free(j);
    CHECK(load("{}", "Own/Fake-GGUF:Q3"));                            // Q2 would be the first one
    CHECK_STR(refused("/api/mode", "{\"mode\":\"image\"}"), "");
    CHECK(load("{}", PICTURES));
    CHECK(config_has("\"mode\":\"image\"") && config_has("\"last_model\":\"Own/Fake-GGUF:Q3\",\"last_image\":\"" PICTURES "\",\"last_video\":null"));
    CHECK_STR(refused("/api/mode", "{\"mode\":\"chat\"}"), "");
    CHECK(load("{}", "Own/Fake-GGUF:Q3"));
}

static void test_bench(void) {
    CHECK_STR(refused("/api/bench", "{\"runs\":99}"), "bad_setting");
    CHECK_STR(refused("/api/bench", "{\"prompt_tokens\":16,\"gen_tokens\":8,\"runs\":1}"), "");
    CHECK_STR(refused("/api/bench/cancel", "{}"), "");
    CHECK(wait_state("ready"));
}

// ---- other AIs that use this server

#define RPC(id, method, params) "{\"jsonrpc\":\"2.0\",\"id\":" id ",\"method\":\"" method "\",\"params\":" params "}"
#define USE(tool, args) RPC("1", "tools/call", "{\"name\":\"" tool "\",\"arguments\":" args "}")

static bool file_has(const char *name, const char *text) {
    char path[1300];
    hp_buf b = {0};
    hp_snprintf(path, sizeof path, "%s/%s", root, name);
    bool ok = hp_read_file(path, &b, 1 << 20, NULL) && strstr(hp_buf_cstr(&b), text);
    hp_buf_free(&b);
    return ok;
}

// The result of a tool from the event stream. *failed: isError.
static hp_json *outcome(const char *body, const char **text, bool *failed) {
    const char *last = NULL;
    for (const char *s = body; (s = strstr(s, "data: ")) != NULL; s += 6) last = s + 6;
    const char *end = last ? strstr(last, "\n\n") : NULL;
    hp_json *j = end ? hp_json_parse(last, (size_t)(end - last), NULL) : NULL;
    const hp_json *r = hp_jget(j, "result"), *c = hp_jget(r, "content");
    CHECK(status == 200 && c && c->child);
    *failed = hp_jbool(r, "isError", false);
    *text = hp_jstr(c ? c->child : NULL, "text", "");
    return j;
}

// Answers the next question of an AI, once it is there. Gives its title.
static const char *decide(bool allow) {
    static char title[1400];
    title[0] = 0;
    for (int i = 0; i < 500 && !title[0]; i++) {
        hp_json *j = state();
        const hp_json *q = hp_jget(j, "approvals") ? hp_jget(j, "approvals")->child : NULL;
        if (q) {
            char body[100];
            hp_strcpy(title, sizeof title, hp_jstr(q, "title", ""));
            hp_snprintf(body, sizeof body, "{\"id\":%lld,\"allow\":%s}", (long long)hp_jint(q, "id", 0), allow ? "true" : "false");
            CHECK_STR(refused("/api/approvals", body), "");
            CHECK_STR(refused("/api/approvals", body), "approval_not_found");         // one answer for one question
        } else hp_sleep_ms(10);
        hp_json_free(j);
    }
    return title;
}

static void test_mcp_server(void) {
    // others control this server, and it never starts or uses the tools of others
    static const char *const none[] = {"/api/mcp/save", "/api/mcp/enable", "/api/mcp/call"};
    for (size_t i = 0; i < HP_COUNT(none); i++) CHECK_STR(refused(none[i], "{\"name\":\"x\",\"command\":\"x\"}"), "not_found");
    const char *t = post("/mcp", RPC("1", "initialize", "{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{},\"clientInfo\":{\"name\":\"t\"}}"));
    CHECK(status == 200 && strstr(t, "\"id\":1,\"result\":{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{\"tools\":{}}"));
    CHECK(strstr(post("/mcp", RPC("\"a\"", "initialize", "{\"protocolVersion\":\"1999-01-01\"}")), "\"id\":\"a\",\"result\":{\"protocolVersion\":\"2025-06-18\""));
    t = post("/mcp", "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    CHECK(status == 202 && !*t);
    t = post("/mcp", RPC("2", "tools/list", "{}"));
    hp_json *j = hp_json_parse(t, strlen(t), NULL);
    const hp_json *list = hp_jget(hp_jget(j, "result"), "tools");
    CHECK(list && list->len == 5);
    HP_JEACH(x, list) CHECK(hp_jget(hp_jget(x, "inputSchema"), "properties") && *hp_jstr(x, "description", ""));
    hp_json_free(j);
    CHECK(strstr(post("/mcp", RPC("3", "ping", "{}")), "\"id\":3,\"result\":{}"));
    CHECK(strstr(post("/mcp", RPC("4", "resources/list", "{}")), "-32601") && strstr(post("/mcp", USE("rm", "{}")), "-32602"));
    CHECK(strstr(post("/mcp", "["), "-32700") && status == 400 && strstr(post("/mcp", "[]"), "-32600") && status == 400);
    get("/mcp");
    CHECK(status == 405);

    const char *text;
    bool failed;
    CHECK(load("{\"model_id\":\"" PICTURES "\"}", PICTURES));
    j = outcome(post("/mcp", USE("list_ais", "{}")), &text, &failed);
    CHECK(!failed && strstr(text, "\"loaded\":{\"id\":\"" PICTURES "\",\"state\":\"ready\"}") && strstr(text, "\"id\":\"" LORA_ID "\",\"name\":\"soft\",\"trigger\":\"soft light\",\"fits\":[\"" SMALL "\"]"));
    hp_json_free(j);
    j = outcome(post("/mcp", USE("load_ai", "{\"id\":\"Own/None:Q1\"}")), &text, &failed);
    CHECK(failed && strstr(text, "not installed"));
    hp_json_free(j);
    // loading needs a person, every time
    for (int allow = 0; allow < 2; allow++) {
        sock s = request("POST", "/mcp", USE("load_ai", "{\"id\":\"" SMALL "\"}"));
        CHECK_STR(decide(allow), "load Small Pictures");
        j = outcome(receive(s), &text, &failed);
        CHECK(failed == !allow && strstr(text, allow ? "Small Pictures is loaded." : "did not allow this") && model_is(allow ? SMALL : PICTURES));
        hp_json_free(j);
    }
    j = outcome(post("/mcp", USE("load_ai", "{\"id\":\"" SMALL "\"}")), &text, &failed);
    CHECK(!failed && strstr(text, "loaded already"));
    hp_json_free(j);

    // a picture, its name for an edit, and a file, which needs a person as well
    j = outcome(post("/mcp", USE("make_picture", "{\"prompt\":\"x\",\"seed\":7,\"loras\":[{\"id\":\"" LORA_ID "\"}]}")), &text, &failed);
    CHECK(!failed && hp_starts(text, "picture-1, 512x512, seed 7, made by Small Pictures.") && strstr(answer.p, "{\"type\":\"image\",\"data\":\"QUJD\",\"mimeType\":\"image/png\"}"));
    hp_json_free(j);
    j = outcome(post("/mcp", USE("edit_picture", "{\"prompt\":\"x\",\"picture\":\"picture-1\"}")), &text, &failed);
    CHECK(failed && strstr(text, "not a PNG"));                                        // the test AI makes no real ones
    hp_json_free(j);
    static const char *const no[] = {USE("edit_picture", "{\"prompt\":\"x\"}"), USE("edit_picture", "{\"prompt\":\"x\",\"picture\":\"picture-9\"}"),
        USE("edit_picture", "{\"prompt\":\"x\",\"picture\":\"some.png\"}"), USE("edit_picture", "{\"prompt\":\"x\",\"picture\":\"\\\\\\\\127.0.0.1\\\\c$\\\\a.png\"}"),
        USE("edit_picture", "{\"prompt\":\"x\",\"picture\":\"//127.0.0.1/c$/a.png\"}"), USE("make_picture", "{}"), USE("make_picture", "{\"prompt\":\"x\",\"size\":\"1x1\"}"),
        USE("make_picture", "{\"prompt\":\"x\",\"save_to\":\"a.png\"}"), USE("make_picture", "{\"prompt\":\"x\",\"save_to\":\"//127.0.0.1/c$/a.png\"}")};
    for (size_t i = 0; i < HP_COUNT(no); i++) {
        j = outcome(post("/mcp", no[i]), &text, &failed);
        if (!failed) fprintf(stderr, "%s\n", no[i]);
        CHECK(failed && *text);
        hp_json_free(j);
    }
    char body[1800];
    static const char *const names[] = {"data/config.json", "none/a.png", "secret.png", "new.png"};
    file("secret.png", "not a picture");
    for (size_t i = 0; i < 3; i++) {
        hp_snprintf(body, sizeof body, USE("make_picture", "{\"prompt\":\"x\",\"save_to\":\"%s/%s\"}"), root, names[i]);
        j = outcome(post("/mcp", body), &text, &failed);
        CHECK(failed);                                  // no other files, no new folders, nothing overwritten
        hp_json_free(j);
    }
    hp_snprintf(body, sizeof body, USE("edit_picture", "{\"prompt\":\"x\",\"picture\":\"%s/secret.png\"}"), root);
    j = outcome(post("/mcp", body), &text, &failed);
    CHECK(failed && strstr(text, "is not a PNG or JPEG file") && file_has("secret.png", "not a picture"));
    hp_json_free(j);
    for (int allow = 0; allow < 2; allow++) {
        hp_snprintf(body, sizeof body, USE("make_picture", "{\"prompt\":\"x\",\"save_to\":\"%s/new.png\"}"), root);
        sock s = request("POST", "/mcp", body);
        CHECK(hp_starts(decide(allow), "save a new picture as "));
        j = outcome(receive(s), &text, &failed);
        CHECK(failed == !allow && file_has("new.png", "ABC") == (bool)allow);
        hp_json_free(j);
    }
    // an AI that leaves takes its question with it
    sock s = request("POST", "/mcp", USE("unload_ai", "{}"));
    hp_sleep_ms(300);
    close(s);
    bool gone = false;
    for (int i = 0; i < 300 && !gone; i++, hp_sleep_ms(10)) {
        j = state();
        gone = !hp_jget(j, "approvals")->len;
        hp_json_free(j);
    }
    CHECK(gone && model_is(SMALL));
    s = request("POST", "/mcp", USE("unload_ai", "{}"));
    CHECK_STR(decide(true), "unload Small Pictures");
    j = outcome(receive(s), &text, &failed);
    CHECK(!failed && wait_state("stopped"));
    hp_json_free(j);
    CHECK_STR(refused("/api/approvals", "{\"id\":1}"), "bad_request");
}

static void test_settings(void) {
    // the usual folder is not written down, so that the program can be moved
    CHECK_STR(refused("/api/mode", "{\"mode\":\"code\"}"), "");
    CHECK(config_has("\"contexts_dir\":null"));
    // Asking for a folder on another computer would send this user's credentials there.
    static const char *const remote[] = {"//127.0.0.1/c$/windows", "\\\\\\\\127.0.0.1\\\\c$", "/\\\\127.0.0.1/c$/windows", "\\\\/127.0.0.1/c$",
                                         "\\\\??\\\\UNC\\\\127.0.0.1\\\\c$", "/?" "?/UNC/127.0.0.1/c$"};
    for (size_t i = 0; i < HP_COUNT(remote); i++) {
        char body[200];
        hp_snprintf(body, sizeof body, "{\"path\":\"%s\"}", remote[i]);
        CHECK_STR(refused("/api/contexts/dir", body), "not_a_folder");
        CHECK(strstr(answer.p, "other computers") != NULL);
    }
    CHECK_STR(refused("/api/contexts/dir", "{\"path\":\"\"}"), "not_a_folder");
    CHECK_STR(refused("/api/contexts/dir", "{\"path\":\"no/such/folder\"}"), "not_a_folder");
    char body[1200], path[1100];
    hp_snprintf(path, sizeof path, "%s/other", root);
    CHECK(hp_mkdirs(path));
    hp_snprintf(body, sizeof body, "{\"path\":\"%s\"}", path);
    CHECK_STR(refused("/api/contexts/dir", body), "");
    CHECK(config_has("/other\""));
    // what cannot be saved does not count
    hp_snprintf(path, sizeof path, "%s/data/config.json", root);
    CHECK(hp_remove(path) && hp_mkdirs(path));
    CHECK_STR(refused("/api/settings", "{\"ctx\":65536}"), "write_failed");
    CHECK_STR(refused("/api/mode", "{\"mode\":\"chat\"}"), "write_failed");
    CHECK_STR(refused("/api/mode/settings", "{\"mode\":\"chat\",\"max_tokens\":77}"), "write_failed");
    hp_json *now = state();
    CHECK(hp_jint(hp_jget(now, "settings"), "ctx", 0) == 16384 && !strcmp(hp_jstr(now, "mode", ""), "code"));
    CHECK(hp_jint(hp_jget(now, "modes")->child, "max_tokens", 0) == 4096);
    hp_json_free(now);
    CHECK(hp_remove(path));
    // one bad value does not take the others with it
    stop();
    file("data/config.json", "{\"settings\":{\"ctx\":32768,\"memory\":\"fast\",\"draft_tokens\":8,\"idle_unload_min\":30,\"threads\":\"x\"},"
         "\"modes\":[{\"id\":\"chat\",\"effort\":\"medium\",\"max_tokens\":8192,\"temperature\":0.3}],\"mode\":\"code\"}");
    start();
    hp_json *j = state();
    const hp_json *set = hp_jget(j, "settings"), *chat = hp_jget(j, "modes") ? hp_jget(j, "modes")->child : NULL;
    CHECK(hp_jint(set, "ctx", 0) == 32768 && hp_jint(set, "draft_tokens", 0) == -1 && hp_jint(set, "idle_unload_min", 0) == 30 && hp_jint(set, "threads", 9) == 0);
    CHECK_STR(hp_jstr(set, "memory", ""), "fast");
    CHECK_STR(hp_jstr(chat, "effort", ""), "low");
    CHECK(hp_jint(chat, "max_tokens", 0) == 8192 && hp_jnum(chat, "temperature", 0) == 0.3);
    CHECK_STR(hp_jstr(j, "mode", ""), "code");
    CHECK(hp_ends(hp_jstr(hp_jget(j, "contexts"), "dir", ""), "/contexts"));
    hp_json_free(j);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--worker")) return fake_worker();
#ifdef _WIN32
    WSADATA d;
    WSAStartup(MAKEWORD(2, 2), &d);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    hp_log_level(HP_LOG_ERROR);
    hp_media_list = media;
    hp_media_count = HP_COUNT(media);
    make_test_dir(root, sizeof root, "app");
    hp_err err = {0};
    char long_path[1100];
    memset(long_path, 'x', sizeof long_path - 1);
    long_path[sizeof long_path - 1] = 0;
    CHECK(!hp_app_open(&(hp_app_cfg){.root = root, .data_dir = long_path}, &err) && !strcmp(err.code, "bad_path"));
    CHECK(!hp_app_open(&(hp_app_cfg){.root = root, .data_dir = ""}, &err) && !strcmp(err.code, "bad_path"));
    CHECK(!hp_app_open(&(hp_app_cfg){.root = root, .engine_root = long_path}, &err) && !strcmp(err.code, "bad_path"));
    CHECK(!hp_app_open(&(hp_app_cfg){.root = root, .engine_root = ""}, &err) && !strcmp(err.code, "bad_path"));
    char contexts[1100];
    CHECK(hp_snprintf(contexts, sizeof contexts, "%s/contexts", root) && hp_mkdirs(contexts));
    file("contexts/general.md", "# General\n\nBe brief.\n");
    file("contexts/coding.md", "# Coding\n\nBe exact.\n");
    start();
    test_load();
    test_chat();
    test_leaving();
    test_keep_alive();
    test_bench();
    test_media_state();
    test_media_load();
    test_wrong_kind();
    test_make();
    test_make_edit();
    test_mcp_server();
    test_make_refuses();
    test_make_stream();
    test_make_leaving();
    test_make_big();
    test_make_asleep();
    test_draw_metrics();
    test_settings();
    test_older_config();
    stop();
    // A corrupt saved path must not silently select a different, truncated folder.
    char config[1200];
    CHECK(hp_snprintf(config, sizeof config, "{\"contexts_dir\":\"%s\"}", long_path));
    file("data/config.json", config);
    start();
    CHECK_STR(app->contexts_dir, contexts);
    stop();
    remove_test_dir();
    hp_buf_free(&answer);
    return CHECK_DONE();
}
