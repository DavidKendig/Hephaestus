// Images and videos: turns a request into one line for the worker, and what the worker says into the answer.
#include <math.h>
#include <string.h>

#include "app.h"

#define MAX_PROMPT 8000
#define MAX_SEED INT64_C(9007199254740991)      // JavaScript clients cannot count further

typedef struct making {
    hp_req *r;
    hp_kind kind;
    char model[300];         // the request was checked against this one
    int seconds;
    int64_t seed;
    bool stream, began;
    hp_buf answer;
} making;

// ---- request --------------------------------------------------------------

// These AIs work from a description alone. Whoever sends more expects it to count, so that is refused instead of ignored.
// An empty one means the same as none.
static bool no_extras(const hp_json *body, hp_kind kind, hp_err *e) {
    static const char *const keys[] = {"image", "images", "image_url", "image_urls", "init_image", "end_image", "input_image", "input_reference",
                                       "reference_image", "reference_images", "control_image", "mask", "mask_image", "negative_prompt", "seconds"};
    size_t n = HP_COUNT(keys) - (kind == HP_VIDEO);      // the last one is only wrong for a picture
    for (size_t i = 0; i < n; i++) {
        const hp_json *v = hp_jget(body, keys[i]);
        if (v && (v->len || v->type == HP_JNUM || v->type == HP_JBOOL)) {
            return hp_fail(e, "bad_request", "%s cannot be used. The AIs on this server work from the description alone.", keys[i]);
        }
    }
    return true;
}

static bool whole(const hp_json *body, const char *key, int64_t low, int64_t high, int64_t *v, hp_err *e) {
    const hp_json *j = hp_jget(body, key);
    if (!j || j->type == HP_JNULL) return true;
    if (j->type != HP_JNUM || j->num != floor(j->num) || !(j->num >= (double)low && j->num <= (double)high)) {
        return hp_fail(e, "bad_request", "%s must be a whole number from %lld to %lld.", key, (long long)low, (long long)high);
    }
    *v = (int64_t)j->num;
    return true;
}

static bool pick_size(const hp_json *body, const hp_media *ai, int *w, int *h, hp_err *e) {
    const hp_json *v = hp_jget(body, "size");
    const char *want = !v || v->type == HP_JNULL ? "auto" : v->type == HP_JSTR ? v->str : "";
    char all[200] = "";
    for (int i = 0; i < HP_MEDIA_SIZES && ai->sizes[i].w; i++) {
        char s[32];
        hp_snprintf(s, sizeof s, "%dx%d", ai->sizes[i].w, ai->sizes[i].h);
        if (!strcmp(want, "auto") || !strcmp(want, s)) {
            *w = ai->sizes[i].w;
            *h = ai->sizes[i].h;
            return true;
        }
        hp_snprintf(all + strlen(all), sizeof all - strlen(all), "%s%s", i ? ", " : "", s);
    }
    return hp_fail(e, "bad_request", "%s makes these sizes: %s.", ai->name, all);
}

// One line for the worker, without the closing brace.
static bool build(making *g, const hp_json *body, hp_buf *line, hp_err *e) {
    if (!hp_no_tools(body, e) || !no_extras(body, g->kind, e)) return false;
    const hp_json *prompt = hp_jget(body, "prompt"), *n = hp_jget(body, "n"), *format = hp_jget(body, "response_format");
    if (!prompt || prompt->type != HP_JSTR || !prompt->len || prompt->len > MAX_PROMPT || strlen(prompt->str) != prompt->len) {
        return hp_fail(e, "bad_request", "prompt must be a text of 1 to %d bytes.", MAX_PROMPT);
    }
    if (n && n->type != HP_JNULL && (n->type != HP_JNUM || n->num != 1)) {
        return hp_fail(e, "bad_request", "n must be 1. Send one request for each result.");
    }
    if (format && format->type != HP_JNULL && (format->type != HP_JSTR || strcmp(format->str, "b64_json") != 0)) {
        return hp_fail(e, "bad_request", "response_format must be b64_json. This server stores no files that an address could point to.");
    }
    hp_random(&g->seed, sizeof g->seed);
    g->seed &= MAX_SEED;
    if (!whole(body, "seed", 0, MAX_SEED, &g->seed, e)) return false;

    const hp_media *ai = hp_media_find(g->model);
    int w = 0, h = 0, frames = 0;
    // Without an AI of this kind there is nothing to compare with, and hp_call_begin says what is missing.
    if (ai && ai->kind == g->kind) {
        int64_t seconds = ai->max_seconds;
        if (!pick_size(body, ai, &w, &h, e) || !whole(body, "seconds", 1, ai->max_seconds, &seconds, e)) return false;
        g->seconds = (int)seconds;
        frames = hp_media_frames(ai, g->seconds);
    }
    hp_jw j = hp_jw_to(line);
    hp_jw_obj(&j);
    hp_jw_kstr(&j, "op", "make");
    hp_jw_kstr(&j, "prompt", prompt->str);
    hp_jw_kint(&j, "width", w);
    hp_jw_kint(&j, "height", h);
    hp_jw_kint(&j, "frames", frames);
    hp_jw_kint(&j, "seed", g->seed);
    return true;
}

// ---- response -------------------------------------------------------------

static bool begin(making *g) {
    if (!g->began) g->began = hp_sse_begin(g->r);
    return g->began;
}

