#include "app.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "contexts.h"
#include "engine_build.h"
#include "prompt.h"

#define CTX_MIN 2048
#define CTX_MAX 262144

// ---- configuration --------------------------------------------------------

static const char *const last_keys[HP_KINDS] = {"last_model", "last_image", "last_video"};     // in the file

static void defaults(hp_app *a) {
    static const hp_mode modes[HP_N_MODES] = {
        {"chat", "Chat", HP_CHAT, NULL, "general.md", "low", -1, 4096},
        {"code", "Code", HP_CHAT, NULL, "coding.md", "high", -1, 16384},
        {"image", "Image", HP_IMAGE, NULL, "", "", -1, 0},
        {"video", "Video", HP_VIDEO, NULL, "", "", -1, 0},
        {"music", "Music", HP_KINDS, "Planned: ACE-Step 1.5.", "", "", -1, 0},       // no kind yet
    };
    memcpy(a->modes, modes, sizeof modes);
    a->opts = (hp_load_opts){.ctx = 16384, .vram_reserve_mib = 1024, .draft_tokens = -1, .memory = HP_LIGHT};
}

typedef struct range {
    const char *key;
    int low, high;
} range;
static const range R_CTX = {"ctx", CTX_MIN, CTX_MAX}, R_RESERVE = {"vram_reserve_mib", 256, 65536}, R_DRAFT = {"draft_tokens", -1, 4},
                   R_THREADS = {"threads", 0, 256}, R_IDLE = {"idle_unload_min", 0, 1440}, R_MAX = {"max_tokens", 16, 131072};

static bool get_int(const hp_json *j, const range *r, int *v, hp_err *e) {
    const hp_json *x = hp_jget(j, r->key);
    if (!x) return true;
    if (x->type != HP_JNUM || x->num != floor(x->num) || !(x->num >= r->low && x->num <= r->high)) {
        return hp_fail(e, "bad_setting", "%s must be a whole number from %d to %d.", r->key, r->low, r->high);
    }
    *v = (int)x->num;
    return true;
}

static bool set_settings(const hp_json *j, hp_load_opts *o, int *idle, hp_err *e) {
    const hp_json *mem = hp_jget(j, "memory");
    if (mem) {
        const char *s = mem->type == HP_JSTR ? mem->str : "";
        int i = 0;
        while (i < HP_MEMORY_MODES && strcmp(s, hp_memory_names[i]) != 0) i++;
        if (i == HP_MEMORY_MODES) return hp_fail(e, "bad_setting", "memory must be light, balanced or fast.");
        o->memory = i;
    }
    return get_int(j, &R_CTX, &o->ctx, e) && get_int(j, &R_RESERVE, &o->vram_reserve_mib, e) &&
           get_int(j, &R_DRAFT, &o->draft_tokens, e) && get_int(j, &R_THREADS, &o->threads, e) && get_int(j, &R_IDLE, idle, e);
}

static bool set_mode(const hp_json *j, hp_mode *m, hp_err *e) {
    const hp_json *c = hp_jget(j, "context_id"), *f = hp_jget(j, "effort"), *t = hp_jget(j, "temperature");
    if (c && c->type == HP_JNULL) m->context_id[0] = 0;
    else if (c) {
        if (c->type != HP_JSTR || !hp_context_id_ok(c->str)) return hp_fail(e, "bad_setting", "This is not the name of a master context.");
        hp_strcpy(m->context_id, sizeof m->context_id, c->str);
    }
    if (f) {
        if (f->type != HP_JSTR || !hp_effort_valid(f->str)) return hp_fail(e, "bad_setting", "effort must be off, low, high or xhigh.");
        hp_strcpy(m->effort, sizeof m->effort, f->str);
    }
    if (t && t->type == HP_JNULL) m->temperature = -1;
    else if (t) {
        if (t->type != HP_JNUM || !(t->num >= 0 && t->num <= 2)) return hp_fail(e, "bad_setting", "temperature must be from 0 to 2.");
        m->temperature = t->num;
    }
    return get_int(j, &R_MAX, &m->max_tokens, e);
}

