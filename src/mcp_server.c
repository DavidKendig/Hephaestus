// Hephaestus as an MCP server: other AIs, for example Claude, can load the AIs here, make and edit pictures and use LoRAs.
//
// POST /mcp takes one JSON-RPC message (Streamable HTTP, without sessions). What changes something waits until a person has
// allowed it in the admin screen, every time.
#include <stdlib.h>
#include <string.h>

#include "app.h"

#define KEPT 4                   // pictures that can be edited by their name
#define MAX_WAITING 8
#define ANSWER_MS (10 * 60 * 1000)
#define MAX_PICTURE ((size_t)11 << 20)

typedef struct question {
    int64_t id, asked_ms;
    const char *who, *title, *detail;
    int answer;                  // 0 none yet, 1 yes, -1 no
    struct question *next;
} question;

struct hp_desk {
    hp_mutex lock;
    hp_cond changed;
    question *first;             // oldest first
    int64_t last_id;
    struct { int no; char *b64; } kept[KEPT];
    int made;
    bool closed;
};

hp_desk *hp_desk_open(void) {
    hp_desk *d = hp_alloc(sizeof *d);
    hp_mutex_init(&d->lock);
    hp_cond_init(&d->changed);
    return d;
}

void hp_desk_shutdown(hp_desk *d) {
    if (!d) return;
    hp_lock(&d->lock);
    d->closed = true;
    hp_cond_broadcast(&d->changed);
    hp_unlock(&d->lock);
}

void hp_desk_close(hp_desk *d) {
    if (!d) return;
    for (int i = 0; i < KEPT; i++) free(d->kept[i].b64);
    hp_cond_free(&d->changed);
    hp_mutex_free(&d->lock);
    free(d);
}

void hp_desk_json(hp_desk *d, hp_jw *w) {
    hp_jw_arr(w);
    hp_lock(&d->lock);
    for (const question *q = d->first; q; q = q->next) {
        if (q->answer) continue;
        hp_jw_obj(w);
        hp_jw_kint(w, "id", q->id);
        hp_jw_kstr(w, "who", q->who);
        hp_jw_kstr(w, "title", q->title);
        hp_jw_kstr(w, "detail", q->detail);
        hp_jw_kint(w, "asked_ms", q->asked_ms);
        hp_jw_end(w);
    }
    hp_unlock(&d->lock);
    hp_jw_arr_end(w);
}

bool hp_desk_answer(hp_desk *d, int64_t id, bool allow, hp_err *e) {
    bool found = false;
    hp_lock(&d->lock);
    for (question *q = d->first; q; q = q->next) {
        if (q->id != id || q->answer) continue;
        q->answer = allow ? 1 : -1;
        found = true;
        hp_cond_broadcast(&d->changed);
    }
    hp_unlock(&d->lock);
    return found || hp_fail(e, "approval_not_found", "This request is not waiting any more.");
}

// ---- one request ----------------------------------------------------------

typedef struct visit {
    hp_app *a;
    hp_req *r;
    const hp_json *id;           // of the JSON-RPC message
    const hp_json *token;        // for progress messages, may be NULL
    char who[80];
    const char *doing;
    uint64_t last;               // when something was sent
    int beats;
} visit;

static hp_jw reply_begin(hp_buf *b, const hp_json *id) {
    hp_jw w = hp_jw_to(b);
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "jsonrpc", "2.0");
    hp_jw_key(&w, "id");
    if (id) hp_jw_value(&w, id);
    else hp_jw_null(&w);
    return w;
}

static void rpc_error(hp_req *r, const hp_json *id, int status, int code, const char *text) {
    hp_buf b = {0};
    hp_jw w = reply_begin(&b, id);
    hp_jw_key(&w, "error");
    hp_jw_obj(&w);
    hp_jw_kint(&w, "code", code);
    hp_jw_kstr(&w, "message", text);
    hp_jw_end(&w);
    hp_jw_end(&w);
    hp_reply_json(r, status, &b);
    hp_buf_free(&b);
}