static bool send_progress(making *g, const char *phase, int position, const hp_json *step) {
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_jw_obj(&w);
    hp_jw_key(&w, "progress");
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "phase", phase);
    if (position) hp_jw_kint(&w, "position", position);
    else {
        hp_jw_kint(&w, "done", hp_jint(step, "done", 0));
        hp_jw_kint(&w, "total", hp_jint(step, "total", 0));
    }
    hp_jw_end(&w);
    hp_jw_end(&w);
    bool ok = begin(g) && hp_sse_send(g->r, b.p, b.n);
    hp_buf_free(&b);
    return ok;
}

// The answer as far as the file decides it. Base64 can be 30 MB and never needs an escape, so it is copied in one piece.
// The look at its characters makes sure of that, whatever the worker has become.
static void add_file(making *g, const hp_json *file) {
    const hp_json *data = hp_jget(file, "b64");
    if (!data || data->type != HP_JSTR || !data->len ||
        strspn(data->str, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") != data->len) return;
    bool video = g->kind == HP_VIDEO;
    hp_buf_reserve(&g->answer, data->len + 1000);
    hp_jw w = hp_jw_to(&g->answer);
    hp_jw_obj(&w);
    hp_jw_kint(&w, "created", hp_unix_ms() / 1000);
    hp_jw_kstr(&w, "model", g->model);
    hp_jw_key(&w, "data");
    hp_jw_arr(&w);
    hp_jw_obj(&w);
    hp_jw_key(&w, "b64_json");
    hp_buf_ch(w.out, '"');
    hp_buf_add(w.out, data->str, data->len);
    hp_buf_ch(w.out, '"');
    w.comma = true;
    hp_jw_kstr(&w, "content_type", video ? "video/webm" : "image/png");
    hp_jw_kint(&w, "width", hp_jint(file, "width", 0));
    hp_jw_kint(&w, "height", hp_jint(file, "height", 0));
    if (video) {
        hp_jw_kint(&w, "seconds", g->seconds);
        hp_jw_kint(&w, "fps", hp_jint(file, "fps", 0));
    }
    hp_jw_kint(&w, "seed", g->seed);
    hp_jw_end(&w);
    hp_jw_arr_end(&w);
}

static void add_timings(making *g, const hp_json *stats, int64_t queue_ms) {
    static const char *const keys[] = {"read_ms", "draw_ms", "decode_ms", "total_ms"};
    hp_jw w = hp_jw_to(&g->answer);
    w.comma = true;
    hp_jw_key(&w, "timings");
    hp_jw_obj(&w);
    hp_jw_kint(&w, "queue_ms", queue_ms);
    for (size_t i = 0; i < HP_COUNT(keys); i++) hp_jw_kint(&w, keys[i], hp_jint(stats, keys[i], 0));
    hp_jw_end(&w);
    hp_jw_end(&w);
}

// Passes the progress on until g->answer is complete. False: something failed, which *e says, or the client has left.
static bool relay(making *g, hp_call *call, hp_err *e) {
    int told = 0;
    bool over = false;
    uint64_t last = hp_now_ms();        // when something was sent
    for (bool more = true; more && !over;) {
        bool sent = false;
        hp_json *ev;
        int position;
        if (!hp_call_next(call, 1000, &ev, &position, e)) return false;
        const char *kind = hp_jstr(ev, "ev", "");
        if (!ev) {
            if (g->stream && position && position != told) {
                told = position;
                more = sent = send_progress(g, "queued", position, NULL);
            }
        } else if (!strcmp(kind, "step")) {
            if (g->stream) more = sent = send_progress(g, hp_jstr(ev, "stage", "draw"), 0, ev);
        } else if (!strcmp(kind, "file")) add_file(g, ev);
        else if (!strcmp(kind, "error")) {
            more = hp_fail(e, hp_jstr(ev, "code", "engine_failed"), "%s", hp_jstr(ev, "message", ""));
        } else if (!strcmp(kind, "done")) {
            if (g->answer.n) add_timings(g, hp_jget(ev, "stats"), hp_call_queue_ms(call));
            else hp_fail(e, "engine_failed", "The AI finished without a result. Try again.");
            over = true;
        }
        hp_json_free(ev);
        if (more && !over && !sent && hp_req_gone(g->r)) more = false;      // sending would have noticed it
        if (sent) last = hp_now_ms();
        else if (more && !over && g->stream && hp_now_ms() - last >= 5000) {
            // tells proxies and the client that the connection is alive
            last = hp_now_ms();
            more = begin(g) && hp_sse_comment(g->r);
        }
    }
    return over && g->answer.n;
}

void hp_generations(hp_app *a, hp_req *r, const hp_req_info *info, hp_kind kind) {
    hp_err e = {0};
    hp_buf line = {0};
    making g = {.r = r, .kind = kind};
    hp_model_offered(a->model, g.model, sizeof g.model);
    hp_json *body = hp_json_parse(info->body, info->body_len, &e);
    bool ok = body && build(&g, body, &line, &e);
    g.stream = hp_jbool(body, "stream", false);
    hp_json_free(body);
    hp_call *call = ok ? hp_call_begin(a->model, kind, g.model, &line, false, &e) : NULL;
    hp_buf_free(&line);
    ok = call && relay(&g, call, &e);
    hp_call_end(call);          // before the answer goes out: a slow client must not hold up the next request
    if (!ok) {
        if (e.code[0] && g.began) hp_sse_fail(r, &e);
        else if (e.code[0]) hp_reply_err(r, &e);
    } else if (!g.stream) hp_reply_json(r, 200, &g.answer);
    else if (begin(&g) && hp_sse_send(r, g.answer.p, g.answer.n)) {
        hp_sse_send(r, "[DONE]", 6);
        hp_sse_end(r);
    }
    hp_buf_free(&g.answer);
}