static void settings_json(const hp_app *a, hp_jw *w) {
    hp_jw_obj(w);
    hp_jw_kint(w, "ctx", a->opts.ctx);
    hp_jw_kstr(w, "memory", hp_memory_names[a->opts.memory]);
    hp_jw_kint(w, "vram_reserve_mib", a->opts.vram_reserve_mib);
    hp_jw_kint(w, "draft_tokens", a->opts.draft_tokens);
    hp_jw_kint(w, "threads", a->opts.threads);
    hp_jw_kint(w, "idle_unload_min", a->idle_unload_min);
    hp_jw_end(w);
}

static void mode_json(const hp_mode *m, const char *default_id, hp_jw *w) {
    hp_jw_obj(w);
    hp_jw_kstr(w, "id", m->id);
    hp_jw_kstr(w, "name", m->name);
    hp_jw_kstr(w, "kind", m->kind < HP_KINDS ? hp_kind_names[m->kind] : NULL);
    hp_jw_kbool(w, "available", !m->note);
    hp_jw_kstr(w, "note", m->note);
    if (default_id) hp_jw_kstr(w, "default_model_id", *default_id ? default_id : NULL);
    if (m->kind == HP_CHAT) {
        hp_jw_kstr(w, "context_id", m->context_id[0] ? m->context_id : NULL);
        hp_jw_kstr(w, "effort", m->effort);
        hp_jw_key(w, "temperature");
        if (m->temperature >= 0) hp_jw_num(w, m->temperature);
        else hp_jw_null(w);
        hp_jw_kint(w, "max_tokens", m->max_tokens);
    }
    hp_jw_end(w);
}

// a->lock is held.
static bool save_config(hp_app *a, hp_err *e) {
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "mode", a->modes[a->mode].id);
    hp_jw_key(&w, "modes");
    hp_jw_arr(&w);
    for (int i = 0; i < HP_N_MODES; i++) if (a->modes[i].kind == HP_CHAT) mode_json(&a->modes[i], NULL, &w);
    hp_jw_arr_end(&w);
    hp_jw_key(&w, "settings");
    settings_json(a, &w);
    // the usual folder is not written down, so that the program folder can be moved
    char usual[1100];
    hp_snprintf(usual, sizeof usual, "%s/contexts", a->root);
    hp_jw_kstr(&w, "contexts_dir", strcmp(a->contexts_dir, usual) ? a->contexts_dir : NULL);
    for (int k = 0; k < HP_KINDS; k++) hp_jw_kstr(&w, last_keys[k], a->last_model[k][0] ? a->last_model[k] : NULL);
    hp_jw_end(&w);
    hp_buf_ch(&b, '\n');
    bool ok = hp_write_file(a->config_path, b.p, b.n, e);
    hp_buf_free(&b);
    return ok;
}

// Applies the members of j one by one, to a mode or else to the settings, so that a bad one does not take the others with it.
static void load_each(hp_app *a, const hp_json *j, hp_mode *m) {
    if (!j || j->type != HP_JOBJ) return;
    HP_JEACH(it, j) {
        hp_json value = *it, alone = {.type = HP_JOBJ, .child = &value, .len = 1};
        hp_err e = {0};
        value.next = NULL;
        bool ok = m ? set_mode(&alone, m, &e) : set_settings(&alone, &a->opts, &a->idle_unload_min, &e);
        if (!ok) hp_log(HP_LOG_WARN, "%s: %s Using the default.", a->config_path, e.msg);
    }
}

// A value that is out of range keeps its default: a damaged file must not stop the server.
static void load_config(hp_app *a) {
    hp_buf b = {0};
    if (!hp_read_file(a->config_path, &b, 1 << 20, NULL)) return;
    hp_err e = {0};
    hp_json *j = hp_json_parse(hp_buf_cstr(&b), b.n, &e);
    if (!j) hp_log(HP_LOG_WARN, "%s: %s. Using the default settings.", a->config_path, e.msg);
    load_each(a, hp_jget(j, "settings"), NULL);
    HP_JEACH(it, hp_jget(j, "modes")) {
        for (int i = 0; i < HP_N_MODES; i++) {
            if (a->modes[i].kind == HP_CHAT && !strcmp(a->modes[i].id, hp_jstr(it, "id", ""))) load_each(a, it, &a->modes[i]);
        }
    }
    for (int i = 0; i < HP_N_MODES; i++) if (!a->modes[i].note && !strcmp(a->modes[i].id, hp_jstr(j, "mode", ""))) a->mode = i;
    const char *contexts = hp_jstr(j, "contexts_dir", NULL);
    if (contexts && *contexts && strlen(contexts) < sizeof a->contexts_dir) {
        hp_strcpy(a->contexts_dir, sizeof a->contexts_dir, contexts);
    } else if (contexts) {
        hp_log(HP_LOG_WARN, "%s: Invalid contexts folder. Using the default.", a->config_path);
    }
    for (int k = 0; k < HP_KINDS; k++) hp_strcpy(a->last_model[k], sizeof a->last_model[k], hp_jstr(j, last_keys[k], ""));
    hp_json_free(j);
    hp_buf_free(&b);
}

