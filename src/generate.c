// Images and videos: turns a request into one line for the worker, and what the worker says into the answer.
#include <math.h>
#include <string.h>

#include "app.h"

#define MAX_PROMPT 8000
#define MAX_PIXELS 40000000                     // of a picture to edit. It takes 3 bytes for each one to look at it
#define MAX_SEED INT64_C(9007199254740991)      // JavaScript clients cannot count further

typedef struct making {
    hp_req *r;               // NULL: the answer goes to this program, and alive says whether it is still wanted
    bool (*alive)(void *ud);
    void *ud;
    hp_kind kind;
    char model[300];         // the request was checked against this one
    int seconds;
    int64_t seed;
    bool stream, began;
    hp_buf answer;
} making;

// ---- request --------------------------------------------------------------

// These AIs work from a description, and some from a picture to edit. Whoever sends more expects it to count, so that is
// refused instead of ignored. An empty one means the same as none.
static bool no_extras(const hp_json *body, hp_kind kind, hp_err *e) {
    static const char *const keys[] = {"images", "image_url", "image_urls", "init_image", "end_image", "input_image", "input_reference",
                                       "reference_image", "reference_images", "control_image", "mask", "mask_image", "negative_prompt", "seconds"};
    size_t n = HP_COUNT(keys) - (kind == HP_VIDEO);      // the last one is only wrong for a picture
    for (size_t i = 0; i < n; i++) {
        const hp_json *v = hp_jget(body, keys[i]);
        if (v && (v->len || v->type == HP_JNUM || v->type == HP_JBOOL)) {
            return hp_fail(e, "bad_request", "%s cannot be used. The AIs on this server work from the description%s.", keys[i],
                           kind == HP_IMAGE ? ", and a picture to edit goes into image" : " alone");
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

static bool empty(const hp_json *v) {
    return !v || v->type == HP_JNULL || ((v->type == HP_JSTR || v->type == HP_JARR) && !v->len);
}

// The picture to edit, as Base64 or as a data: address with it. The worker decodes it, behind its lock. Here it is only
// checked that it is a picture of a sensible size, whose shape then decides the size of the result.
static bool take_image(const hp_json *v, const hp_media *ai, hp_kind kind, const char **b64, int *w, int *h, hp_err *e) {
    *b64 = NULL;
    if (empty(v)) return true;
    if (kind != HP_IMAGE) return hp_fail(e, "bad_request", "image cannot be used. The video AIs on this server work from the description alone.");
    if (v->type != HP_JSTR) return hp_fail(e, "bad_request", "image must be one picture as Base64 or as a data: address.");
    if (ai && !ai->edits) {
        char able[200] = "";
        for (size_t i = 0; i < hp_media_count; i++) {
            if (hp_media_list[i].edits) hp_snprintf(able + strlen(able), sizeof able - strlen(able), "%s%s", *able ? " or " : "", hp_media_list[i].name);
        }
        return hp_fail(e, "no_editing", "%s cannot edit pictures.%s%s%s", ai->name, *able ? " Load " : "", able, *able ? " for that." : "");
    }
    const char *s = v->str, *comma = hp_starts(s, "data:") ? strchr(s, ',') : NULL;
    if (comma) s = comma + 1;
    hp_buf raw = {0};
    bool ok = hp_base64_decode(s, v->len - (size_t)(s - v->str), &raw) && hp_image_size(raw.p, raw.n, w, h);
    hp_buf_free(&raw);
    if (!ok) return hp_fail(e, "bad_image", "The picture to edit is not a PNG or JPEG file. Save it as one of these and try again.");
    if ((int64_t)*w * *h > MAX_PIXELS || *w < 16 || *h < 16) {
        return hp_fail(e, "bad_image", "The picture to edit has %d x %d pixels. At most %d megapixels and at least 16 x 16 pixels are possible.", *w, *h, MAX_PIXELS / 1000000);
    }
    *b64 = s;
    return true;
}

// [{"id": "owner/repo:lora-name", "strength": 0.8}]
static bool add_loras(hp_app *a, const hp_json *v, const hp_media *ai, hp_kind kind, hp_jw *j, hp_err *e) {
    if (empty(v)) return true;
    if (v->type != HP_JARR || v->len > HP_LORAS) return hp_fail(e, "bad_request", "loras must be a list of at most %d LoRAs.", HP_LORAS);
    if (ai && ai->kind == kind && !ai->width) return hp_fail(e, "bad_request", "%s takes no LoRAs.", ai->name);
    hp_jw_key(j, "loras");
    hp_jw_arr(j);
    HP_JEACH(x, v) {
        const char *id = hp_jstr(x, "id", NULL);
        const hp_json *strength = hp_jget(x, "strength");
        double by = strength ? strength->num : 1;
        char path[1200] = "";
        if (!id) return hp_fail(e, "bad_request", "Each LoRA needs an id, as in the list of the installed ones.");
        if (strength && (strength->type != HP_JNUM || !(by >= -2 && by <= 2))) return hp_fail(e, "bad_request", "The strength of a LoRA must be from -2 to 2.");
        HP_JEACH(y, v) {
            if (y == x) break;
            if (hp_ieq(hp_jstr(y, "id", ""), id)) return hp_fail(e, "bad_request", "The LoRA %.300s is there twice.", id);
        }
        if (ai && ai->kind == kind && !hp_hf_lora_path(a->hf, id, ai, path, sizeof path, e)) return false;
        hp_jw_obj(j);
        hp_jw_kstr(j, "path", path);
        hp_jw_knum(j, "strength", by);
        hp_jw_end(j);
    }
    hp_jw_arr_end(j);
    return true;
}

// One line for the worker, without the closing brace.
static bool build(hp_app *a, making *g, const hp_json *body, hp_buf *line, hp_err *e) {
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
    int w = 0, h = 0, frames = 0, from_w = 0, from_h = 0;
    const char *image;
    if (!take_image(hp_jget(body, "image"), ai && ai->kind == g->kind ? ai : NULL, g->kind, &image, &from_w, &from_h, e)) return false;
    // Without an AI of this kind there is nothing to compare with, and hp_call_begin says what is missing.
    if (ai && ai->kind == g->kind) {
        int64_t seconds = ai->max_seconds;
        const hp_json *size = hp_jget(body, "size");
        bool like = image && (!size || size->type == HP_JNULL || (size->type == HP_JSTR && !strcmp(size->str, "auto")));
        if (like && !hp_edit_size(from_w, from_h, &w, &h)) {
            return hp_fail(e, "bad_image", "The picture to edit is more than four times as long as it is wide. Cut it first, or choose a size for the result.");
        }
        if ((!like && !pick_size(body, ai, &w, &h, e)) || !whole(body, "seconds", 1, ai->max_seconds, &seconds, e)) return false;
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
    if (!add_loras(a, hp_jget(body, "loras"), ai, g->kind, &j, e)) return false;
    if (image) {                 // checked above, so it needs no escapes
        hp_jw_key(&j, "image");
        hp_buf_ch(line, '"');
        hp_buf_str(line, image);
        hp_buf_ch(line, '"');
    }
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
        if (more && !over && !sent && (g->r ? hp_req_gone(g->r) : !g->alive(g->ud))) more = false;      // sending would have noticed it
        if (sent) last = hp_now_ms();
        else if (more && !over && g->stream && hp_now_ms() - last >= 5000) {
            // tells proxies and the client that the connection is alive
            last = hp_now_ms();
            more = begin(g) && hp_sse_comment(g->r);
        }
    }
    return over && g->answer.n;
}

bool hp_make(hp_app *a, hp_kind kind, const hp_json *body, bool (*alive)(void *ud), void *ud, hp_buf *out, hp_err *e) {
    hp_buf line = {0};
    making g = {.kind = kind, .alive = alive, .ud = ud};
    hp_model_offered(a->model, g.model, sizeof g.model);
    hp_call *call = build(a, &g, body, &line, e) ? hp_call_begin(a->model, kind, g.model, &line, false, e) : NULL;
    hp_buf_free(&line);
    bool ok = call && relay(&g, call, e);
    hp_call_end(call);
    *out = g.answer;
    return ok;
}

void hp_generations(hp_app *a, hp_req *r, const hp_req_info *info, hp_kind kind) {
    hp_err e = {0};
    hp_buf line = {0};
    making g = {.r = r, .kind = kind};
    hp_model_offered(a->model, g.model, sizeof g.model);
    hp_json *body = hp_json_parse(info->body, info->body_len, &e);
    bool ok = body && build(a, &g, body, &line, &e);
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
