#include "model.h"

#include <stdlib.h>
#include <string.h>

#define MAX_CALLS 16

typedef enum { STOPPED, LOADING, READY, FAILED } mstate;
typedef enum { NOTHING, LOAD, UNLOAD } mwant;

typedef struct event {
    struct event *next;
    hp_json *json;
} event;

struct hp_call {
    hp_model *m;
    hp_call *next;           // queue order
    int64_t id;
    hp_kind kind;            // of the AI that it is for
    char expected[300];      // a model-specific request (media settings, benchmark)
    hp_buf line;
    bool sent, finished, lost;
    hp_err why;              // when lost
    event *head, *tail;
    uint64_t t_begin, t_sent;
};

struct hp_model {
    char engine_dir[1024], media_engine_dir[1024], cache_dir[1024], log_path[1024];
    hp_mutex lock;
    hp_cond changed;         // everything that somebody may wait for
    hp_thread *control;
    bool quit;

    mwant want;
    char want_id[300], want_file[1200];
    hp_load_opts want_opts;

    mstate state;
    double progress;
    hp_err error;
    char id[300], file[1200];
    hp_load_opts opts, now;        // of the model, and as they are set for the next one
    int draft_tokens, threads;     // what the worker uses
    hp_buf info;             // JSON text
    int64_t loaded_at;
    int64_t idle_ms;
    bool asleep;             // unloaded because nobody used it: the next call loads it again. Stays true until that has worked.
    uint64_t last_used;

    hp_proc *proc;
    hp_thread *reader;
    bool stopping;

    hp_call *calls;          // the first one is running or next
    int n_calls;
    int64_t last_id;

    const char *phase;
    uint64_t phase_no, tokens;
};

static void set_phase(hp_model *m, const char *phase) {
    if (m->phase != phase) {
        m->phase = phase;
        m->phase_no++;
        m->tokens = 0;
    }
}

// The model is gone: nobody will answer the calls that wait.
static void lose_calls(hp_model *m, const hp_err *why, bool only_sent) {
    for (hp_call *c = m->calls; c; c = c->next) {
        if (!c->finished && !c->lost && (c->sent || !only_sent)) {
            c->lost = true;
            c->why = *why;
        }
    }
}

static bool wrong_kind(hp_err *e, hp_kind has, bool ready, hp_kind need) {
    static const char *const names[HP_KINDS] = {"chat model", "image AI", "video AI"};
    return hp_fail(e, "wrong_model", "%s %s is %s. Load %s %s first.", has == HP_IMAGE ? "An" : "A", names[has],
                   ready ? "loaded" : "loading", need == HP_IMAGE ? "an" : "a", names[need]);
}

static void model_changed(hp_err *e) {
    hp_fail(e, "model_unloaded", "Another AI was loaded in the meantime. Send the request again.");
}

// ---- events from the worker -----------------------------------------------