// Called about once a second while something takes long. False when nobody waits for it any more.
static bool alive(void *ud) {
    visit *v = ud;
    if (hp_req_gone(v->r)) return false;
    if (hp_now_ms() - v->last < 5000) return true;
    v->last = hp_now_ms();
    if (!v->token) return hp_sse_comment(v->r);
    hp_buf b = {0};              // clients that wait for progress do not give up as long as there is some
    hp_jw w = hp_jw_to(&b);
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "jsonrpc", "2.0");
    hp_jw_kstr(&w, "method", "notifications/progress");
    hp_jw_key(&w, "params");
    hp_jw_obj(&w);
    hp_jw_key(&w, "progressToken");
    hp_jw_value(&w, v->token);
    hp_jw_kint(&w, "progress", ++v->beats);
    hp_jw_kstr(&w, "message", v->doing);
    hp_jw_end(&w);
    hp_jw_end(&w);
    bool ok = hp_sse_send(v->r, b.p, b.n);
    hp_buf_free(&b);
    return ok;
}

// Waits for a person. detail may be NULL.
static bool allowed(visit *v, const char *title, const char *detail, hp_err *e) {
    hp_desk *d = v->a->desk;
    question q = {.asked_ms = hp_unix_ms(), .who = v->who, .title = title, .detail = detail};
    int waiting = 0;
    v->doing = "Waiting for a person to allow this in the admin screen of Hephaestus";
    hp_lock(&d->lock);
    question **at = &d->first;
    for (; *at; at = &(*at)->next) waiting++;
    bool room = waiting < MAX_WAITING;
    if (room) {
        q.id = ++d->last_id;
        *at = &q;
    }
    uint64_t t0 = hp_now_ms();
    bool here = true, late = false;
    while (room && !q.answer && !d->closed && here && !late) {
        hp_cond_wait_ms(&d->changed, &d->lock, 500);
        if (q.answer) break;
        hp_unlock(&d->lock);
        here = alive(v);
        late = hp_now_ms() - t0 > ANSWER_MS;
        hp_lock(&d->lock);
    }
    for (at = &d->first; *at; at = &(*at)->next) {
        if (*at == &q) {
            *at = q.next;
            break;
        }
    }
    hp_unlock(&d->lock);
    v->doing = NULL;
    hp_log(HP_LOG_INFO, "%s asked to %s: %s.", v->who, title, q.answer > 0 ? "allowed" : q.answer < 0 ? "refused" : "no answer");
    if (q.answer > 0) return true;
    if (!room) return hp_fail(e, "busy", "Too many requests are waiting for a person already.");
    if (q.answer < 0) return hp_fail(e, "refused", "The person at the computer did not allow this. Do not try it again unless they ask for it.");
    return hp_fail(e, "refused", "Nobody has answered. This needs the permission of a person: ask them to open the admin screen of Hephaestus in a browser and to allow it there.");
}

// ---- the tools ------------------------------------------------------------

typedef struct made {
    hp_buf text, b64;            // b64: a PNG for the answer
} made;

static hp_json *part(hp_app *a, void (*f)(hp_app *a, hp_jw *w)) {
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    f(a, &w);
    hp_json *j = hp_json_parse(hp_buf_cstr(&b), b.n, NULL);
    hp_buf_free(&b);
    return j;
}
static void f_models(hp_app *a, hp_jw *w) { hp_hf_models(a->hf, w); }
static void f_loras(hp_app *a, hp_jw *w) { hp_hf_loras(a->hf, w); }
static void f_worker(hp_app *a, hp_jw *w) { hp_model_state(a->model, w); }

static bool list_ais(visit *v, const hp_json *args, made *m, hp_err *e) {
    hp_json *models = part(v->a, f_models), *loras = part(v->a, f_loras), *worker = part(v->a, f_worker);
    hp_jw w = hp_jw_to(&m->text);
    hp_jw_obj(&w);
    hp_jw_key(&w, "loaded");
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "id", hp_jstr(worker, "model_id", NULL));
    hp_jw_kstr(&w, "state", hp_jstr(worker, "state", ""));
    hp_jw_end(&w);
    hp_jw_key(&w, "ais");
    hp_jw_arr(&w);
    HP_JEACH(x, models) {
        const char *id = hp_jstr(x, "id", "");
        const hp_media *ai = hp_media_find(id);
        hp_jw_obj(&w);
        hp_jw_kstr(&w, "id", id);
        if (ai) hp_jw_kstr(&w, "name", ai->name);
        hp_jw_kstr(&w, "kind", hp_kind_names[hp_media_kind(id)]);
        if (ai) {
            hp_jw_kbool(&w, "can_edit_pictures", ai->edits);
            hp_jw_key(&w, "sizes");
            hp_jw_arr(&w);
            for (int i = 0; i < HP_MEDIA_SIZES && ai->sizes[i].w; i++) {
                char s[32];
                hp_snprintf(s, sizeof s, "%dx%d", ai->sizes[i].w, ai->sizes[i].h);
                hp_jw_str(&w, s);
            }
            hp_jw_arr_end(&w);
        }
        hp_jw_end(&w);
    }
    hp_jw_arr_end(&w);
    hp_jw_key(&w, "loras");
    hp_jw_arr(&w);
    HP_JEACH(x, loras) {
        static const char *const keys[] = {"id", "name", "trigger", "fits"};
        hp_jw_obj(&w);
        for (size_t i = 0; i < HP_COUNT(keys); i++) {
            hp_jw_key(&w, keys[i]);
            hp_jw_value(&w, hp_jget(x, keys[i]));
        }
        hp_jw_end(&w);
    }
    hp_jw_arr_end(&w);
    hp_jw_end(&w);
    hp_json_free(models);
    hp_json_free(loras);
    hp_json_free(worker);
    return true;
}

