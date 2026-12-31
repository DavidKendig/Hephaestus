#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "contexts.h"
#include "prompt.h"

int hp_status_of(const hp_err *e) {
    static const struct { const char *code; int status; } map[] = {
        {"bad_request", 400}, {"bad_json", 400}, {"bad_setting", 400}, {"bad_id", 400}, {"bad_repo", 400}, {"bad_context", 400}, {"bad_image", 400}, {"no_editing", 400},
        {"tools_not_allowed", 400}, {"not_a_folder", 400}, {"context_overflow", 400}, {"path_too_long", 400}, {"too_large", 413}, {"repo_gated", 403},
        {"not_found", 404}, {"repo_not_found", 404}, {"pack_not_found", 404}, {"model_not_found", 404}, {"download_not_found", 404}, {"approval_not_found", 404},
        {"no_model", 409}, {"wrong_model", 409}, {"busy", 409}, {"mode_not_available", 409}, {"model_in_use", 409}, {"file_in_use", 409},
        {"engine_missing", 409}, {"engine_mismatch", 409},
        {"changed_on_disk", 409}, {"exists", 409}, {"already_installed", 409}, {"model_damaged", 409}, {"queue_full", 429},
        {"engine_failed", 500}, {"network", 502}, {"model_unloaded", 503}, {"disk_full", 507},
    };
    for (size_t i = 0; i < HP_COUNT(map); i++) if (!strcmp(map[i].code, e->code)) return map[i].status;
    return 500;
}

void hp_reply_err(hp_req *r, const hp_err *e) {
    hp_reply_error(r, hp_status_of(e), e->code[0] ? e->code : "internal", "%s", e->msg[0] ? e->msg : "Something went wrong.");
}

void hp_sse_fail(hp_req *r, const hp_err *e) {
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_jw_obj(&w);
    hp_jw_key(&w, "error");
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "code", e->code);
    hp_jw_kstr(&w, "message", e->msg);
    hp_jw_end(&w);
    hp_jw_end(&w);
    hp_sse_send(r, b.p, b.n);
    hp_sse_send(r, "[DONE]", 6);
    hp_sse_end(r);
    hp_buf_free(&b);
}

// ---- request --------------------------------------------------------------

typedef struct chat {
    hp_app *app;
    hp_req *r;
    bool stream, progress, usage, began;
    char model[300], id[32];
    int64_t created;
    bool told_role;
    hp_buf out;                  // chunk under construction
    hp_buf content, reasoning;   // without streaming
} chat;

// The text of a message: a string, or an array of text parts. A NUL would cut the text off later, so it is dropped here.
static bool add_text(hp_jw *w, const hp_json *v, hp_err *e) {
    hp_buf t = {0};
    if (v && v->type == HP_JARR) {
        HP_JEACH(part, v) {
            if (strcmp(hp_jstr(part, "type", ""), "text") != 0) {
                hp_buf_free(&t);
                return hp_fail(e, "bad_request", "Only text is supported in messages, not \"%.40s\".", hp_jstr(part, "type", "?"));
            }
            const hp_json *s = hp_jget(part, "text");
            if (s && s->type == HP_JSTR) hp_buf_add(&t, s->str, s->len);
        }
    } else if (v && v->type == HP_JSTR) hp_buf_add(&t, v->str, v->len);
    else if (v && v->type != HP_JNULL) return hp_fail(e, "bad_request", "The content of a message must be text.");
    size_t n = 0;
    for (size_t i = 0; i < t.n; i++) if (t.p[i]) t.p[n++] = t.p[i];
    hp_jw_strn(w, n ? t.p : "", n);
    hp_buf_free(&t);
    return true;
}