static void take_event(hp_model *m, hp_json *j) {
    const char *ev = hp_jstr(j, "ev", "");
    hp_lock(&m->lock);
    if (m->stopping) {
        // What a worker says while it ends is not about the model that is wanted now.
    } else if (!strcmp(ev, "load")) {
        m->progress = hp_jnum(j, "progress", 0);
    } else if (!strcmp(ev, "ready")) {
        hp_buf_clear(&m->info);
        hp_jw w = hp_jw_to(&m->info);
        const hp_json *info = hp_jget(j, "info");
        if (info) hp_jw_value(&w, info);
        else hp_jw_null(&w);
        m->draft_tokens = (int)hp_jint(info, "draft_tokens", 0);
        m->threads = (int)hp_jint(info, "threads", 0);
        m->state = READY;
        m->loaded_at = hp_unix_ms();
        m->last_used = hp_now_ms();
        m->asleep = false;
        set_phase(m, "idle");
    } else if (!strcmp(ev, "fatal")) {
        m->state = FAILED;
        hp_strcpy(m->error.code, sizeof m->error.code, hp_jstr(j, "code", "failed"));
        hp_strcpy(m->error.msg, sizeof m->error.msg, hp_jstr(j, "message", "The model could not be loaded."));
    } else {
        int64_t id = hp_jint(j, "id", 0);
        hp_call *c = m->calls;
        while (c && c->id != id) c = c->next;
        bool over = !strcmp(ev, "done") || !strcmp(ev, "error");
        if (!strcmp(ev, "prompt")) {
            set_phase(m, "prompt");
            m->tokens = (uint64_t)hp_jint(j, "done", 0);
        } else if (!strcmp(ev, "text") || !strcmp(ev, "count")) {
            set_phase(m, "generate");
            m->tokens = (uint64_t)hp_jint(j, "n", 0);
        } else if (!strcmp(ev, "step") || !strcmp(ev, "file")) {
            set_phase(m, "draw");
        } else if (over) {
            set_phase(m, "idle");
            m->last_used = hp_now_ms();
        }
        if (c && !c->finished) {
            c->finished = over;
            event *e = hp_alloc(sizeof *e);
            e->json = j;
            if (c->tail) c->tail->next = e;
            else c->head = e;
            c->tail = e;
            j = NULL;
        }
    }
    hp_cond_broadcast(&m->changed);
    hp_unlock(&m->lock);
    hp_json_free(j);
}

static void read_worker(void *arg) {
    hp_model *m = arg;
    hp_buf line = {0};
    char *b = hp_alloc(65536);
    for (int64_t n; (n = hp_proc_read(m->proc, b, 65536)) > 0;) {
        const char *s = b, *end = b + n;
        for (const char *nl; (nl = memchr(s, '\n', (size_t)(end - s))) != NULL; s = nl + 1) {
            hp_buf_add(&line, s, (size_t)(nl - s));
            hp_json *j = hp_json_parse(hp_buf_cstr(&line), line.n, NULL);
            if (j) take_event(m, j);
            if (line.cap > 1 << 20) hp_buf_free(&line);     // a picture or video was in it, and nobody may ask for another one
            else hp_buf_clear(&line);
        }
        hp_buf_add(&line, s, (size_t)(end - s));
    }
    free(b);
    hp_buf_free(&line);
    int code = -1;
    hp_proc_wait(m->proc, 5000, &code);
    hp_lock(&m->lock);
    if (!m->stopping) {
        if (m->state != FAILED) {
            m->state = FAILED;
            hp_fail(&m->error, "worker_crashed", "The model process ended unexpectedly (code %d). See %s.", code, m->log_path);
            hp_log(HP_LOG_ERROR, "%s", m->error.msg);
        }
        set_phase(m, "idle");
        lose_calls(m, &m->error, false);
    }
    hp_cond_broadcast(&m->changed);
    hp_unlock(&m->lock);
}

// ---- the control thread starts and stops the worker -----------------------

// m->stopping was set in the same locked section that gave up on the worker, so that none of its events counts after that.
static void stop_worker(hp_model *m) {
    if (!m->proc) return;
    int code;
    hp_proc_close_stdin(m->proc);
    if (!hp_proc_wait(m->proc, 5000, &code)) hp_proc_kill(m->proc);
    hp_thread_join(m->reader);
    hp_lock(&m->lock);
    hp_proc *p = m->proc;
    m->proc = NULL;
    m->reader = NULL;
    m->stopping = false;
    hp_unlock(&m->lock);
    hp_proc_free(p);
}