static const char *title_of(const char *id) {
    const hp_media *ai = hp_media_find(id);
    return ai ? ai->name : id;
}

static bool load_ai(visit *v, const hp_json *args, made *m, hp_err *e) {
    char id[300] = "", now[300] = "", title[400], detail[800] = "";
    const char *want = hp_jstr(args, "id", "");
    hp_json *models = part(v->a, f_models);
    HP_JEACH(x, models) if (hp_ieq(hp_jstr(x, "id", ""), want)) hp_strcpy(id, sizeof id, hp_jstr(x, "id", ""));
    hp_json_free(models);
    if (!id[0]) return hp_fail(e, "model_not_found", "%.300s is not installed. list_ais shows what is.", want);
    if (hp_model_loaded(v->a->model, now, sizeof now, NULL) && !strcmp(now, id)) {
        hp_buf_fmt(&m->text, "%s is loaded already.", title_of(id));
        return true;
    }
    hp_snprintf(title, sizeof title, "load %s", title_of(id));
    if (now[0]) hp_snprintf(detail, sizeof detail, "This unloads %s and stops what it is doing.", title_of(now));
    if (!allowed(v, title, detail, e) || !hp_app_load(v->a, id, e)) return false;
    v->doing = "Loading the AI";
    for (;;) {
        hp_json *worker = part(v->a, f_worker);
        const char *state = hp_jstr(worker, "state", "");
        bool mine = !strcmp(hp_jstr(worker, "model_id", ""), id), ready = mine && (!strcmp(state, "ready") || !strcmp(state, "busy"));
        bool loading = mine && !strcmp(state, "loading");
        if (!ready && !loading) {
            const hp_json *why = hp_jget(worker, "error");
            hp_fail(e, "load_failed", "%s was not loaded. %s", title_of(id), hp_jstr(why, "message", why && why->type == HP_JSTR ? why->str : ""));
        }
        hp_json_free(worker);
        if (ready) hp_buf_fmt(&m->text, "%s is loaded.", title_of(id));
        if (!loading) return ready;
        if (!alive(v)) return false;
        hp_sleep_ms(300);
    }
}

static bool unload_ai(visit *v, const hp_json *args, made *m, hp_err *e) {
    char now[300] = "", title[400];
    if (!hp_model_loaded(v->a->model, now, sizeof now, NULL)) {
        hp_buf_str(&m->text, "No AI is loaded.");
        return true;
    }
    hp_snprintf(title, sizeof title, "unload %s", title_of(now));
    if (!allowed(v, title, "This stops what it is doing and frees its memory.", e)) return false;
    hp_model_unload(v->a->model);
    hp_buf_fmt(&m->text, "%s is unloaded.", title_of(now));
    return true;
}

// The path of a file on this computer. Network folders are refused: opening one sends the credentials of the user there.
static bool local_file(const char *want, char *out, size_t cap, hp_err *e) {
    bool remote = (want[0] == '/' || want[0] == '\\') && want[1] && strchr("/\\?", want[1]);
    bool whole = want[0] == '/' || (want[0] && want[1] == ':');
    if (remote || !whole || !hp_abspath(want, out, cap) || hp_starts(out, "//")) {
        return hp_fail(e, "bad_request", "%.300s is not the whole path of a file on this computer.", want);
    }
    return true;
}