static bool number_in(const hp_json *body, const char *key, double low, double high, hp_jw *w, bool whole, hp_err *e) {
    const hp_json *v = hp_jget(body, key);
    if (!v || v->type == HP_JNULL) return true;
    if (v->type != HP_JNUM || !(v->num >= low && v->num <= high)) {
        return hp_fail(e, "bad_request", "%s must be a number from %g to %g.", key, low, high);
    }
    if (whole) hp_jw_kint(w, key, (int64_t)v->num);
    else hp_jw_knum(w, key, v->num);
    return true;
}

static const char *effort_of(const char *s) {
    if (!strcmp(s, "none") || !strcmp(s, "minimal")) return "off";
    if (!strcmp(s, "medium")) return "high";
    return s;
}

// An AI on this server answers with text and nothing else. Whoever sends tools expects them to be used, so that is
// refused instead of ignored. Clients that send an empty list or "none" mean the same as this server.
bool hp_no_tools(const hp_json *body, hp_err *e) {
    static const char *const keys[] = {"tools", "functions", "tool_choice", "function_call", "web_search_options", "mcp_servers"};
    bool some = false;
    for (size_t i = 0; i < HP_COUNT(keys); i++) {
        const hp_json *v = hp_jget(body, keys[i]);
        if (!v || v->type == HP_JNULL || (v->type == HP_JARR && !v->child)) continue;
        if (v->type == HP_JSTR && (!strcmp(v->str, "none") || !strcmp(v->str, "auto"))) continue;   // says nothing without a list
        some = true;
    }
    HP_JEACH(m, hp_jget(body, "messages")) {
        const hp_json *calls = hp_jget(m, "tool_calls"), *call = hp_jget(m, "function_call");
        const char *role = hp_jstr(m, "role", "");
        if ((calls && calls->type != HP_JNULL && (calls->type != HP_JARR || calls->child)) ||
            (call && call->type != HP_JNULL) || !strcmp(role, "tool") || !strcmp(role, "function")) some = true;
    }
    return !some || hp_fail(e, "tools_not_allowed", "The AIs on this server cannot use tools or run code. Send the request without tools.");
}