static void start_worker(hp_model *m) {
    char exe[1200];
    hp_exe_path(exe, sizeof exe);
    const char *argv[] = {exe, "--worker", NULL};
    hp_remove(m->log_path);
    hp_err e = {0};
    hp_proc *p = hp_proc_start(argv, m->log_path, &e);
    if (p) {
        hp_kind kind = hp_media_kind(m->id);
        hp_buf b = {0};
        hp_jw w = hp_jw_to(&b);
        hp_jw_obj(&w);
        hp_jw_kstr(&w, "op", "load");
        if (kind != HP_CHAT) {
            hp_jw_kstr(&w, "kind", hp_kind_names[kind]);
            hp_jw_kstr(&w, "id", m->id);
        }
        hp_jw_kstr(&w, "engine", kind == HP_CHAT ? m->engine_dir : m->media_engine_dir);
        hp_jw_kstr(&w, "model", m->file);
        if (kind == HP_CHAT) {
            hp_jw_kstr(&w, "cache_dir", m->cache_dir);
            hp_jw_kint(&w, "ctx", m->opts.ctx);
            hp_jw_kint(&w, "draft_tokens", m->opts.draft_tokens);
        }
        hp_jw_kstr(&w, "memory", hp_memory_names[m->opts.memory]);
        hp_jw_kint(&w, "vram_reserve_mib", m->opts.vram_reserve_mib);
        hp_jw_kint(&w, "threads", m->opts.threads);
        hp_jw_end(&w);
        hp_buf_ch(&b, '\n');
        hp_proc_write(p, b.p, b.n);   // if this fails, the reader sees the end of the process
        hp_buf_free(&b);
    }
    hp_lock(&m->lock);
    m->proc = p;
    if (p) m->reader = hp_thread_start(read_worker, m);
    else {
        m->state = FAILED;
        m->error = e;
        lose_calls(m, &e, false);
        hp_cond_broadcast(&m->changed);
    }
    hp_unlock(&m->lock);
}

static void control(void *arg) {
    hp_model *m = arg;
    hp_lock(&m->lock);
    for (;;) {
        while (!m->quit && !m->want) {
            if (!m->idle_ms || m->state != READY || m->calls) {
                hp_cond_wait(&m->changed, &m->lock);
                continue;
            }
            int64_t left = m->idle_ms - (int64_t)(hp_now_ms() - m->last_used);
            if (left > 0) hp_cond_wait_ms(&m->changed, &m->lock, (uint32_t)left);
            else {
                hp_log(HP_LOG_INFO, "unloading the model, not used for %lld min", (long long)(m->idle_ms / 60000));
                m->want = UNLOAD;
                m->asleep = true;
            }
        }
        if (m->quit) break;
        mwant want = m->want;
        m->want = NOTHING;
        hp_err why;
        hp_fail(&why, "model_unloaded", "The model was unloaded.");
        lose_calls(m, &why, want == LOAD);
        if (want == LOAD) {
            hp_strcpy(m->id, sizeof m->id, m->want_id);
            hp_strcpy(m->file, sizeof m->file, m->want_file);
            m->opts = m->want_opts;
            m->state = LOADING;
            m->progress = 0;
            memset(&m->error, 0, sizeof m->error);
            // the calls that wait go to the new model, if it is one that can answer them
            hp_kind kind = hp_media_kind(m->id);
            for (hp_call *c = m->calls; c; c = c->next) {
                if (c->finished || c->lost) continue;
                if (c->kind != kind) wrong_kind(&c->why, kind, false, c->kind);
                else if (*c->expected && !hp_ieq(c->expected, m->id)) model_changed(&c->why);
                else continue;
                c->lost = true;
            }
        } else m->state = STOPPED;
        m->stopping = m->proc != NULL;
        set_phase(m, want == LOAD ? "load" : "idle");
        hp_cond_broadcast(&m->changed);
        hp_unlock(&m->lock);
        stop_worker(m);              // first, the new one needs the video memory
        if (want == LOAD) start_worker(m);
        hp_lock(&m->lock);
    }
    hp_err why;
    hp_fail(&why, "model_unloaded", "The server is closing.");
    lose_calls(m, &why, false);
    m->state = STOPPED;
    m->stopping = m->proc != NULL;
    hp_cond_broadcast(&m->changed);
    hp_unlock(&m->lock);
    stop_worker(m);
}