// The name of an earlier picture, or the path of a PNG or JPEG.
static bool source(hp_desk *d, const char *want, hp_buf *b64, hp_err *e) {
    if (hp_starts(want, "picture-")) {
        hp_lock(&d->lock);
        int no = atoi(want + 8);
        for (int i = 0; i < KEPT; i++) if (no > 0 && d->kept[i].no == no) hp_buf_str(b64, d->kept[i].b64);
        hp_unlock(&d->lock);
        return b64->n || hp_fail(e, "not_found", "%.60s is not there any more. Only the last %d pictures are kept.", want, KEPT);
    }
    char path[1200];
    hp_buf raw = {0};
    int w, h;
    if (!local_file(want, path, sizeof path, e) || !hp_read_file(path, &raw, MAX_PICTURE, e)) return false;
    bool ok = hp_image_size(raw.p, raw.n, &w, &h);       // no other file ever leaves this function
    if (ok) hp_base64_add(b64, raw.p, raw.n);
    hp_buf_free(&raw);
    return ok || hp_fail(e, "bad_image", "%.300s is not a PNG or JPEG file.", want);
}

static bool picture(visit *v, const hp_json *args, const char *from, made *m, hp_err *e) {
    hp_app *a = v->a;
    const char *save = hp_jstr(args, "save_to", "");
    char path[1200] = "", dir[1200];
    hp_buf image = {0}, b = {0}, out = {0};
    if (from && !source(a->desk, from, &image, e)) return false;
    if (*save) {
        bool ok = local_file(save, path, sizeof path, e);
        hp_strcpy(dir, sizeof dir, path);
        char *cut = strrchr(dir, '/');
        if (cut) cut[1] = 0;
        size_t n = strlen(path);
        if (ok && (n < 5 || !hp_ieq(path + n - 4, ".png"))) ok = hp_fail(e, "bad_request", "save_to must end in .png.");
        if (ok && !hp_is_dir(dir)) ok = hp_fail(e, "not_found", "The folder %.300s does not exist.", dir);
        if (ok && hp_exists(path)) ok = hp_fail(e, "exists", "%.300s exists already. Choose another name.", path);
        char title[1300];
        hp_snprintf(title, sizeof title, "save a new picture as %s", path);
        if (!ok || !allowed(v, title, hp_jstr(args, "prompt", ""), e)) {
            hp_buf_free(&image);
            return false;
        }
    }
    static const char *const keys[] = {"prompt", "size", "seed", "loras"};
    hp_jw w = hp_jw_to(&b);
    hp_jw_obj(&w);
    for (size_t i = 0; i < HP_COUNT(keys); i++) {
        const hp_json *x = hp_jget(args, keys[i]);
        if (!x) continue;
        hp_jw_key(&w, keys[i]);
        hp_jw_value(&w, x);
    }
    if (from) hp_jw_kstr(&w, "image", hp_buf_cstr(&image));
    hp_jw_end(&w);
    hp_buf_free(&image);
    hp_json *body = hp_json_parse(b.p, b.n, e);
    hp_buf_free(&b);
    v->doing = "Making the picture";
    bool ok = body && hp_make(a, HP_IMAGE, body, alive, v, &out, e);
    hp_json_free(body);
    hp_json *made_of = ok ? hp_json_parse(out.p, out.n, e) : NULL;
    hp_buf_free(&out);
    const hp_json *list = hp_jget(made_of, "data"), *d = list ? list->child : NULL, *data = hp_jget(d, "b64_json");
    ok = ok && data && data->len;
    if (ok && path[0]) {
        hp_buf raw = {0};
        ok = hp_base64_decode(data->str, data->len, &raw) || hp_fail(e, "engine_failed", "The picture is damaged.");
        if (ok && hp_exists(path)) ok = hp_fail(e, "exists", "%.300s was created by something else in the meantime.", path);
        ok = ok && hp_write_file(path, raw.p, raw.n, e);
        hp_buf_free(&raw);
    }
    if (ok) {
        hp_desk *k = a->desk;
        hp_lock(&k->lock);
        int no = ++k->made, at = no % KEPT;
        free(k->kept[at].b64);
        k->kept[at].b64 = hp_strndup(data->str, data->len);
        k->kept[at].no = no;
        hp_unlock(&k->lock);
        hp_buf_add(&m->b64, data->str, data->len);
        hp_buf_fmt(&m->text, "picture-%d, %dx%d, seed %lld, made by %s. Use this name to edit it.", no, (int)hp_jint(d, "width", 0),
                   (int)hp_jint(d, "height", 0), (long long)hp_jint(d, "seed", 0), title_of(hp_jstr(made_of, "model", "")));
        if (path[0]) hp_buf_fmt(&m->text, " It is saved as %s", path);
    }
    hp_json_free(made_of);
    return ok;
}