// ---- GET /api/state -------------------------------------------------------

typedef struct engine {
    const char *name, *build, *library, *description, *install;
} engine;
static const engine CHAT_ENGINE = {"llama.cpp " HP_ENGINE_BUILD, HP_ENGINE_BUILD, "llama", "The AI engine", HP_INSTALL_CHAT},
                    MEDIA_ENGINE = {"stable-diffusion.cpp " HP_MEDIA_ENGINE_BUILD, HP_MEDIA_ENGINE_BUILD, "stable-diffusion",
                                    "The engine for images and videos", HP_INSTALL_MEDIA};

// Check the installation before evicting a working model. Only the worker may load the libraries.
static bool engine_ready(const engine *x, const char *dir, hp_err *e) {
    char path[1200];
    hp_buf f = {0};
    hp_snprintf(path, sizeof path, "%s/hephaestus-engine.json", dir);
    bool there = hp_read_file(path, &f, 65536, NULL);
    hp_json *j = there ? hp_json_parse(hp_buf_cstr(&f), f.n, NULL) : NULL;
    bool ok = !strcmp(hp_jstr(j, "build", ""), x->build);
    hp_json_free(j);
    hp_buf_free(&f);
#ifdef __APPLE__
    if (!there && x == &MEDIA_ENGINE) return hp_fail(e, "engine_missing", "Images and videos are not supported on macOS yet.");
#endif
    if (!there) return hp_fail(e, "engine_missing", "%s is not installed. Run %s.", x->description, x->install);
    if (!ok) return hp_fail(e, "engine_mismatch", "%s is another version. Run %s again.", x->description, x->install);
    const char *libs[] = {"ggml-base", "ggml", x->library};
    for (size_t i = 0; i < HP_COUNT(libs); i++) {
        hp_snprintf(path, sizeof path, "%s/" HP_DL_PREFIX "%s" HP_DL_EXT, dir, libs[i]);
        if (hp_file_size(path) <= 0) return hp_fail(e, "engine_missing", "%s is missing " HP_DL_PREFIX "%s" HP_DL_EXT ". Run %s again.",
                                                   x->description, libs[i], x->install);
    }
    return true;
}

static void engine_json(const engine *x, const char *dir, hp_jw *w) {
    hp_err e = {0};
    bool ok = engine_ready(x, dir, &e);
    hp_jw_obj(w);
    hp_jw_kbool(w, "ok", ok);
    hp_jw_kstr(w, "name", x->name);
    hp_jw_kstr(w, "dir", dir);
    hp_jw_kstr(w, "error", ok ? NULL : e.msg);
    hp_jw_end(w);
}

// Called under a->lock. Both the form and the load action must choose the same installed model.
static bool default_model(hp_app *a, hp_kind kind, char *id, size_t cap) {
    const char *last = a->last_model[kind];
    if (*last && hp_hf_find(a->hf, last, kind, id, cap) && hp_media_kind(id) == kind) return true;
    return hp_hf_find(a->hf, "", kind, id, cap);
}