// Translates the OpenAI request into one line for the worker, without the closing brace.
static bool build(hp_app *a, const hp_json *body, hp_buf *line, hp_err *e) {
    if (!hp_no_tools(body, e)) return false;
    const hp_json *messages = hp_jget(body, "messages");
    if (!messages || messages->type != HP_JARR || !messages->child) return hp_fail(e, "bad_request", "messages must be a list with at least one message.");

    hp_mode mode = {0};
    char dir[1024];
    const char *want = hp_jstr(body, "mode", NULL);
    hp_lock(&a->lock);
    // While Image or Video is active the chat model can still be loaded. Other programs then get the settings of Chat.
    int k = want ? -1 : a->modes[a->mode].kind == HP_CHAT ? a->mode : 0;
    for (int i = 0; want && i < HP_N_MODES; i++) if (!strcmp(a->modes[i].id, want)) k = i;
    if (k >= 0) mode = a->modes[k];
    hp_strcpy(dir, sizeof dir, a->contexts_dir);
    hp_unlock(&a->lock);
    if (k < 0) return hp_fail(e, "bad_request", "Unknown mode \"%.40s\".", want);
    if (mode.note) return hp_fail(e, "mode_not_available", "%s is not available. %s", mode.name, mode.note);
    if (mode.kind != HP_CHAT) return hp_fail(e, "bad_request", "mode must be chat or code.");

    const char *effort = effort_of(hp_jstr(body, "reasoning_effort", mode.effort));
    if (!hp_effort_valid(effort)) return hp_fail(e, "bad_request", "reasoning_effort must be off, low, high or xhigh.");

    hp_jw w = hp_jw_to(line);
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "op", "chat");
    hp_jw_kstr(&w, "effort", effort);
    if (mode.context_id[0]) {
        hp_buf text = {0};
        bool ok = hp_context_read(dir, mode.context_id, &text, NULL, e);
        if (ok && text.n) hp_jw_kstr(&w, "master", hp_buf_cstr(&text));
        hp_buf_free(&text);
        // answering without the instructions the administrator selected would be worse than not answering
        if (!ok) return hp_fail(e, "bad_context", "The selected master context cannot be used. Choose another one or none. (%s)", mode.context_id);
    }
    hp_jw_key(&w, "messages");
    hp_jw_arr(&w);
    HP_JEACH(m, messages) {
        const char *role = hp_jstr(m, "role", "");
        if (strcmp(role, "system") && strcmp(role, "developer") && strcmp(role, "user") && strcmp(role, "assistant")) {
            return hp_fail(e, "bad_request", "Unknown message role \"%.40s\". Use system, user or assistant.", role);
        }
        hp_jw_obj(&w);
        hp_jw_kstr(&w, "role", role);
        hp_jw_key(&w, "content");
        if (!add_text(&w, hp_jget(m, "content"), e)) return false;
        const hp_json *thought = hp_jget(m, "reasoning_content");
        if (thought && thought->type == HP_JSTR) {
            hp_jw_key(&w, "reasoning_content");
            if (!add_text(&w, thought, e)) return false;
        }
        hp_jw_end(&w);
    }
    hp_jw_arr_end(&w);

    const hp_json *newer = hp_jget(body, "max_completion_tokens");
    const char *max_key = newer && newer->type != HP_JNULL ? "max_completion_tokens" : "max_tokens";
    const hp_json *max = hp_jget(body, max_key);
    if (max && max->type != HP_JNULL && (max->type != HP_JNUM || !(max->num >= 1 && max->num <= 131072))) {
        return hp_fail(e, "bad_request", "%s must be a number from 1 to 131072.", max_key);
    }
    hp_jw_kint(&w, "max_tokens", max && max->type == HP_JNUM ? (int64_t)max->num : mode.max_tokens);
    const hp_json *temp = hp_jget(body, "temperature");
    if ((!temp || temp->type == HP_JNULL) && mode.temperature >= 0) hp_jw_knum(&w, "temperature", mode.temperature);
    if (!number_in(body, "temperature", 0, 2, &w, false, e) || !number_in(body, "top_p", 0, 1, &w, false, e) ||
        !number_in(body, "min_p", 0, 1, &w, false, e) || !number_in(body, "presence_penalty", -2, 2, &w, false, e) ||
        !number_in(body, "top_k", 0, 1000, &w, true, e) || !number_in(body, "seed", -1, 4294967295.0, &w, true, e)) return false;
    const hp_json *stop = hp_jget(body, "stop");
    if (stop && stop->type == HP_JSTR) {
        hp_jw_key(&w, "stop");
        hp_jw_arr(&w);
        hp_jw_strn(&w, stop->str, stop->len);
        hp_jw_arr_end(&w);
    } else if (stop && stop->type == HP_JARR) {
        if (stop->len > 4) return hp_fail(e, "bad_request", "At most 4 stop texts are supported.");
        hp_jw_key(&w, "stop");
        hp_jw_value(&w, stop);
    }
    return true;
}

// ---- response -------------------------------------------------------------

static hp_jw chunk_open(chat *c, const char *object) {
    hp_buf_clear(&c->out);
    hp_jw w = hp_jw_to(&c->out);
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "id", c->id);
    hp_jw_kstr(&w, "object", object);
    hp_jw_kint(&w, "created", c->created);
    hp_jw_kstr(&w, "model", c->model);
    hp_jw_key(&w, "choices");
    hp_jw_arr(&w);
    return w;
}

static bool begin(chat *c) {
    if (!c->began) c->began = hp_sse_begin(c->r);
    return c->began;
}

static bool chunk_send(chat *c, hp_jw *w) {
    hp_jw_end(w);
    return begin(c) && hp_sse_send(c->r, c->out.p, c->out.n);
}

static void add_usage(hp_jw *w, const hp_json *s, int64_t queue_ms);