static bool make_picture(visit *v, const hp_json *args, made *m, hp_err *e) {
    return picture(v, args, NULL, m, e);
}

static bool edit_picture(visit *v, const hp_json *args, made *m, hp_err *e) {
    const char *from = hp_jstr(args, "picture", "");
    return *from ? picture(v, args, from, m, e) : hp_fail(e, "bad_request", "picture is missing: the name of an earlier picture or the path of a file.");
}

#define TEXT(about) "{\"type\":\"string\",\"description\":\"" about "\"}"
#define COMMON "\"size\":" TEXT("One of the sizes that list_ais shows for this AI, or auto") ",\"seed\":{\"type\":\"integer\",\"minimum\":0,\"description\":\"The same seed and " \
    "description give the same picture\"},\"loras\":{\"type\":\"array\",\"maxItems\":4,\"items\":{\"type\":\"object\",\"properties\":{\"id\":" \
    TEXT("From list_ais. It must fit the loaded AI") ",\"strength\":{\"type\":\"number\",\"minimum\":-2,\"maximum\":2,\"default\":1}},\"required\":[\"id\"]}},\"save_to\":" \
    TEXT("Whole path of a new .png file on this computer. A person has to allow it")
static const struct tool {
    const char *name, *about, *schema;
    bool reads;                  // changes nothing
    bool (*run)(visit *v, const hp_json *args, made *m, hp_err *e);
} tools[] = {
    {"list_ais", "Lists the AIs and LoRAs that are installed in Hephaestus, and which AI is loaded. Only one AI is loaded at a time.",
     "{\"type\":\"object\",\"properties\":{}}", true, list_ais},
    {"load_ai", "Loads an installed AI, which unloads the one before. A person has to allow it. Takes from a few seconds to a few minutes.",
     "{\"type\":\"object\",\"properties\":{\"id\":" TEXT("From list_ais") "},\"required\":[\"id\"]}", false, load_ai},
    {"unload_ai", "Unloads the AI and frees its memory. A person has to allow it.", "{\"type\":\"object\",\"properties\":{}}", false, unload_ai},
    {"make_picture", "Makes a picture from a description with the image AI that is loaded.",
     "{\"type\":\"object\",\"properties\":{\"prompt\":" TEXT("What the picture shows") "," COMMON "},\"required\":[\"prompt\"]}", false, make_picture},
    {"edit_picture", "Changes a picture as described. Needs an image AI with can_edit_pictures.",
     "{\"type\":\"object\",\"properties\":{\"picture\":" TEXT("The name of an earlier picture, such as picture-1, or the whole path of a PNG or JPEG file on this computer")
     ",\"prompt\":" TEXT("What to change") "," COMMON "},\"required\":[\"picture\",\"prompt\"]}", false, edit_picture},
};

static void list_tools(hp_jw *w) {
    hp_jw_key(w, "tools");
    hp_jw_arr(w);
    for (size_t i = 0; i < HP_COUNT(tools); i++) {
        hp_jw_obj(w);
        hp_jw_kstr(w, "name", tools[i].name);
        hp_jw_kstr(w, "description", tools[i].about);
        hp_jw_key(w, "inputSchema");
        hp_json *schema = hp_json_parse(tools[i].schema, strlen(tools[i].schema), NULL);
        hp_jw_value(w, schema);
        hp_json_free(schema);
        hp_jw_key(w, "annotations");
        hp_jw_obj(w);
        hp_jw_kbool(w, "readOnlyHint", tools[i].reads);
        hp_jw_kbool(w, "destructiveHint", false);
        hp_jw_kbool(w, "openWorldHint", false);
        hp_jw_end(w);
        hp_jw_end(w);
    }
    hp_jw_arr_end(w);
}