hp_model *hp_model_open(const hp_model_cfg *cfg) {
    hp_model *m = hp_alloc(sizeof *m);
    hp_strcpy(m->engine_dir, sizeof m->engine_dir, cfg->engine_dir);
    hp_strcpy(m->media_engine_dir, sizeof m->media_engine_dir, cfg->media_engine_dir);
    hp_strcpy(m->cache_dir, sizeof m->cache_dir, cfg->cache_dir);
    hp_strcpy(m->log_path, sizeof m->log_path, cfg->log_path);
    hp_mutex_init(&m->lock);
    hp_cond_init(&m->changed);
    m->phase = "idle";
    m->control = hp_thread_start(control, m);
    return m;
}

void hp_model_shutdown(hp_model *m) {
    if (!m || !m->control) return;
    hp_lock(&m->lock);
    m->quit = true;
    hp_cond_broadcast(&m->changed);
    hp_unlock(&m->lock);
    hp_thread_join(m->control);
    m->control = NULL;
}

void hp_model_close(hp_model *m) {
    if (!m) return;
    hp_model_shutdown(m);
    hp_buf_free(&m->info);
    hp_cond_free(&m->changed);
    hp_mutex_free(&m->lock);
    free(m);
}

void hp_model_load(hp_model *m, const char *id, const char *file, const hp_load_opts *o) {
    hp_lock(&m->lock);
    hp_strcpy(m->want_id, sizeof m->want_id, id);
    hp_strcpy(m->want_file, sizeof m->want_file, file);
    m->want_opts = *o;
    m->want = LOAD;
    m->asleep = false;
    hp_cond_broadcast(&m->changed);
    hp_unlock(&m->lock);
}

void hp_model_unload(hp_model *m) {
    hp_lock(&m->lock);
    m->want = UNLOAD;
    m->asleep = false;
    hp_cond_broadcast(&m->changed);
    hp_unlock(&m->lock);
}

void hp_model_settings(hp_model *m, const hp_load_opts *o, int64_t idle_ms) {
    hp_lock(&m->lock);
    m->now = *o;
    m->idle_ms = idle_ms;
    hp_cond_broadcast(&m->changed);
    hp_unlock(&m->lock);
}

// ---- state ----------------------------------------------------------------

static bool same_opts(const hp_load_opts *a, const hp_load_opts *b, hp_kind kind) {
    return a->vram_reserve_mib == b->vram_reserve_mib && a->threads == b->threads && a->memory == b->memory &&
           (kind != HP_CHAT || (a->ctx == b->ctx && a->draft_tokens == b->draft_tokens));
}

const char *const hp_memory_names[HP_MEMORY_MODES] = {"light", "balanced", "fast"};

void hp_model_state(hp_model *m, hp_jw *w) {
    hp_lock(&m->lock);
    mstate s = m->want == LOAD ? LOADING : m->want == UNLOAD ? STOPPED : m->state;
    int active = s == READY && m->calls && m->calls->sent && !m->calls->finished;
    static const char *const names[] = {"stopped", "loading", "ready", "failed"};
    const char *id = s == STOPPED && !m->asleep ? NULL : m->want == LOAD ? m->want_id : m->id;
    hp_kind kind = hp_media_kind(id ? id : "");
    hp_jw_obj(w);
    hp_jw_kstr(w, "state", active ? "busy" : names[s]);
    hp_jw_kbool(w, "asleep", (s == STOPPED || s == FAILED) && m->asleep);
    hp_jw_kstr(w, "model_id", id);
    hp_jw_kstr(w, "kind", id ? hp_kind_names[kind] : NULL);
    hp_jw_key(w, "progress");
    if (s == LOADING) hp_jw_num(w, m->want ? 0 : m->progress);
    else hp_jw_null(w);
    hp_jw_key(w, "error");
    if (s == FAILED) {
        hp_jw_obj(w);
        hp_jw_kstr(w, "code", m->error.code);
        hp_jw_kstr(w, "message", m->error.msg);
        hp_jw_end(w);
    } else hp_jw_null(w);
    hp_jw_kint(w, "active", active);
    hp_jw_kint(w, "queued", m->n_calls - active);
    hp_jw_key(w, "loaded_at");
    if (s == READY) hp_jw_int(w, m->loaded_at);
    else hp_jw_null(w);
    hp_jw_kbool(w, "reload_required", s == READY && !same_opts(&m->opts, &m->now, kind));
    hp_jw_key(w, "info");
    hp_json *info = s == READY ? hp_json_parse(hp_buf_cstr(&m->info), m->info.n, NULL) : NULL;
    if (info) hp_jw_value(w, info);
    else hp_jw_null(w);
    hp_json_free(info);
    hp_jw_end(w);
    hp_unlock(&m->lock);
}