static void state(hp_app *a, hp_req *r) {
    const hp_hardware *hw = hp_metrics_hardware(a->metrics);
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "version", HP_VERSION);
    hp_jw_key(&w, "hardware");
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "cpu", hw->cpu);
    hp_jw_kint(&w, "cpu_cores", hw->cores);
    hp_jw_kint(&w, "cpu_threads", hw->threads);
    hp_jw_kint(&w, "ram_total", (int64_t)hw->ram_total);
    hp_jw_kstr(&w, "gpu", hw->gpu[0] ? hw->gpu : NULL);
    hp_jw_key(&w, "vram_total");
    if (hw->vram_total) hp_jw_int(&w, (int64_t)hw->vram_total);
    else hp_jw_null(&w);
    hp_jw_key(&w, "disk_free");
    int64_t disk = hp_disk_free(a->models_dir);
    if (disk >= 0) hp_jw_int(&w, disk);
    else hp_jw_null(&w);
    hp_jw_kstr(&w, "models_dir", a->models_dir);
    hp_jw_end(&w);
    hp_jw_key(&w, "engine");
    engine_json(&CHAT_ENGINE, a->engine_dir, &w);
    hp_jw_key(&w, "media_engine");
    engine_json(&MEDIA_ENGINE, a->media_engine_dir, &w);

    hp_lock(&a->lock);
    char dir[1024];
    hp_strcpy(dir, sizeof dir, a->contexts_dir);
    hp_jw_kstr(&w, "mode", a->modes[a->mode].id);
    hp_jw_key(&w, "modes");
    hp_jw_arr(&w);
    char ids[HP_KINDS][300] = {{0}};
    for (int k = 0; k < HP_KINDS; k++) if (!default_model(a, (hp_kind)k, ids[k], sizeof ids[k])) ids[k][0] = 0;
    for (int i = 0; i < HP_N_MODES; i++) {
        hp_kind k = a->modes[i].kind;
        mode_json(&a->modes[i], k < HP_KINDS ? ids[k] : "", &w);
    }
    hp_jw_arr_end(&w);
    hp_jw_key(&w, "settings");
    settings_json(a, &w);
    hp_jw_key(&w, "bench");
    hp_bench_json(a, &w);
    hp_unlock(&a->lock);

    hp_jw_key(&w, "worker");
    hp_model_state(a->model, &w);
    hp_jw_key(&w, "models");
    hp_hf_models(a->hf, &w);
    hp_jw_key(&w, "downloads");
    hp_hf_downloads(a->hf, &w);
    hp_jw_key(&w, "media");
    hp_hf_media(a->hf, &w);
    hp_jw_key(&w, "loras");
    hp_hf_loras(a->hf, &w);
    hp_jw_key(&w, "contexts");
    hp_contexts_json(dir, &w);
    hp_jw_key(&w, "approvals");
    hp_desk_json(a->desk, &w);
    hp_jw_end(&w);
    hp_reply_json(r, 200, &b);
    hp_buf_free(&b);
}

// ---- actions --------------------------------------------------------------

typedef bool (*action)(hp_app *a, const hp_json *body, hp_jw *out, hp_err *e);

static bool do_mode(hp_app *a, const hp_json *j, hp_jw *out, hp_err *e) {
    const char *id = hp_jstr(j, "mode", "");
    hp_lock(&a->lock);
    int k = -1;
    for (int i = 0; i < HP_N_MODES; i++) if (!strcmp(a->modes[i].id, id)) k = i;
    bool ok = k >= 0 && !a->modes[k].note;
    if (k < 0) hp_fail(e, "bad_request", "Unknown mode \"%.40s\".", id);
    else if (!ok) hp_fail(e, "mode_not_available", "%s is not available. %s", a->modes[k].name, a->modes[k].note);
    else {
        int before = a->mode;
        a->mode = k;
        if (!(ok = save_config(a, e))) a->mode = before;
    }
    hp_unlock(&a->lock);
    return ok;
}