// One chunk with a delta. text NULL: none. finish NULL: not finished, otherwise the last one, with the statistics.
static bool send_delta(chat *c, const char *key, const char *text, const char *finish, const hp_json *stats, int64_t queue_ms) {
    hp_jw w = chunk_open(c, "chat.completion.chunk");
    hp_jw_obj(&w);
    hp_jw_kint(&w, "index", 0);
    hp_jw_key(&w, "delta");
    hp_jw_obj(&w);
    if (!c->told_role) hp_jw_kstr(&w, "role", "assistant");
    c->told_role = true;
    if (text) hp_jw_kstr(&w, key, text);
    hp_jw_end(&w);
    hp_jw_kstr(&w, "finish_reason", finish);
    hp_jw_end(&w);
    hp_jw_arr_end(&w);
    if (finish && !c->usage) add_usage(&w, stats, queue_ms);
    return chunk_send(c, &w);
}

static bool send_progress(chat *c, const char *phase, int64_t position, int64_t done, int64_t total) {
    hp_jw w = chunk_open(c, "chat.completion.chunk");
    hp_jw_arr_end(&w);
    hp_jw_key(&w, "progress");
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "phase", phase);
    if (position) hp_jw_kint(&w, "position", position);
    else {
        hp_jw_kint(&w, "done", done);
        hp_jw_kint(&w, "total", total);
    }
    hp_jw_end(&w);
    return chunk_send(c, &w);
}

static void add_usage(hp_jw *w, const hp_json *s, int64_t queue_ms) {
    int64_t cached = hp_jint(s, "cached_tokens", 0), read = hp_jint(s, "read_tokens", 0), made = hp_jint(s, "made_tokens", 0);
    hp_jw_key(w, "usage");
    hp_jw_obj(w);
    hp_jw_kint(w, "prompt_tokens", cached + read);
    hp_jw_kint(w, "completion_tokens", made);
    hp_jw_kint(w, "total_tokens", cached + read + made);
    hp_jw_key(w, "prompt_tokens_details");
    hp_jw_obj(w);
    hp_jw_kint(w, "cached_tokens", cached);
    hp_jw_end(w);
    hp_jw_key(w, "completion_tokens_details");
    hp_jw_obj(w);
    hp_jw_kint(w, "reasoning_tokens", hp_jint(s, "reasoning_tokens", 0));
    hp_jw_end(w);
    hp_jw_end(w);
    hp_jw_key(w, "timings");
    hp_jw_obj(w);
    hp_jw_kint(w, "queue_ms", queue_ms);
    static const char *const keys[] = {"prompt_ms", "prompt_tok_s", "first_token_ms", "gen_ms", "gen_tok_s", "draft_tokens", "draft_accepted"};
    for (size_t i = 0; i < HP_COUNT(keys); i++) hp_jw_knum(w, keys[i], hp_jnum(s, keys[i], 0));
    hp_jw_end(w);
}

static void fail(chat *c, const hp_err *e) {
    if (c->began) hp_sse_fail(c->r, e);
    else hp_reply_err(c->r, e);
}

static void finish(chat *c, const hp_json *ev, int64_t queue_ms) {
    const hp_json *stats = hp_jget(ev, "stats");
    const char *reason = hp_jstr(ev, "finish", "stop");
    if (c->stream) {
        send_delta(c, NULL, NULL, reason, stats, queue_ms);
        if (c->usage) {     // only on request, many clients read choices[0] of every chunk. Never twice, some add it up.
            hp_jw w = chunk_open(c, "chat.completion.chunk");
            hp_jw_arr_end(&w);
            add_usage(&w, stats, queue_ms);
            chunk_send(c, &w);
        }
        hp_sse_send(c->r, "[DONE]", 6);
        hp_sse_end(c->r);
        return;
    }
    hp_jw w = chunk_open(c, "chat.completion");
    hp_jw_obj(&w);
    hp_jw_kint(&w, "index", 0);
    hp_jw_key(&w, "message");
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "role", "assistant");
    hp_jw_kstr(&w, "content", hp_buf_cstr(&c->content));
    if (c->reasoning.n) hp_jw_kstr(&w, "reasoning_content", hp_buf_cstr(&c->reasoning));
    hp_jw_end(&w);
    hp_jw_kstr(&w, "finish_reason", reason);
    hp_jw_end(&w);
    hp_jw_arr_end(&w);
    add_usage(&w, stats, queue_ms);
    hp_jw_end(&w);
    hp_reply_json(c->r, 200, &c->out);
}