// Upper and lower case are the same in an id, as in hf.c.
static bool in_use(const hp_model *m, const char *id) {
    return (m->want == LOAD && hp_ieq(m->want_id, id)) || ((m->state == LOADING || m->state == READY) && hp_ieq(m->id, id));
}

bool hp_model_uses(hp_model *m, const char *id) {
    hp_lock(&m->lock);
    bool yes = in_use(m, id);
    hp_unlock(&m->lock);
    return yes;
}

bool hp_model_offered(hp_model *m, char *id, size_t cap) {
    hp_lock(&m->lock);
    bool yes = m->want == LOAD || (m->want != UNLOAD && (m->state == LOADING || m->state == READY || m->asleep));
    hp_strcpy(id, cap, !yes ? "" : m->want == LOAD ? m->want_id : m->id);
    hp_unlock(&m->lock);
    return yes;
}

bool hp_model_forget(hp_model *m, const char *id) {
    hp_lock(&m->lock);
    bool ok = !in_use(m, id);
    if (ok && hp_ieq(m->id, id)) {
        m->asleep = false;
        if (m->state == FAILED && !m->want) {
            m->want = UNLOAD;
            hp_cond_broadcast(&m->changed);
        }
    }
    hp_unlock(&m->lock);
    return ok;
}

bool hp_model_loaded(hp_model *m, char *id, size_t cap, hp_load_opts *o) {
    hp_lock(&m->lock);
    bool yes = m->state == READY && !m->want;
    hp_strcpy(id, cap, yes ? m->id : "");
    if (o) {
        *o = m->opts;
        o->draft_tokens = m->draft_tokens;
        o->threads = m->threads;
    }
    hp_unlock(&m->lock);
    return yes;
}

void hp_model_sample_now(hp_model *m, hp_model_sample *out) {
    hp_lock(&m->lock);
    *out = (hp_model_sample){m->proc ? hp_proc_pid(m->proc) : 0, m->phase, m->tokens, m->phase_no};
    hp_unlock(&m->lock);
}

// ---- calls ----------------------------------------------------------------