static bool do_mode_settings(hp_app *a, const hp_json *j, hp_jw *out, hp_err *e) {
    const char *id = hp_jstr(j, "mode", "");
    bool ok = false;
    hp_fail(e, "bad_request", "Unknown mode \"%.40s\".", id);
    hp_lock(&a->lock);
    for (int i = 0; i < HP_N_MODES; i++) {
        hp_mode m = a->modes[i];
        if (strcmp(m.id, id) != 0) continue;
        if (m.note) hp_fail(e, "mode_not_available", "%s is not available. %s", m.name, m.note);
        else if (m.kind != HP_CHAT) hp_fail(e, "bad_setting", "%s has no settings.", m.name);
        else if (set_mode(j, &m, e)) {
            if (hp_jget(j, "context_id") && m.context_id[0]) {
                char path[1200];
                hp_snprintf(path, sizeof path, "%s/%s", a->contexts_dir, m.context_id);
                if (!hp_exists(path)) {
                    hp_fail(e, "not_found", "The master context %s does not exist.", m.context_id);
                    break;
                }
            }
            hp_mode before = a->modes[i];
            a->modes[i] = m;
            if (!(ok = save_config(a, e))) a->modes[i] = before;
        }
        break;
    }
    hp_unlock(&a->lock);
    return ok;
}

static bool do_settings(hp_app *a, const hp_json *j, hp_jw *out, hp_err *e) {
    hp_lock(&a->lock);
    hp_load_opts o = a->opts, before = o;
    int idle = a->idle_unload_min, idle_before = idle;
    bool ok = set_settings(j, &o, &idle, e);
    if (ok) {
        a->opts = o;
        a->idle_unload_min = idle;
        ok = save_config(a, e);
        if (!ok) {
            a->opts = before;
            a->idle_unload_min = idle_before;
        }
    }
    if (ok) hp_model_settings(a->model, &o, idle * INT64_C(60000));
    hp_unlock(&a->lock);
    return ok;
}

// want NULL: for the active mode, the one that was used last, or if that is gone, the first one.
static bool load(hp_app *a, const char *want, hp_err *e) {
    char id[300], file[1200];
    if (want && !*want) want = NULL;
    hp_lock(&a->lock);
    hp_kind kind = a->modes[a->mode].kind;
    bool found = want ? hp_hf_find(a->hf, want, kind, id, sizeof id) : default_model(a, kind, id, sizeof id);
    if (!found) {
        hp_unlock(&a->lock);
        if (want) return hp_fail(e, "model_not_found", "%.300s is not installed.", want);
        return hp_fail(e, "no_model", "No %s %s is installed. Download one first.", hp_kind_names[kind], kind == HP_CHAT ? "model" : "AI");
    }
    kind = hp_media_kind(id);
    if (!engine_ready(kind == HP_CHAT ? &CHAT_ENGINE : &MEDIA_ENGINE, kind == HP_CHAT ? a->engine_dir : a->media_engine_dir, e) ||
        !hp_hf_model_path(a->hf, id, file, sizeof file, e)) {
        hp_unlock(&a->lock);
        return false;
    }
    hp_model_load(a->model, id, file, &a->opts);
    hp_strcpy(a->last_model[kind], sizeof a->last_model[kind], id);
    save_config(a, NULL);
    hp_unlock(&a->lock);
    return true;
}

bool hp_app_load_last(hp_app *a, hp_err *e) {
    return load(a, NULL, e);
}

bool hp_app_load(hp_app *a, const char *id, hp_err *e) {
    return load(a, id, e);
}

static bool do_load(hp_app *a, const hp_json *j, hp_jw *out, hp_err *e) {
    return load(a, hp_jstr(j, "model_id", NULL), e);
}

static bool do_unload(hp_app *a, const hp_json *j, hp_jw *out, hp_err *e) {
    hp_model_unload(a->model);
    return true;
}

static bool do_delete(hp_app *a, const hp_json *j, hp_jw *out, hp_err *e) {
    const char *id = hp_jstr(j, "model_id", "");
    // Exclude explicit loads, and disable an idle worker's automatic wake before moving its files.
    hp_lock(&a->lock);
    bool ok = hp_model_forget(a->model, id) ? hp_hf_delete(a->hf, id, e) :
              hp_fail(e, "model_in_use", "This model is loaded. Unload it first.");
    hp_unlock(&a->lock);
    return ok;
}

static bool do_download(hp_app *a, const hp_json *j, hp_jw *out, hp_err *e) {
    const char *id = hp_jstr(j, "id", ""), *what = hp_jstr(j, "action", "");
    if (!strcmp(what, "start")) return hp_hf_start(a->hf, id, e);
    if (!strcmp(what, "pause")) return hp_hf_pause(a->hf, id, e);
    if (!strcmp(what, "cancel")) return hp_hf_cancel(a->hf, id, e);
    return hp_fail(e, "bad_request", "action must be start, pause or cancel.");
}