// Passes the events of the worker on until the answer is complete, something fails, or the client leaves.
static void relay(chat *c, hp_call *call) {
    hp_err e = {0};
    int told = -1;
    uint64_t last = hp_now_ms();        // when something was sent
    for (bool more = true; more;) {
        bool sent = false;
        hp_json *ev;
        int position;
        if (!hp_call_next(call, 1000, &ev, &position, &e)) {
            fail(c, &e);
            return;
        }
        if (!ev) {
            if (c->stream && c->progress && position && position != told) {
                told = position;
                more = sent = send_progress(c, "queued", position, 0, 0);
            }
        } else if (!c->model[0]) hp_model_loaded(c->app->model, c->model, sizeof c->model, NULL);
        const char *kind = hp_jstr(ev, "ev", "");
        if (!strcmp(kind, "text")) {
            bool thought = !strcmp(hp_jstr(ev, "kind", ""), "reasoning");
            const char *text = hp_jstr(ev, "text", "");
            if (c->stream) more = sent = send_delta(c, thought ? "reasoning_content" : "content", text, NULL, NULL, 0);
            else hp_buf_str(thought ? &c->reasoning : &c->content, text);
        } else if (!strcmp(kind, "prompt")) {
            if (c->stream && c->progress) more = sent = send_progress(c, "prompt", 0, hp_jint(ev, "done", 0), hp_jint(ev, "total", 0));
        } else if (!strcmp(kind, "done")) {
            finish(c, ev, hp_call_queue_ms(call));
            more = false;
        } else if (!strcmp(kind, "error")) {
            hp_strcpy(e.code, sizeof e.code, hp_jstr(ev, "code", "internal"));
            hp_strcpy(e.msg, sizeof e.msg, hp_jstr(ev, "message", ""));
            fail(c, &e);
            more = false;
        }
        if (more && !sent && hp_req_gone(c->r)) more = false;       // sending would have noticed it
        if (sent) last = hp_now_ms();
        else if (more && c->stream && hp_now_ms() - last >= 5000) {
            // tells proxies and the client that the connection is alive
            last = hp_now_ms();
            more = begin(c) && hp_sse_comment(c->r);
        }
        hp_json_free(ev);
    }
}

void hp_chat_completions(hp_app *a, hp_req *r, const hp_req_info *info) {
    static hp_atomic serial;
    hp_err e = {0};
    hp_buf line = {0};
    chat c = {.app = a, .r = r, .created = hp_unix_ms() / 1000};
    hp_snprintf(c.id, sizeof c.id, "chatcmpl-%ld", hp_atomic_add(&serial, 1));
    hp_json *body = hp_json_parse(info->body, info->body_len, &e);
    bool ok = body && build(a, body, &line, &e);
    if (ok) {
        c.stream = hp_jbool(body, "stream", false);
        c.progress = hp_jbool(hp_jget(body, "stream_options"), "include_progress", false);
        c.usage = hp_jbool(hp_jget(body, "stream_options"), "include_usage", false);
    }
    hp_json_free(body);
    hp_call *call = ok ? hp_call_begin(a->model, HP_CHAT, NULL, &line, false, &e) : NULL;
    hp_buf_free(&line);
    if (!call) hp_reply_err(r, &e);
    else {
        relay(&c, call);
        hp_call_end(call);
    }
    hp_buf_free(&c.out);
    hp_buf_free(&c.content);
    hp_buf_free(&c.reasoning);
}