static void call_tool(visit *v, const hp_json *params) {
    const struct tool *t = NULL;
    for (size_t i = 0; i < HP_COUNT(tools); i++) if (!strcmp(tools[i].name, hp_jstr(params, "name", ""))) t = &tools[i];
    if (!t) {
        rpc_error(v->r, v->id, 200, -32602, "Unknown tool.");
        return;
    }
    if (!hp_sse_begin(v->r)) return;
    hp_err e = {0};
    made m = {0};
    v->last = hp_now_ms();
    bool ok = t->run(v, hp_jget(params, "arguments"), &m, &e);
    if (!ok && !e.msg[0]) hp_fail(&e, "stopped", "The request was stopped.");
    hp_buf b = {0};
    hp_jw w = reply_begin(&b, v->id);
    hp_jw_key(&w, "result");
    hp_jw_obj(&w);
    hp_jw_key(&w, "content");
    hp_jw_arr(&w);
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "type", "text");
    hp_jw_kstr(&w, "text", ok ? hp_buf_cstr(&m.text) : e.msg);
    hp_jw_end(&w);
    if (ok && m.b64.n) {
        hp_jw_obj(&w);
        hp_jw_kstr(&w, "type", "image");
        hp_jw_kstr(&w, "data", hp_buf_cstr(&m.b64));
        hp_jw_kstr(&w, "mimeType", "image/png");
        hp_jw_end(&w);
    }
    hp_jw_arr_end(&w);
    hp_jw_kbool(&w, "isError", !ok);
    hp_jw_end(&w);
    hp_jw_end(&w);
    if (hp_sse_send(v->r, b.p, b.n)) hp_sse_end(v->r);
    hp_buf_free(&b);
    hp_buf_free(&m.text);
    hp_buf_free(&m.b64);
}

// ---- the protocol ---------------------------------------------------------

static void hello(hp_jw *w, const hp_json *params) {
    static const char *const versions[] = {"2025-06-18", "2025-11-25", "2025-03-26"};      // the first one for clients with another one
    const char *want = hp_jstr(params, "protocolVersion", ""), *use = versions[0];
    for (size_t i = 0; i < HP_COUNT(versions); i++) if (!strcmp(want, versions[i])) use = versions[i];
    hp_jw_kstr(w, "protocolVersion", use);
    hp_jw_key(w, "capabilities");
    hp_jw_obj(w);
    hp_jw_key(w, "tools");
    hp_jw_obj(w);
    hp_jw_end(w);
    hp_jw_end(w);
    hp_jw_key(w, "serverInfo");
    hp_jw_obj(w);
    hp_jw_kstr(w, "name", "hephaestus");
    hp_jw_kstr(w, "version", HP_VERSION);
    hp_jw_end(w);
    hp_jw_kstr(w, "instructions", "Hephaestus runs AIs on this computer. Begin with list_ais. Pictures need an image AI that is loaded. Loading and unloading an AI and "
               "saving files wait until a person has allowed them in the admin screen, so tell the user to look there.");
}

void hp_mcp_serve(hp_app *a, hp_req *r, const hp_req_info *info) {
    hp_json *j = hp_json_parse(info->body, info->body_len, NULL);
    const char *method = hp_jstr(j, "method", NULL), *agent = hp_req_header(r, "User-Agent");
    const hp_json *id = hp_jget(j, "id"), *params = hp_jget(j, "params");
    visit v = {.a = a, .r = r, .id = id, .token = hp_jget(hp_jget(params, "_meta"), "progressToken")};
    // What a client says about itself is shown to a person: only plain letters
    hp_strcpy(v.who, sizeof v.who, agent && *agent ? agent : "A program without a name");
    for (char *c = v.who; *c; c++) if (*c < ' ' || *c > '~') *c = '?';
    if (!j) rpc_error(r, NULL, 400, -32700, "This is not JSON.");
    else if (j->type != HP_JOBJ || (id && id->type != HP_JSTR && id->type != HP_JNUM)) rpc_error(r, NULL, 400, -32600, "Send one JSON-RPC message at a time.");
    else if (!id || !method) hp_reply(r, 202, "application/json", "", 0);       // a notification or an answer, nothing to say to it
    else if (!strcmp(method, "tools/call")) call_tool(&v, params);
    else {
        bool first = !strcmp(method, "initialize"), list = !strcmp(method, "tools/list");
        if (!first && !list && strcmp(method, "ping") != 0) rpc_error(r, id, 200, -32601, "Method not found");
        else {
            hp_buf b = {0};
            hp_jw w = reply_begin(&b, id);
            hp_jw_key(&w, "result");
            hp_jw_obj(&w);
            if (first) hello(&w, params);
            else if (list) list_tools(&w);
            hp_jw_end(&w);
            hp_jw_end(&w);
            hp_reply_json(r, 200, &b);
            hp_buf_free(&b);
        }
    }
    hp_json_free(j);
}