static bool do_bench(hp_app *a, const hp_json *j, hp_jw *out, hp_err *e) {
    return hp_bench_start(a, j, e);
}

static bool do_bench_cancel(hp_app *a, const hp_json *j, hp_jw *out, hp_err *e) {
    hp_bench_cancel(a);
    return true;
}

static bool do_context_save(hp_app *a, const hp_json *j, hp_jw *out, hp_err *e) {
    const hp_json *text = hp_jget(j, "text"), *expect = hp_jget(j, "expect_modified_ms");
    if (!text || text->type != HP_JSTR || !expect) return hp_fail(e, "bad_request", "text and expect_modified_ms are required.");
    char dir[1024];
    int64_t mtime = 0;
    hp_lock(&a->lock);       // also keeps two saves of the same file apart
    hp_strcpy(dir, sizeof dir, a->contexts_dir);
    bool ok = hp_context_save(dir, hp_jstr(j, "id", ""), text->str, text->len, hp_jint(j, "expect_modified_ms", -1), &mtime, e);
    hp_unlock(&a->lock);
    if (ok) hp_jw_kint(out, "modified_ms", mtime);
    return ok;
}

static bool do_context_dir(hp_app *a, const hp_json *j, hp_jw *out, hp_err *e) {
    char path[1024];
    const char *want = hp_jstr(j, "path", "");
    // Network folders are refused: opening one sends this user's Windows credentials to that server. Hence the look at the
    // text first. Windows takes both slashes for the same, and \??\ is another way to write \\.
    bool remote = (want[0] == '/' || want[0] == '\\') && want[1] && strchr("/\\?", want[1]);
    bool there = !remote && want[0] && hp_abspath(want, path, sizeof path);
    if (remote || (there && hp_starts(path, "//"))) {
        return hp_fail(e, "not_a_folder", "Folders on other computers cannot be used. Choose a folder on this computer.");
    }
    if (!there || !hp_is_dir(path)) return hp_fail(e, "not_a_folder", "This folder does not exist on this computer: %.300s", want);
    char before[sizeof a->contexts_dir];
    hp_lock(&a->lock);
    hp_strcpy(before, sizeof before, a->contexts_dir);
    hp_strcpy(a->contexts_dir, sizeof a->contexts_dir, path);
    bool ok = save_config(a, e);
    if (!ok) hp_strcpy(a->contexts_dir, sizeof a->contexts_dir, before);
    hp_unlock(&a->lock);
    return ok;
}

static bool do_approval(hp_app *a, const hp_json *j, hp_jw *out, hp_err *e) {
    const hp_json *allow = hp_jget(j, "allow");
    if (!allow || allow->type != HP_JBOOL) return hp_fail(e, "bad_request", "allow must be true or false.");
    return hp_desk_answer(a->desk, hp_jint(j, "id", 0), allow->b, e);
}

static const struct { const char *path; action run; } actions[] = {
    {"/api/mode", do_mode},
    {"/api/mode/settings", do_mode_settings},
    {"/api/settings", do_settings},
    {"/api/model/load", do_load},
    {"/api/model/unload", do_unload},
    {"/api/model/delete", do_delete},
    {"/api/downloads", do_download},
    {"/api/bench", do_bench},
    {"/api/bench/cancel", do_bench_cancel},
    {"/api/contexts/save", do_context_save},
    {"/api/contexts/dir", do_context_dir},
    {"/api/approvals", do_approval},
};

static void act(hp_app *a, hp_req *r, const hp_req_info *info, action run) {
    hp_err e = {0};
    hp_buf b = {0};
    hp_json *body = hp_json_parse(info->body, info->body_len, &e);
    if (body && body->type != HP_JOBJ) hp_fail(&e, "bad_request", "The body must be a JSON object.");
    hp_jw w = hp_jw_to(&b);
    hp_jw_obj(&w);
    hp_jw_kbool(&w, "ok", true);
    bool ok = body && body->type == HP_JOBJ && run(a, body, &w, &e);
    hp_jw_end(&w);
    if (ok) hp_reply_json(r, 200, &b);
    else hp_reply_err(r, &e);
    hp_json_free(body);
    hp_buf_free(&b);
}