hp_call *hp_call_begin(hp_model *m, hp_kind kind, const char *expected, const hp_buf *request, bool exclusive, hp_err *e) {
    hp_lock(&m->lock);
    const char *id = m->want == LOAD ? m->want_id : m->id;
    hp_kind has = hp_media_kind(id);
    bool wake = m->asleep && (m->state == STOPPED || m->state == FAILED) && !m->want && has == kind;
    bool there = wake || m->want == LOAD || (m->want != UNLOAD && (m->state == LOADING || m->state == READY));
    hp_call *c = NULL;
    if (m->quit) {
        hp_fail(e, "model_unloaded", "The server is closing.");
    } else if (!there) {
        if (m->state == FAILED && !m->want && has == kind) hp_fail(e, "no_model", "The model could not be loaded: %s", m->error.msg);
        else hp_fail(e, "no_model", "No %s %s is loaded. Load one first.", hp_kind_names[kind], kind == HP_CHAT ? "model" : "AI");
    } else if (has != kind) {
        wrong_kind(e, has, m->state == READY && !m->want, kind);
    } else if (expected && !hp_ieq(expected, id)) {
        model_changed(e);
    } else if (exclusive && m->calls) {
        hp_fail(e, "busy", "The model is answering another request.");
    } else if (m->n_calls >= MAX_CALLS) {
        hp_fail(e, "queue_full", "Too many requests are waiting. Try again in a moment.");
    } else {
        if (wake) {
            hp_strcpy(m->want_id, sizeof m->want_id, m->id);
            hp_strcpy(m->want_file, sizeof m->want_file, m->file);
            m->want_opts = m->now;
            m->want = LOAD;
            hp_cond_broadcast(&m->changed);
        }
        c = hp_alloc(sizeof *c);
        c->m = m;
        if (expected) hp_strcpy(c->expected, sizeof c->expected, expected);
        c->id = ++m->last_id;
        c->kind = kind;
        c->t_begin = hp_now_ms();
        hp_buf_add(&c->line, request->p, request->n);
        hp_buf_fmt(&c->line, ",\"id\":%lld}\n", (long long)c->id);
        hp_call **at = &m->calls;
        while (*at) at = &(*at)->next;
        *at = c;
        m->n_calls++;
    }
    hp_unlock(&m->lock);
    return c;
}

bool hp_call_next(hp_call *c, uint32_t ms, hp_json **ev, int *position, hp_err *e) {
    hp_model *m = c->m;
    uint64_t until = hp_now_ms() + ms;
    *ev = NULL;
    hp_lock(&m->lock);
    for (;;) {
        if (c->head) {
            event *x = c->head;
            if (!(c->head = x->next)) c->tail = NULL;
            *ev = x->json;
            free(x);
            break;
        }
        if (c->lost) {
            if (e) *e = c->why;
            hp_unlock(&m->lock);
            return false;
        }
        if (!c->sent && m->calls == c && m->state == READY && !m->want && !m->stopping) {
            c->sent = true;
            c->t_sent = hp_now_ms();
            set_phase(m, c->kind == HP_CHAT ? "prompt" : "draw");
            // only the call whose turn it is writes, and the control thread frees proc only after marking the call lost
            hp_proc_write(m->proc, c->line.p, c->line.n);
            hp_buf_free(&c->line);
        }
        uint64_t now = hp_now_ms();
        if (now >= until) break;
        hp_cond_wait_ms(&m->changed, &m->lock, (uint32_t)(until - now));
    }
    int ahead = 0;
    for (hp_call *x = m->calls; x && x != c; x = x->next) ahead++;
    *position = c->sent ? 0 : ahead;
    hp_unlock(&m->lock);
    return true;
}

int64_t hp_call_queue_ms(const hp_call *c) {
    return c->t_sent ? (int64_t)(c->t_sent - c->t_begin) : 0;
}

void hp_call_end(hp_call *c) {
    if (!c) return;
    hp_model *m = c->m;
    hp_lock(&m->lock);
    if (c->sent && !c->finished && !c->lost) {
        char line[64];
        hp_snprintf(line, sizeof line, "{\"op\":\"cancel\",\"id\":%lld}\n", (long long)c->id);
        hp_proc_write(m->proc, line, strlen(line));
        // the next call may only start once the worker has stopped with this one
        while (!c->finished && !c->lost) hp_cond_wait(&m->changed, &m->lock);
    }
    hp_call **at = &m->calls;
    while (*at != c) at = &(*at)->next;
    *at = c->next;
    m->n_calls--;
    hp_cond_broadcast(&m->changed);
    hp_unlock(&m->lock);
    for (event *x = c->head, *next; x; x = next) {
        next = x->next;
        hp_json_free(x->json);
        free(x);
    }
    hp_buf_free(&c->line);
    free(c);
}