// ---- other GET requests ---------------------------------------------------

static void get_metrics(hp_app *a, hp_req *r) {
    char after[32] = "0";
    hp_req_query(r, "after", after, sizeof after);
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_jw_obj(&w);
    hp_jw_key(&w, "samples");
    hp_metrics_json(a->metrics, strtoll(after, NULL, 10), &w);
    hp_jw_end(&w);
    hp_reply_json(r, 200, &b);
    hp_buf_free(&b);
}

static void get_repo(hp_app *a, hp_req *r) {
    char repo[256] = "";
    hp_err e = {0};
    hp_buf b = {0};
    hp_req_query(r, "repo", repo, sizeof repo);
    hp_jw w = hp_jw_to(&b);
    if (hp_hf_repo(a->hf, repo, &w, &e)) hp_reply_json(r, 200, &b);
    else hp_reply_err(r, &e);
    hp_buf_free(&b);
}

static void get_context(hp_app *a, hp_req *r) {
    char id[512] = "", dir[1024];
    hp_err e = {0};
    hp_buf text = {0}, b = {0};
    int64_t mtime = 0;
    hp_req_query(r, "id", id, sizeof id);
    hp_lock(&a->lock);
    hp_strcpy(dir, sizeof dir, a->contexts_dir);
    hp_unlock(&a->lock);
    if (!hp_context_read(dir, id, &text, &mtime, &e)) hp_reply_err(r, &e);
    else {
        hp_jw w = hp_jw_to(&b);
        hp_jw_obj(&w);
        hp_jw_kstr(&w, "id", id);
        hp_jw_kstr(&w, "text", hp_buf_cstr(&text));
        hp_jw_kint(&w, "modified_ms", mtime);
        hp_jw_end(&w);
        hp_reply_json(r, 200, &b);
    }
    hp_buf_free(&text);
    hp_buf_free(&b);
}

static void get_v1_models(hp_app *a, hp_req *r) {
    char id[300];
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "object", "list");
    hp_jw_key(&w, "data");
    hp_jw_arr(&w);
    if (hp_model_offered(a->model, id, sizeof id)) {
        hp_jw_obj(&w);
        hp_jw_kstr(&w, "id", id);
        hp_jw_kstr(&w, "object", "model");
        hp_jw_kint(&w, "created", 0);
        hp_jw_kstr(&w, "owned_by", "local");
        hp_jw_end(&w);
    }
    hp_jw_arr_end(&w);
    hp_jw_end(&w);
    hp_reply_json(r, 200, &b);
    hp_buf_free(&b);
}

void hp_app_handle(hp_req *r, const hp_req_info *info, void *app) {
    hp_app *a = app;
    const char *p = info->path;
    if (!strcmp(info->method, "POST")) {
        if (!strcmp(p, "/v1/chat/completions")) {
            hp_chat_completions(a, r, info);
            return;
        }
        if (!strcmp(p, "/mcp")) {
            hp_mcp_serve(a, r, info);
            return;
        }
        bool image = !strcmp(p, "/v1/images/generations");
        if (image || !strcmp(p, "/v1/videos/generations")) {
            hp_generations(a, r, info, image ? HP_IMAGE : HP_VIDEO);
            return;
        }
        for (size_t i = 0; i < HP_COUNT(actions); i++) {
            if (!strcmp(p, actions[i].path)) {
                act(a, r, info, actions[i].run);
                return;
            }
        }
    } else if (!strcmp(info->method, "GET")) {
        if (!strcmp(p, "/api/state")) { state(a, r); return; }
        if (!strcmp(p, "/api/metrics")) { get_metrics(a, r); return; }
        if (!strcmp(p, "/api/hf/repo")) { get_repo(a, r); return; }
        if (!strcmp(p, "/api/contexts/file")) { get_context(a, r); return; }
        if (!strcmp(p, "/v1/models")) { get_v1_models(a, r); return; }
        if (!strcmp(p, "/")) p = "/index.html";
        for (const hp_ui_file *f = hp_ui_files; f->path; f++) {
            if (!strcmp(p, f->path)) {
                hp_reply(r, 200, f->type, f->data, f->n);
                return;
            }
        }
    }
    if (!strcmp(p, "/mcp")) hp_reply_error(r, 405, "not_supported", "This address takes MCP messages as POST requests.");
    else hp_reply_error(r, 404, "not_found", "There is nothing at this address.");
}

// ---- start and end --------------------------------------------------------

hp_app *hp_app_open(const hp_app_cfg *cfg, hp_err *e) {
    hp_app *a = hp_alloc(sizeof *a);
    hp_mutex_init(&a->lock);
    if (!*cfg->root || !hp_abspath(cfg->root, a->root, sizeof a->root) || !hp_is_dir(a->root)) {
        hp_fail(e, "not_found", "The folder %s does not exist.", cfg->root);
        goto fail;
    }
    // A truncated directory can name a different, existing folder. Fail before creating anything there.
    bool data_ok = cfg->data_dir ? *cfg->data_dir && hp_strcpy(a->data_dir, sizeof a->data_dir, cfg->data_dir)
                                 : hp_snprintf(a->data_dir, sizeof a->data_dir, "%s/data", a->root);
    char resolved[1024];
    const char *engines = cfg->engine_root ? resolved : a->root;
    if (!data_ok || (cfg->engine_root && (!*cfg->engine_root || !hp_abspath(cfg->engine_root, resolved, sizeof resolved))) ||
        !hp_snprintf(a->contexts_dir, sizeof a->contexts_dir, "%s/contexts", a->root) ||
        !hp_snprintf(a->engine_dir, sizeof a->engine_dir, "%s/engine", engines) ||
        !hp_snprintf(a->media_engine_dir, sizeof a->media_engine_dir, "%s/engine-media", engines)) {
        hp_fail(e, "bad_path", "The root, engine or data folder path is empty or too long.");
        goto fail;
    }
    char logs[1100], cache[1100], log[1200], made[1024];
    if (!hp_mkdirs(a->data_dir) || !hp_abspath(a->data_dir, made, sizeof made)) {
        hp_fail(e, "io", "The folder %s cannot be created.", a->data_dir);
        goto fail;
    }
    hp_strcpy(a->data_dir, sizeof a->data_dir, made);
    if (!hp_snprintf(a->models_dir, sizeof a->models_dir, "%s/models", a->data_dir)) {
        hp_fail(e, "bad_path", "The path of the models folder is too long.");
        goto fail;
    }
    hp_snprintf(a->config_path, sizeof a->config_path, "%s/config.json", a->data_dir);
    hp_snprintf(a->bench_path, sizeof a->bench_path, "%s/bench.json", a->data_dir);
    hp_snprintf(logs, sizeof logs, "%s/logs", a->data_dir);
    hp_snprintf(log, sizeof log, "%s/worker.log", logs);
    hp_snprintf(cache, sizeof cache, "%s/snapshots", a->data_dir);
    if (!hp_mkdirs(logs) || !hp_mkdirs(a->models_dir)) {
        hp_fail(e, "io", "The folders in %s cannot be created.", a->data_dir);
        goto fail;
    }
    defaults(a);
    load_config(a);
    hp_bench_open(a);
    if (!(a->hf = hp_hf_open(a->models_dir, e))) goto fail;
    a->model = hp_model_open(&(hp_model_cfg){a->engine_dir, a->media_engine_dir, cache, log});
    hp_model_settings(a->model, &a->opts, a->idle_unload_min * INT64_C(60000));
    a->metrics = hp_metrics_open(a->model);
    a->desk = hp_desk_open();
    return a;
fail:
    hp_app_close(a);
    return NULL;
}

void hp_app_shutdown(hp_app *a) {
    hp_hf_stop(a->hf);
    hp_desk_shutdown(a->desk);
    hp_model_shutdown(a->model);
}

void hp_app_close(hp_app *a) {
    if (!a) return;
    hp_desk_close(a->desk);
    hp_model_shutdown(a->model);
    if (a->bench_thread) hp_thread_join(a->bench_thread);
    hp_metrics_close(a->metrics);
    hp_model_close(a->model);
    if (a->hf) hp_hf_close(a->hf);
    hp_buf_free(&a->bench_results);
    hp_mutex_free(&a->lock);
    free(a);
}
