#include "worker.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine_api.h"
#include "prompt.h"
#include "worker_media.h"

#define MIB ((size_t)1 << 20)
#define MAX_DRAFT 4
#define N_CKPT 4             // [0] is the end of the master context, the others are the latest positions
#define PENALTY_WINDOW 64    // tokens the presence penalty looks back
#define MAX_STOP 4

typedef struct tokens {
    llama_token *t;
    int32_t n, cap;
} tokens;

// The recurrent layers of Qwen4 cannot be rewound to an arbitrary position, only to a saved one.
typedef struct ckpt {
    size_t pos;              // position in the canonical prompt, 0 when unused
    int32_t n_tokens;
    uint64_t stamp;
    hp_buf tgt, dft;
    float *h;
} ckpt;

typedef struct job {
    struct job *next;
    hp_json *req;
} job;

typedef struct worker {
    hp_engine_api a;
    struct llama_model *model;
    const struct llama_vocab *vocab;
    int32_t n_vocab;
    ggml_backend_dev_t gpu;          // NULL: CPU only
    struct llama_context *ctx, *dft; // dft drafts with the model's own prediction head, NULL when drafting is off
    struct llama_batch_ext *batch, *batch_dft;
    int32_t n_ctx, n_batch, n_draft;
    llama_token think_end;
    bool tiny;                       // a pack with so few bits that its publisher recommends other sampling values

    // drafting: hidden state of the last token that both contexts hold
    int32_t n_h;
    float *h;
    bool h_on_device;

    // what the contexts hold right now
    hp_buf kv;                       // canonical text, see prompt.h
    int32_t n_past;
    ckpt ck[N_CKPT];
    uint64_t stamp;

    char cache_dir[1024];
    char model_key[128];             // identifies model, engine and layout for saved states

    // requests, filled by the reader thread
    hp_mutex lock;
    hp_cond wake;
    job *head, *tail;
    hp_atomic cancel_id, closing;
} worker;

static worker W;
static char last_error[400];         // latest error line of the engine, for messages to the administrator

// ---- protocol output ------------------------------------------------------

static hp_buf ev_buf;                // main thread only

hp_jw hp_ev_begin(const char *ev, int64_t id) {
    hp_buf_clear(&ev_buf);
    hp_jw w = hp_jw_to(&ev_buf);
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "ev", ev);
    if (id) hp_jw_kint(&w, "id", id);
    return w;
}

void hp_ev_send(hp_jw *w) {
    hp_jw_end(w);
    hp_buf_ch(&ev_buf, '\n');
    if (!hp_stdio_write(ev_buf.p, ev_buf.n)) exit(0);   // the server is gone
    if (ev_buf.cap > MIB) hp_buf_free(&ev_buf);         // that was a picture or a video, everything else is short
}

void hp_ev_error(const char *ev, int64_t id, const hp_err *e) {
    hp_jw w = hp_ev_begin(ev, id);
    hp_jw_kstr(&w, "code", e->code);
    hp_jw_kstr(&w, "message", e->msg);
    hp_ev_send(&w);
}

bool hp_cancelled(int64_t id) {
    return hp_atomic_get(&W.closing) || (id && hp_atomic_get(&W.cancel_id) == (long)id);
}

static void engine_log(enum ggml_log_level level, const char *text, void *ud) {
    static bool shown = true;        // whether the line that a CONT text continues was
    if (level != GGML_LOG_LEVEL_CONT) shown = level != GGML_LOG_LEVEL_DEBUG;
    if (shown) fputs(text, stderr);
    if (level == GGML_LOG_LEVEL_ERROR) {
        hp_strcpy(last_error, sizeof last_error, text);
        char *nl = strchr(last_error, '\n');
        if (nl) *nl = 0;
    }
}

// ---- tokens ---------------------------------------------------------------

static void tok_push(tokens *v, const llama_token *t, int32_t n) {
    if (v->n + n > v->cap) {
        v->cap = (v->n + n) * 2 + 64;
        v->t = hp_realloc(v->t, (size_t)v->cap * sizeof *v->t);
    }
    memcpy(v->t + v->n, t, (size_t)n * sizeof *t);
    v->n += n;
}

static void tok_text(tokens *v, const char *s, size_t n, bool special) {
    if (!n) return;
    int32_t room = (int32_t)n + 8;
    if (v->n + room > v->cap) {
        v->cap = v->n + room + 64;
        v->t = hp_realloc(v->t, (size_t)v->cap * sizeof *v->t);
    }
    int32_t got = W.a.llama_tokenize(W.vocab, s, (int32_t)n, v->t + v->n, room, false, special);
    if (got > 0) v->n += got;
}

// Tokens of the canonical prompt from *pos up to end, both at a run boundary or inside a text run.
static void tok_canon(tokens *v, const hp_buf *p, size_t pos, size_t end) {
    hp_buf part = {p->p, end, p->cap};
    size_t from, to;
    bool ctrl;
    while (hp_canon_next(&part, &pos, &ctrl, &from, &to)) tok_text(v, p->p + from, to - from, ctrl);
}

static void tok_piece(hp_buf *out, llama_token t) {
    char b[256];
    int32_t n = W.a.llama_token_to_piece(W.vocab, t, b, sizeof b, 0, true);
    if (n >= 0) {
        hp_buf_add(out, b, (size_t)n);
        return;
    }
    char *big = hp_alloc((size_t)-n);
    n = W.a.llama_token_to_piece(W.vocab, t, big, -n, 0, true);
    if (n > 0) hp_buf_add(out, big, (size_t)n);
    free(big);
}

// ---- state of the contexts ------------------------------------------------

static void ckpt_free(ckpt *c) {
    hp_buf_free(&c->tgt);
    hp_buf_free(&c->dft);
    free(c->h);
    memset(c, 0, sizeof *c);
}

static void state_clear(void) {
    W.a.llama_memory_clear(W.a.llama_get_memory(W.ctx), false);
    if (W.dft) W.a.llama_memory_clear(W.a.llama_get_memory(W.dft), false);
    if (W.h) memset(W.h, 0, (size_t)W.n_h * sizeof *W.h);
    hp_buf_clear(&W.kv);
    W.n_past = 0;
    for (int i = 0; i < N_CKPT; i++) ckpt_free(&W.ck[i]);
}

// Removes everything from token n on. Works for at most n_draft tokens, or right after a checkpoint was loaded.
static bool state_cut(int32_t n) {
    bool ok = W.a.llama_memory_seq_rm(W.a.llama_get_memory(W.ctx), 0, n, -1);
    if (W.dft) ok = W.a.llama_memory_seq_rm(W.a.llama_get_memory(W.dft), 0, n, -1) && ok;
    return ok;
}

static bool part_save(struct llama_context *c, hp_buf *out) {
    size_t n = W.a.llama_state_seq_get_size_ext(c, 0, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY);
    hp_buf_clear(out);
    hp_buf_reserve(out, n);
    out->n = W.a.llama_state_seq_get_data_ext(c, (uint8_t *)out->p, n, 0, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY);
    return out->n == n;
}

static bool part_load(struct llama_context *c, const hp_buf *b) {
    return W.a.llama_state_seq_set_data_ext(c, (const uint8_t *)b->p, b->n, 0, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY) == b->n;
}

static void ckpt_save(bool master) {
    ckpt *c = &W.ck[0];
    if (!master) {
        c = &W.ck[1];
        for (int i = 1; i < N_CKPT; i++) {
            if (W.ck[i].pos == W.kv.n) return;
            if (W.ck[i].stamp < c->stamp) c = &W.ck[i];
        }
    }
    bool ok = part_save(W.ctx, &c->tgt) && (!W.dft || part_save(W.dft, &c->dft));
    if (!ok) {
        ckpt_free(c);
        return;
    }
    if (W.h) {
        if (!c->h) c->h = hp_alloc((size_t)W.n_h * sizeof *c->h);
        memcpy(c->h, W.h, (size_t)W.n_h * sizeof *c->h);
    }
    c->pos = W.kv.n;
    c->n_tokens = W.n_past;
    c->stamp = ++W.stamp;
}

static bool ckpt_load(ckpt *c) {
    if (!part_load(W.ctx, &c->tgt) || (W.dft && !part_load(W.dft, &c->dft)) || !state_cut(c->n_tokens)) return false;
    if (W.h && c->h) memcpy(W.h, c->h, (size_t)W.n_h * sizeof *W.h);
    W.kv.n = c->pos;
    W.kv.p[W.kv.n] = 0;
    W.n_past = c->n_tokens;
    c->stamp = ++W.stamp;
    for (int i = 0; i < N_CKPT; i++) {
        if (W.ck[i].pos > c->pos) ckpt_free(&W.ck[i]);
    }
    return true;
}

// The latest checkpoint that ends in from .. to, NULL if there is none.
static ckpt *ckpt_find(size_t from, size_t to) {
    ckpt *best = NULL;
    for (int i = 0; i < N_CKPT; i++) {
        ckpt *c = &W.ck[i];
        if (c->pos && c->pos >= from && c->pos <= to && (!best || c->pos > best->pos)) best = c;
    }
    return best;
}

// ---- running the model ----------------------------------------------------

// Gives the draft context the tokens the main context has just processed, each with the hidden state of the token before it.
static bool draft_follow(const llama_token *t, int32_t n) {
    const float *rows = NULL;
    if (W.h_on_device) W.a.llama_set_embeddings_nextn_rows(W.ctx, W.n_batch, 1, W.h);
    else rows = W.a.llama_get_embeddings_nextn(W.ctx);
    W.a.llama_batch_ext_clear(W.batch_dft);
    for (int32_t i = 0; i < n; i++) {
        llama_pos pos = W.n_past + i;
        int32_t k = W.a.llama_batch_ext_add_token(W.batch_dft, 0, t[i]);
        W.a.llama_batch_ext_set_pos(W.batch_dft, k, &pos);
        W.a.llama_batch_ext_set_output_logits(W.batch_dft, k, false);
        if (W.h_on_device) W.a.llama_batch_ext_set_embd_state_row(W.batch_dft, k, i ? i - 1 : W.n_batch);
        else {
            struct llama_embd s = {i ? rows + (size_t)(i - 1) * (size_t)W.n_h : W.h, 1, (size_t)W.n_h};
            W.a.llama_batch_ext_set_embd_state(W.batch_dft, k, s);
        }
    }
    return W.a.llama_process(W.dft, LLAMA_PROCESS_TYPE_DECODE, W.batch_dft) == 0;
}

// Keeps the hidden state of token i of the last batch, the one the next draft starts from.
static void draft_keep(int32_t i) {
    if (W.h_on_device) W.a.llama_get_embeddings_nextn_rows(W.ctx, i, 1, W.h);
    else memcpy(W.h, W.a.llama_get_embeddings_nextn(W.ctx) + (size_t)i * (size_t)W.n_h, (size_t)W.n_h * sizeof *W.h);
}

// One batch through both contexts. outputs: how many tokens at the end need logits. Does not advance n_past.
static bool run_batch(const llama_token *t, int32_t n, int32_t outputs, hp_err *e) {
    W.a.llama_batch_ext_clear(W.batch);
    for (int32_t i = 0; i < n; i++) {
        llama_pos pos = W.n_past + i;
        int32_t k = W.a.llama_batch_ext_add_token(W.batch, 0, t[i]);
        W.a.llama_batch_ext_set_pos(W.batch, k, &pos);
        W.a.llama_batch_ext_set_output_logits(W.batch, k, i >= n - outputs);
    }
    int32_t rc = W.a.llama_process(W.ctx, LLAMA_PROCESS_TYPE_DECODE, W.batch);
    if (rc == 0 && W.dft && !draft_follow(t, n)) rc = -100;
    if (rc == 0) return true;
    return hp_fail(e, "engine_failed", "The model stopped with an error (%d). %s", rc, last_error);
}

typedef struct sampler {
    struct llama_sampler *chain;
    int32_t top_k;
    float presence;
    bool no_end;                 // benchmark: never end the answer
    llama_token_data *cand;
    size_t cap;
} sampler;

static void sampler_open(sampler *s, const hp_json *req, bool thinking) {
    // the publisher's values: https://huggingface.co/Qwen/Qwen4-35B-A3B
    float temp = (float)hp_jnum(req, "temperature", thinking ? 1.0 : 0.7);
    float top_p = (float)hp_jnum(req, "top_p", thinking ? 0.95 : 0.8);
    float min_p = (float)hp_jnum(req, "min_p", W.tiny ? 0.01 : 0.0);
    s->top_k = (int32_t)hp_jint(req, "top_k", 20);
    s->presence = (float)hp_jnum(req, "presence_penalty", thinking && !W.tiny ? 0.0 : 1.5);
    int64_t seed = hp_jint(req, "seed", -1);
    uint32_t r;
    hp_random(&r, sizeof r);
    s->chain = W.a.llama_sampler_chain_init(W.a.llama_sampler_chain_default_params());
    if (s->presence != 0) W.a.llama_sampler_chain_add(s->chain, W.a.llama_sampler_init_penalties(W.n_vocab, PENALTY_WINDOW, 1.0f, 0.0f, s->presence));
    if (temp <= 0) {
        W.a.llama_sampler_chain_add(s->chain, W.a.llama_sampler_init_greedy());
        s->top_k = 1;
    } else {
        W.a.llama_sampler_chain_add(s->chain, W.a.llama_sampler_init_top_k(s->top_k));
        W.a.llama_sampler_chain_add(s->chain, W.a.llama_sampler_init_top_p(top_p, 1));
        if (min_p > 0) W.a.llama_sampler_chain_add(s->chain, W.a.llama_sampler_init_min_p(min_p, 1));
        W.a.llama_sampler_chain_add(s->chain, W.a.llama_sampler_init_temp(temp));
        W.a.llama_sampler_chain_add(s->chain, W.a.llama_sampler_init_dist(seed >= 0 ? (uint32_t)seed : r));
    }
}

static void sampler_close(sampler *s) {
    if (s->chain) W.a.llama_sampler_free(s->chain);
    free(s->cand);
    memset(s, 0, sizeof *s);
}

static void sift(llama_token_data *h, size_t n, size_t i) {
    llama_token_data v = h[i];
    for (;;) {
        size_t c = 2 * i + 1;
        if (c >= n) break;
        if (c + 1 < n && h[c + 1].logit < h[c].logit) c++;
        if (h[c].logit >= v.logit) break;
        h[i] = h[c];
        i = c;
    }
    h[i] = v;
}

// The k largest logits, in no particular order (a min-heap). One pass over the vocabulary, almost always one compare per entry.
static size_t top_logits(const float *l, int32_t n, size_t k, llama_token_data *h) {
    size_t m = 0;
    int32_t i = 0;
    for (; i < n && m < k; i++) h[m++] = (llama_token_data){i, l[i], 0};
    for (size_t j = m / 2; j-- > 0;) sift(h, m, j);
    float low = m ? h[0].logit : 0;
    for (; i < n; i++) {
        if (l[i] <= low) continue;
        h[0] = (llama_token_data){i, l[i], 0};
        sift(h, m, 0);
        low = h[0].logit;
    }
    return m;
}

// Picks a token from output i of the last batch.
// The chain starts with top-k, and the presence penalty can only lower a logit. So the k best after the penalty are
// among the (k + window) best before it, and nothing else of the 248,320 entries has to be looked at.
static llama_token sample(sampler *s, int32_t i) {
    float *l = W.a.llama_get_logits_ith(W.ctx, i);
    size_t want = s->top_k > 0 ? (size_t)s->top_k + (s->presence > 0 ? PENALTY_WINDOW : 0) + (s->no_end ? 16 : 0) : (size_t)W.n_vocab;
    if (s->presence < 0 || want > (size_t)W.n_vocab) want = (size_t)W.n_vocab;
    if (want > s->cap) {
        free(s->cand);
        s->cand = hp_alloc(want * sizeof *s->cand);
        s->cap = want;
    }
    size_t n = top_logits(l, W.n_vocab, want, s->cand);
    if (s->no_end) {
        size_t m = 0;
        for (size_t j = 0; j < n; j++) {
            if (!W.a.llama_vocab_is_eog(W.vocab, s->cand[j].id)) s->cand[m++] = s->cand[j];
        }
        n = m;
    }
    llama_token_data_array arr = {s->cand, n, -1, false};
    W.a.llama_sampler_apply(s->chain, &arr);
    llama_token t = arr.data[arr.selected >= 0 ? arr.selected : 0].id;
    W.a.llama_sampler_accept(s->chain, t);
    return t;
}

// Drafts up to k tokens that may follow t. Stops at the first one the model's prediction head is unsure about.
static int32_t draft(llama_token t, int32_t k, llama_token *out) {
    int32_t n = 0;
    float *h = W.h;
    while (n < k) {
        llama_pos pos = W.n_past + n;
        W.a.llama_batch_ext_clear(W.batch_dft);
        int32_t i = W.a.llama_batch_ext_add_token(W.batch_dft, 0, n ? out[n - 1] : t);
        W.a.llama_batch_ext_set_pos(W.batch_dft, i, &pos);
        W.a.llama_batch_ext_set_output_logits(W.batch_dft, i, true);
        struct llama_embd s = {h, 1, (size_t)W.n_h};
        W.a.llama_batch_ext_set_embd_state(W.batch_dft, i, s);
        if (W.a.llama_process(W.dft, LLAMA_PROCESS_TYPE_DECODE, W.batch_dft) != 0) break;
        llama_token_data top[10];
        size_t m = top_logits(W.a.llama_get_logits_ith(W.dft, i), W.n_vocab, HP_COUNT(top), top);
        size_t best = 0;
        for (size_t j = 1; j < m; j++) if (top[j].logit > top[best].logit) best = j;
        float sum = 0;
        for (size_t j = 0; j < m; j++) sum += expf(top[j].logit - top[best].logit);
        if (1.0f / sum < 0.4f) break;
        out[n++] = top[best].id;
        h = W.a.llama_get_embeddings_nextn_ith(W.dft, i);
        if (!h) break;
    }
    // the draft positions are processed again together with the main context
    W.a.llama_memory_seq_rm(W.a.llama_get_memory(W.dft), 0, W.n_past, -1);
    return n;
}

// ---- saved master contexts ------------------------------------------------

static void master_file(const hp_buf *p, size_t end, char *out, size_t cap) {
    char hex[65];
    hp_sha256 s;
    hp_sha256_init(&s);
    hp_sha256_add(&s, W.model_key, strlen(W.model_key));
    hp_sha256_add(&s, p->p, end);
    hp_sha256_hex(&s, hex);
    hex[32] = 0;
    hp_snprintf(out, cap, "%s/%s", W.cache_dir, hex);
}

static bool side_file(char *out, size_t cap, const char *base, const char *ext) {
    return hp_snprintf(out, cap, "%s%s", base, ext);
}

static void master_remove(const char *base) {
    static const char *const ext[] = {".ok", ".kv", ".mtp"};
    char f[1400];
    for (size_t i = 0; i < HP_COUNT(ext); i++) if (side_file(f, sizeof f, base, ext[i]) && hp_exists(f)) hp_remove(f);
}

// Waits until the disk has the file. The engine only writes it, so after a power cut parts of it could be zeros, which
// nothing would notice.
static bool on_disk(const char *path) {
    hp_file *f = hp_file_open(path, true, NULL);
    bool ok = f && hp_file_flush(f);
    hp_file_close(f);
    return ok;
}

static void master_save(const char *base, const tokens *t) {
    char f[1200];
    bool ok = side_file(f, sizeof f, base, ".kv") && W.a.llama_state_seq_save_file(W.ctx, f, 0, t->t, (size_t)t->n) > 0 && on_disk(f);
    if (ok && W.dft) {
        ok = side_file(f, sizeof f, base, ".mtp") && W.a.llama_state_seq_save_file(W.dft, f, 0, t->t, (size_t)t->n) > 0 && on_disk(f);
    }
    // written last: its presence means that the other files are complete
    if (ok) {
        side_file(f, sizeof f, base, ".ok");
        ok = hp_write_file(f, W.h ? (const void *)W.h : "", W.h ? (size_t)W.n_h * sizeof *W.h : 0, NULL);
    }
    if (ok) return;
    hp_log(HP_LOG_WARN, "could not save the processed master context to %s", base);
    master_remove(base);
}

static bool master_load(const char *base, const hp_buf *p, size_t end) {
    char f[1200];
    hp_buf h = {0};
    side_file(f, sizeof f, base, ".ok");
    if (!hp_exists(f) || !hp_read_file(f, &h, 64 * MIB, NULL)) return false;
    size_t n = 0, n2 = 0;
    llama_token *t = hp_alloc((size_t)W.n_ctx * sizeof *t);
    bool ok = h.n == (W.h ? (size_t)W.n_h * sizeof *W.h : 0);
    side_file(f, sizeof f, base, ".kv");
    ok = ok && W.a.llama_state_seq_load_file(W.ctx, f, 0, t, (size_t)W.n_ctx, &n) > 0;
    if (ok && W.dft) {
        side_file(f, sizeof f, base, ".mtp");
        ok = W.a.llama_state_seq_load_file(W.dft, f, 0, t, (size_t)W.n_ctx, &n2) > 0 && n2 == n;
    }
    if (ok) {
        if (W.h) memcpy(W.h, h.p, h.n);
        hp_buf_clear(&W.kv);
        hp_buf_add(&W.kv, p->p, end);
        W.n_past = (int32_t)n;
    } else state_clear();
    free(t);
    hp_buf_free(&h);
    return ok;
}

typedef struct {
    char oldest[256];
    int64_t mtime, total;
    int n;
} cache_scan;

static bool cache_entry(const hp_dirent *d, void *ud) {
    cache_scan *s = ud;
    if (hp_ends(d->name, ".kv") || hp_ends(d->name, ".mtp")) {
        char f[1400];
        int base = (int)(strrchr(d->name, '.') - d->name);
        hp_snprintf(f, sizeof f, "%s/%.*s.ok", W.cache_dir, base, d->name);
        if (!hp_exists(f)) {                    // the rest of a save that was interrupted
            f[strlen(f) - 3] = 0;
            master_remove(f);
            return true;
        }
    }
    s->total += d->size;
    if (hp_ends(d->name, ".ok")) {
        s->n++;
        if (!s->oldest[0] || d->mtime_ms < s->mtime) {
            hp_strcpy(s->oldest, sizeof s->oldest, d->name);
            s->mtime = d->mtime_ms;
        }
    }
    return true;
}

// Every edit of a master context leaves an outdated file behind: keep the newest 8, and at most 2 GB.
static void cache_prune(void) {
    for (int round = 0; round < 32; round++) {
        cache_scan s = {0};
        hp_list_dir(W.cache_dir, cache_entry, &s);
        if (s.n < 2 || (s.n <= 8 && s.total <= INT64_C(2000000000))) return;
        char f[1400];
        hp_snprintf(f, sizeof f, "%s/%.*s", W.cache_dir, (int)strlen(s.oldest) - 3, s.oldest);
        master_remove(f);
    }
}

// ---- reading the prompt ---------------------------------------------------

typedef struct run_stats {
    int32_t cached, read, made, thought, drafted, accepted;
    uint64_t t0, t_prompt, t_first, t_end;
} run_stats;

static void ev_prompt(int64_t id, int32_t done, int32_t total) {
    hp_jw w = hp_ev_begin("prompt", id);
    hp_jw_kint(&w, "done", done);
    hp_jw_kint(&w, "total", total);
    hp_ev_send(&w);
}

static bool feed(const tokens *t, int32_t from, int32_t to, bool logits, int64_t id, int32_t total, hp_err *e) {
    while (from < to) {
        int32_t n = to - from < W.n_batch ? to - from : W.n_batch;
        if (hp_cancelled(id)) return hp_fail(e, "cancelled", "Cancelled");
        if (!run_batch(t->t + from, n, logits && from + n == to ? 1 : 0, e)) return false;
        if (W.dft) draft_keep(n - 1);
        W.n_past += n;
        from += n;
        if (total > W.n_batch) ev_prompt(id, from, total);
    }
    return true;
}

// Brings the contexts to the end of the prompt with as little work as possible. Logits of the last token are then available.
static bool read_prompt(const hp_prompt *p, int64_t id, run_stats *st, hp_err *e) {
    size_t common = hp_canon_common(&W.kv, &p->p);
    // Something shorter than the master context is not worth keeping: then the saved one could not be used.
    bool grows = W.kv.n && W.kv.n >= p->master_end && common == W.kv.n && p->p.n > common;
    if (!grows) {
        ckpt *c = ckpt_find(p->master_end, common < p->p.n ? common : p->p.n - 1);
        if (!c || !ckpt_load(c)) state_clear();
    }
    char base[1100];
    bool save_master = false;
    if (!W.n_past && W.cache_dir[0]) {
        master_file(&p->p, p->master_end, base, sizeof base);
        if (master_load(base, &p->p, p->master_end)) ckpt_save(true);
        else save_master = true;
    }

    // the rest in up to four parts, with a checkpoint after each of the first three
    size_t at = W.kv.n, stops[4] = {p->master_end, p->last_user, p->answer, p->p.n};
    int32_t cut[4];
    tokens t = {0};
    for (int i = 0; i < 4; i++) {
        if (stops[i] > at) {
            tok_canon(&t, &p->p, at, stops[i]);
            at = stops[i];
        }
        cut[i] = t.n;
    }
    st->cached = W.n_past;
    st->read = t.n;
    bool ok = true;
    if (W.n_past + t.n + 32 > W.n_ctx) {
        ok = hp_fail(e, "context_overflow",
                     "This conversation needs %d tokens, but the context holds %d. Start a new conversation or raise the context size.",
                     W.n_past + t.n, W.n_ctx);
    }
    if (ok) ev_prompt(id, 0, t.n);
    int32_t described = W.n_past;       // W.kv is the text of exactly these tokens
    for (int i = 0, from = 0; i < 4 && ok; i++) {
        if (cut[i] == from) continue;
        ok = feed(&t, from, cut[i], i == 3, id, t.n, e);
        if (!ok) break;
        hp_buf_clear(&W.kv);
        hp_buf_add(&W.kv, p->p.p, stops[i]);
        described = W.n_past;
        if (i < 3) ckpt_save(i == 0);
        // a few tokens are read faster than they are loaded
        if (i == 0 && save_master && cut[0] >= 32) {
            master_save(base, &(tokens){t.t, cut[0], cut[0]});
            cache_prune();
        }
        from = cut[i];
    }
    if (!ok && !strcmp(e->code, "cancelled")) {
        if (W.n_past != described) {
            ckpt *c = ckpt_find(0, W.kv.n);
            if (!c || !ckpt_load(c)) state_clear();
        }
    } else if (!ok && strcmp(e->code, "context_overflow") != 0) state_clear();
    free(t.t);
    return ok;
}

// ---- writing the answer ---------------------------------------------------

typedef struct answer {
    int64_t id;
    bool thinking;
    hp_buf pending;              // bytes not sent yet: an incomplete character or a possible stop text
    const char *stop[MAX_STOP];
    size_t n_stop;
    int32_t n;
    bool silent;                 // benchmark: only counts
    uint64_t t_count;
} answer;

static void answer_send(answer *a, size_t n) {
    if (!n) return;
    if (!a->silent) {
        hp_jw w = hp_ev_begin("text", a->id);
        hp_jw_kstr(&w, "kind", a->thinking ? "reasoning" : "content");
        hp_jw_key(&w, "text");
        hp_jw_strn(&w, a->pending.p, n);
        hp_jw_kint(&w, "n", a->n);
        hp_ev_send(&w);
    } else if (hp_now_ms() - a->t_count >= 200) {
        a->t_count = hp_now_ms();
        hp_jw w = hp_ev_begin("count", a->id);
        hp_jw_kint(&w, "n", a->n);
        hp_ev_send(&w);
    }
    memmove(a->pending.p, a->pending.p + n, a->pending.n - n + 1);
    a->pending.n -= n;
}

// Sends what is certain. Returns true when a stop text was reached.
static bool answer_flush(answer *a, bool last) {
    size_t n = last ? a->pending.n : hp_utf8_complete(hp_buf_cstr(&a->pending), a->pending.n);
    if (!a->thinking) {
        size_t hold = n;
        const char *first = NULL;
        for (size_t i = 0; i < a->n_stop; i++) {
            const char *hit = a->pending.n ? strstr(a->pending.p, a->stop[i]) : NULL;
            if (hit && (!first || hit < first)) first = hit;
            size_t len = strlen(a->stop[i]);
            for (size_t k = len - 1; k > 0 && !last; k--) {
                if (a->pending.n >= k && !memcmp(a->pending.p + a->pending.n - k, a->stop[i], k)) {
                    if (a->pending.n - k < hold) hold = a->pending.n - k;
                    break;
                }
            }
        }
        if (first) {
            answer_send(a, (size_t)(first - a->pending.p));
            return true;
        }
        n = hold;
    }
    answer_send(a, n);
    return false;
}

// Adds one generated token to the answer. Returns true when the answer is complete.
static bool answer_add(answer *a, llama_token t, hp_buf *piece, run_stats *st) {
    if (W.a.llama_vocab_is_eog(W.vocab, t)) return true;
    a->n++;
    st->made++;
    if (a->thinking) st->thought++;
    if (t == W.think_end) {
        answer_flush(a, true);
        a->thinking = false;
        return false;
    }
    hp_buf_clear(piece);
    tok_piece(piece, t);
    hp_buf_add(&a->pending, piece->p, piece->n);
    return answer_flush(a, false);
}

// The contexts now hold token t as well.
static void kv_add(llama_token t, hp_buf *piece) {
    hp_buf_clear(piece);
    tok_piece(piece, t);
    if (t == W.think_end || W.a.llama_vocab_is_control(W.vocab, t)) hp_canon_ctrl(&W.kv, hp_buf_cstr(piece));
    else hp_canon_text(&W.kv, piece->p, piece->n);
}

// Generates until the answer ends. Returns the finish reason, NULL with *e on failure.
static const char *write_answer(answer *a, sampler *s, int32_t max_tokens, run_stats *st, hp_err *e) {
    const char *finish = NULL;
    hp_buf piece = {0};
    llama_token t = sample(s, -1);
    st->t_first = hp_now_us();
    bool end = answer_add(a, t, &piece, st);
    while (!finish) {
        if (end) finish = "stop";
        else if (st->made >= max_tokens || W.n_past + 2 + W.n_draft >= W.n_ctx) finish = "length";
        else if (hp_cancelled(a->id)) finish = "cancelled";
        if (finish) break;

        llama_token b[1 + MAX_DRAFT] = {t};
        int32_t left = max_tokens - st->made - 1, k = W.dft ? (W.n_draft < left ? W.n_draft : left) : 0;
        if (k) k = draft(t, k, b + 1);
        if (!run_batch(b, 1 + k, 1 + k, e)) break;

        // the model's own choice after each token decides whether the drafted one stays
        int32_t ok = 0;
        kv_add(t, &piece);
        for (;;) {
            t = sample(s, ok);
            end = answer_add(a, t, &piece, st);
            if (end || ok == k || t != b[1 + ok]) break;
            kv_add(t, &piece);
            ok++;
        }
        st->drafted += k;
        st->accepted += ok;
        if (W.dft) draft_keep(ok);
        W.n_past += 1 + ok;
        if (ok < k && !state_cut(W.n_past)) {
            hp_fail(e, "engine_failed", "The model could not take back a drafted token.");
            break;
        }
    }
    st->t_end = hp_now_us();
    if (finish) answer_flush(a, true);
    else state_clear();
    hp_buf_free(&piece);
    return finish;
}

static double per_second(int64_t n, uint64_t us) {
    return us && n > 0 ? (double)n * 1e6 / (double)us : 0;
}

static void op_chat(const hp_json *req) {
    int64_t id = hp_jint(req, "id", 0);
    run_stats st = {.t0 = hp_now_us()};
    hp_err e = {0};
    const hp_json *list = hp_jget(req, "messages"), *stop = hp_jget(req, "stop");
    size_t n = 0;
    hp_msg *m = hp_alloc((list ? list->len + 1 : 1) * sizeof *m);
    HP_JEACH(it, list) {
        m[n++] = (hp_msg){hp_jstr(it, "role", ""), hp_jstr(it, "content", ""), hp_jstr(it, "reasoning_content", NULL)};
    }
    const char *effort = hp_jstr(req, "effort", "high"), *finish = NULL;
    hp_prompt p = {0};
    sampler s = {0};
    answer a = {.id = id, .thinking = strcmp(effort, "off") != 0};
    HP_JEACH(it, stop) {
        if (it->type == HP_JSTR && it->len && a.n_stop < MAX_STOP) a.stop[a.n_stop++] = it->str;
    }
    if (hp_prompt_qwen4(&p, effort, hp_jstr(req, "master", NULL), m, n, &e) && read_prompt(&p, id, &st, &e)) {
        W.a.llama_synchronize(W.ctx);           // the graphics card may still be at it
        st.t_prompt = hp_now_us();
        sampler_open(&s, req, a.thinking);
        finish = write_answer(&a, &s, (int32_t)hp_jint(req, "max_tokens", 4096), &st, &e);
    }
    if (!finish && !strcmp(e.code, "cancelled")) {
        finish = "cancelled";
        st.t_prompt = st.t_first = st.t_end = hp_now_us();
    }
    if (finish) {
        hp_jw w = hp_ev_begin("done", id);
        hp_jw_kstr(&w, "finish", finish);
        hp_jw_key(&w, "stats");
        hp_jw_obj(&w);
        hp_jw_kint(&w, "cached_tokens", st.cached);
        hp_jw_kint(&w, "read_tokens", st.read);
        hp_jw_kint(&w, "made_tokens", st.made);
        hp_jw_kint(&w, "reasoning_tokens", st.thought);
        hp_jw_kint(&w, "draft_tokens", st.drafted);
        hp_jw_kint(&w, "draft_accepted", st.accepted);
        hp_jw_knum(&w, "prompt_ms", (double)(st.t_prompt - st.t0) / 1000);
        hp_jw_knum(&w, "prompt_tok_s", per_second(st.read, st.t_prompt - st.t0));
        hp_jw_knum(&w, "first_token_ms", (double)(st.t_first - st.t0) / 1000);
        hp_jw_knum(&w, "gen_ms", (double)(st.t_end - st.t_first) / 1000);
        hp_jw_knum(&w, "gen_tok_s", per_second(st.made - 1, st.t_end - st.t_first));
        hp_jw_end(&w);
        hp_ev_send(&w);
    } else hp_ev_error("error", id, &e);
    hp_buf_free(&a.pending);
    sampler_close(&s);
    hp_prompt_free(&p);
    free(m);
}

// ---- benchmark ------------------------------------------------------------

static const char bench_text[] =
    "The harbour town had grown around its ironworks. Every morning the furnaces were lit before dawn, and by the time "
    "the ferries arrived the smell of hot metal lay over the streets. Mara Lindqvist kept the ledgers for the smallest of "
    "the workshops. She recorded 412 orders in the spring, 389 in the summer, and noticed that repairs brought in more "
    "than new work did. \"People mend what they trust,\" her uncle said, and he raised the price of new hinges by 4%. "
    "In the evenings she compared the cost of coal, the hours of each apprentice and the weight of the finished pieces. "
    "for (int day = 0; day < 30; day++) total += orders[day] * price[day]; is how her brother would later write it down, "
    "in a programme that did the same sums in a blink. The workshop stayed small, but it never owed anyone money. ";

static void op_bench(const hp_json *req) {
    int64_t id = hp_jint(req, "id", 0);
    int32_t want = (int32_t)hp_jint(req, "prompt_tokens", 512), gen = (int32_t)hp_jint(req, "gen_tokens", 128);
    int32_t runs = (int32_t)hp_jint(req, "runs", 3);
    hp_err e = {0};
    const char *finish = "stop";
    if (want + gen + 32 > W.n_ctx) {
        hp_fail(&e, "context_overflow", "%d + %d tokens do not fit into the context of %d.", want, gen, W.n_ctx);
        hp_ev_error("error", id, &e);
        return;
    }
    // a normal request: text, a question about it, and the header of the answer
    hp_msg none = {"user", "", NULL};
    hp_prompt p = {0};
    hp_prompt_qwen4(&p, "low", NULL, &none, 1, NULL);
    tokens body = {0}, tail = {0}, t = {0};
    static const char ask[] = "\n\nWrite a long and detailed essay about the economics of small workshops, based on this text.";
    tok_text(&tail, ask, strlen(ask), false);
    tok_canon(&tail, &p.p, p.answer, p.p.n);
    while (body.n < want) tok_text(&body, bench_text, sizeof bench_text - 1, false);
    int32_t n_body = want > tail.n ? want - tail.n : 0;
    tok_push(&t, body.t, n_body);
    tok_push(&t, tail.t, want - n_body < tail.n ? want - n_body : tail.n);

    for (int32_t r = 0; r < runs && !strcmp(finish, "stop"); r++) {
        run_stats st = {.t0 = 0};
        sampler s = {0};
        answer a = {.id = id, .silent = true};
        sampler_open(&s, req, true);
        s.no_end = true;
        state_clear();
        st.t0 = hp_now_us();
        bool ok = feed(&t, 0, t.n, true, id, 0, &e);
        W.a.llama_synchronize(W.ctx);
        st.t_prompt = hp_now_us();
        const char *f = ok ? write_answer(&a, &s, gen, &st, &e) : NULL;
        if (f && strcmp(f, "cancelled") != 0) {
            hp_jw w = hp_ev_begin("bench", id);
            hp_jw_kint(&w, "run", r + 1);
            hp_jw_kint(&w, "made_tokens", st.made);
            hp_jw_kint(&w, "draft_tokens", st.drafted);
            hp_jw_kint(&w, "draft_accepted", st.accepted);
            hp_jw_knum(&w, "prompt_tok_s", per_second(t.n, st.t_prompt - st.t0));
            hp_jw_knum(&w, "gen_tok_s", per_second(st.made - 1, st.t_end - st.t_first));
            hp_jw_knum(&w, "first_token_ms", (double)(st.t_first - st.t0) / 1000);
            hp_ev_send(&w);
        } else finish = f || !strcmp(e.code, "cancelled") ? "cancelled" : "error";
        hp_buf_free(&a.pending);
        sampler_close(&s);
    }
    state_clear();
    if (!strcmp(finish, "error")) hp_ev_error("error", id, &e);
    else {
        hp_jw w = hp_ev_begin("done", id);
        hp_jw_kstr(&w, "finish", finish);
        hp_ev_send(&w);
    }
    free(body.t);
    free(tail.t);
    free(t.t);
    hp_prompt_free(&p);
}

// ---- loading --------------------------------------------------------------

static bool load_progress(float v, void *ud) {
    static uint64_t last;
    uint64_t now = hp_now_ms();
    if (now - last >= 100 || v >= 1) {
        last = now;
        hp_jw w = hp_ev_begin("load", 0);
        hp_jw_knum(&w, "progress", v);
        hp_ev_send(&w);
    }
    return !hp_atomic_get(&W.closing);
}

static size_t gpu_free(void) {
    size_t f = 0, total = 0;
    if (W.gpu) W.a.ggml_backend_dev_memory(W.gpu, &f, &total);
    return f;
}

static void contexts_close(void) {
    if (W.batch) W.a.llama_batch_ext_free(W.batch);
    if (W.batch_dft) W.a.llama_batch_ext_free(W.batch_dft);
    if (W.dft) {
        if (W.h_on_device) W.a.llama_set_ctx_state_src(W.dft, NULL);
        W.a.llama_free(W.dft);
    }
    if (W.ctx) W.a.llama_free(W.ctx);
    free(W.h);
    W.h = NULL;
    W.ctx = W.dft = NULL;
    W.batch = W.batch_dft = NULL;
    W.h_on_device = false;
}

static bool contexts_open(struct llama_context_params cp, size_t expert_cache) {
    cp.moe_cache_size = expert_cache;
    cp.n_rs_seq = (uint32_t)W.n_draft;             // room to take back drafted tokens
    cp.n_outputs_max = 1 + (uint32_t)W.n_draft;    // the default reserves logits for a whole batch, 2 GB with this vocabulary
    cp.n_outputs_max_per_seq = cp.n_outputs_max;
    W.ctx = W.a.llama_init_from_model(W.model, cp);
    if (!W.ctx) return false;
    if (W.n_draft) {
        cp.ctx_type = LLAMA_CONTEXT_TYPE_MTP;
        cp.moe_cache_size = 0;
        cp.n_rs_seq = 0;
        cp.n_outputs_max = cp.n_outputs_max_per_seq = 1;
        cp.ctx_other = W.ctx;                      // shares the compute buffers
        W.dft = W.a.llama_init_from_model(W.model, cp);
        if (!W.dft) {
            contexts_close();
            return false;
        }
        W.n_h = W.a.llama_model_n_embd_nextn(W.model);
        W.h = hp_alloc((size_t)W.n_h * sizeof *W.h);
        W.a.llama_set_embeddings_nextn(W.ctx, true, false);
        W.a.llama_set_embeddings_nextn(W.dft, true, true);
        W.h_on_device = W.a.llama_set_embeddings_nextn_dev(W.ctx, true) && W.a.llama_set_ctx_state_src(W.dft, W.ctx);
        if (!W.h_on_device) {
            W.a.llama_set_ctx_state_src(W.dft, NULL);
            W.a.llama_set_embeddings_nextn_dev(W.ctx, false);
        }
        W.batch_dft = W.a.llama_batch_ext_init(W.dft);
    }
    W.batch = W.a.llama_batch_ext_init(W.ctx);
    W.n_ctx = (int32_t)W.a.llama_n_ctx(W.ctx);
    W.n_batch = (int32_t)W.a.llama_n_batch(W.ctx);
    return true;
}

#define NGRAM_TABLE "per_layer_token_embd"

// Bytes of the weights in all files of the model, without the n-gram table, which never goes to the GPU. 0 if unknown.
static size_t weight_bytes(const char *first) {
    char path[1200];
    size_t len = strlen(first), sum = 0;
    int one = 0, files = 1;
    // name-00001-of-00002.gguf
    bool split = len > 20 && sscanf(first + len - 20, "-%5d-of-%5d.gguf", &one, &files) == 2 && one == 1;
    for (int i = 1; i <= (split ? files : 1); i++) {
        hp_strcpy(path, sizeof path, first);
        if (split) hp_snprintf(path + len - 20, sizeof path - (len - 20), "-%05d-of-%05d.gguf", i, files);
        struct gguf_context *g = W.a.gguf_init_from_file(path, (struct gguf_init_params){.no_alloc = true});
        if (!g) return 0;
        for (int64_t t = 0; t < W.a.gguf_get_n_tensors(g); t++) {
            if (!hp_starts(W.a.gguf_get_tensor_name(g, t), NGRAM_TABLE)) sum += W.a.gguf_get_tensor_size(g, t);
        }
        W.a.gguf_free(g);
    }
    return sum;
}

static bool op_load(const hp_json *req, hp_err *e) {
    uint64_t t0 = hp_now_ms();
    const char *path = hp_jstr(req, "model", "");
    const char *memory = hp_jstr(req, "memory", "light");
    size_t reserve = (size_t)hp_jint(req, "vram_reserve_mib", 1024) * MIB;
    hp_strcpy(W.cache_dir, sizeof W.cache_dir, hp_jstr(req, "cache_dir", ""));
    if (W.cache_dir[0]) hp_mkdirs(W.cache_dir);

    hp_sys_sample sys = {0};
    hp_sample_system(&sys);
    // the graphics driver may need a helper program while it starts, the model never does: the file is opened behind the lock
    if (!hp_engine_open(&W.a, hp_jstr(req, "engine", ""), e) || !hp_lock_down(e)) return false;
    W.a.llama_log_set(engine_log, NULL);
    for (size_t i = 0; i < W.a.ggml_backend_dev_count() && !W.gpu; i++) {
        ggml_backend_dev_t d = W.a.ggml_backend_dev_get(i);
        if (W.a.ggml_backend_dev_type(d) == GGML_BACKEND_DEVICE_TYPE_GPU) W.gpu = d;
    }
    size_t free0 = gpu_free();
    // without a graphics card the CPU computes everything from the file pages
    if (!W.gpu && !strcmp(memory, "light")) memory = "balanced";
    bool light = !strcmp(memory, "light");
    // light: experts that are not in the cache come straight from the SSD and are not kept in RAM
    if (light) hp_setenv("LLAMA_MOE_CACHE_DIRECT_IO", "1");
    // beside a GPU the CPU threads have little to do, so they sleep at once instead of spinning for 200 ms
    if (W.gpu) hp_setenv("KMP_BLOCKTIME", "0");
    // Where the weights go. Attention, routing and output layers: GPU. Experts (most of the bytes, few used per token):
    // host memory, with the most used ones cached on the GPU. The n-gram table: stays on the SSD, a few rows are read per token.
    size_t weights = weight_bytes(path);
    W.tiny = strstr(path, "IQ1_") || strstr(path, "IQ2_XXS");
    // beside the weights the contexts need about 1 GB and up to 32 KB for each token
    size_t room = 1024 * MIB + (size_t)hp_jint(req, "ctx", 16384) * 32 * 1024;
    bool all_on_gpu = W.gpu && weights && free0 > weights + reserve + room;
    struct llama_model_tensor_buft_override over[3] = {{0}};
    int n_over = 0;
    over[n_over++] = (struct llama_model_tensor_buft_override){NGRAM_TABLE, W.a.ggml_backend_cpu_buffer_type()};
    if (!all_on_gpu) {
        over[n_over++] = (struct llama_model_tensor_buft_override){"\\.ffn_(up|down|gate|gate_up)_(ch|)exps", W.a.ggml_backend_cpu_buffer_type()};
    }
    ggml_backend_dev_t devs[2] = {W.gpu, NULL};
    struct llama_model_params mp = W.a.llama_model_default_params();
    mp.devices = W.gpu ? devs : NULL;
    mp.split_mode = LLAMA_SPLIT_MODE_NONE;
    mp.n_gpu_layers = W.gpu ? -1 : 0;
    mp.tensor_buft_overrides = over;
    mp.load_mode = strcmp(memory, "fast") != 0 ? LLAMA_LOAD_MODE_MMAP : LLAMA_LOAD_MODE_NONE;
    mp.lazy_mode = LLAMA_LAZY_MODE_ON;
    mp.use_extra_bufts = false;                  // no second copy of weights for the CPU: 7 GB, and no quicker
    W.n_draft = (int32_t)hp_jint(req, "draft_tokens", -1);
    // A wrong guess costs experts that have to be brought in for nothing. That is more than right guesses save, unless
    // all experts are at hand.
    if (W.n_draft < 0) W.n_draft = W.gpu && !all_on_gpu ? 0 : 2;
    if (W.n_draft > MAX_DRAFT) W.n_draft = MAX_DRAFT;
    mp.load_mtp = W.n_draft > 0;
    mp.progress_callback = load_progress;
    W.model = W.a.llama_model_load_from_file(path, mp);
    if (!W.model) return hp_fail(e, "load_failed", "The model could not be loaded. %s", last_error);
    W.vocab = W.a.llama_model_get_vocab(W.model);
    W.n_vocab = W.a.llama_vocab_n_tokens(W.vocab);

    char arch[64] = "";
    W.a.llama_model_meta_val_str(W.model, "general.architecture", arch, sizeof arch);
    if (!hp_starts(arch, "qwen4")) {
        return hp_fail(e, "unsupported_model", "This version runs Qwen4 models. The file contains a %s model.", arch);
    }
    tokens te = {0};
    tok_text(&te, "</think>", 8, true);
    if (te.n != 1) return hp_fail(e, "unsupported_model", "The model file has no thinking marker in its vocabulary.");
    W.think_end = te.t[0];
    free(te.t);
    if (W.a.llama_model_n_layer_nextn(W.model) < 1) W.n_draft = 0;

    struct llama_context_params cp = W.a.llama_context_default_params();
    cp.n_ctx = (uint32_t)hp_jint(req, "ctx", 16384);
    // Every batch of a prompt brings in most experts once. From the SSD that is slow enough to prefer fewer, larger batches,
    // if the card has room for them beside a good cache.
    cp.n_batch = cp.n_ubatch = light && !all_on_gpu && free0 > 10240 * MIB && cp.n_ctx >= 8192 ? 4096 : 2048;
    cp.n_seq_max = 1;
    cp.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_AUTO;
    cp.no_perf = true;

    // What the contexts need is only known once they exist: open them without the expert cache, and give it what is left.
    size_t cache = 0;
    if (W.gpu && !all_on_gpu) {
        if (!contexts_open(cp, 0)) {
            return hp_fail(e, "out_of_memory", "Not enough free video memory for a context of %u tokens. Choose a smaller context or close other programs. %s",
                           cp.n_ctx, last_error);
        }
        size_t left = gpu_free();
        contexts_close();
        cache = left > reserve ? left - reserve : 0;
        if (weights && cache > weights) cache = weights;
    }
    // With the experts on the GPU the CPU has next to nothing to compute, and more threads would only wait for each other.
    // Without a cache it computes all of them, but a third thread is the last one that makes that quicker (measured: 27, 30
    // and 30 tokens/s with 2, 3 and 8). Without a graphics card it has everything to do.
    int32_t asked = (int32_t)hp_jint(req, "threads", 0), many = sys.cpu_cores > 10 ? 8 : sys.cpu_cores > 3 ? sys.cpu_cores - 2 : 1, threads;
    bool ok;
    for (;;) {
        threads = asked > 0 ? asked : !W.gpu ? many : all_on_gpu || cache ? 2 : 3;
        cp.n_threads = cp.n_threads_batch = threads;
        ok = contexts_open(cp, cache);
        if (ok || !cache) break;
        cache = cache > 1024 * MIB ? cache - 1024 * MIB : 0;
    }
    if (!ok) return hp_fail(e, "out_of_memory", "Not enough memory for a context of %u tokens. %s", cp.n_ctx, last_error);

    hp_snprintf(W.model_key, sizeof W.model_key, "%s|%lld|%lld|%d|%d|2|", HP_ENGINE_BUILD, (long long)weights,
                (long long)hp_file_mtime_ms(path), W.n_draft > 0, W.n_h);

    // the first request compiles GPU kernels and fills caches: do that now
    llama_token warm[2] = {W.think_end, W.think_end};
    if (!run_batch(warm, 2, 1, e)) return false;
    state_clear();

    char desc[160] = "";
    W.a.llama_model_desc(W.model, desc, sizeof desc);
    hp_jw w = hp_ev_begin("ready", 0);
    hp_jw_key(&w, "info");
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "description", desc);
    hp_jw_kstr(&w, "architecture", arch);
    hp_jw_kint(&w, "ctx", W.n_ctx);
    hp_jw_kint(&w, "load_ms", (int64_t)(hp_now_ms() - t0));
    size_t free1 = gpu_free();
    hp_jw_kint(&w, "vram_bytes", free0 > free1 ? (int64_t)(free0 - free1) : 0);
    hp_jw_kint(&w, "expert_cache_bytes", (int64_t)cache);
    hp_jw_kint(&w, "draft_tokens", W.n_draft);
    hp_jw_kint(&w, "threads", threads);
    hp_jw_kstr(&w, "memory", memory);
    hp_jw_kstr(&w, "gpu", W.gpu ? W.a.ggml_backend_dev_description(W.gpu) : NULL);
    hp_jw_kstr(&w, "gpu_error", W.a.gpu_error.code[0] ? W.a.gpu_error.msg : NULL);
    hp_jw_end(&w);
    hp_ev_send(&w);
    return true;
}

// ---- main loop ------------------------------------------------------------

static void take_line(const char *s, size_t n) {
    hp_json *req = hp_json_parse(s, n, NULL);
    if (!req) return;
    if (!strcmp(hp_jstr(req, "op", ""), "cancel")) {
        hp_atomic_set(&W.cancel_id, (long)hp_jint(req, "id", 0));
        hp_media_cancel();
        hp_json_free(req);
        return;
    }
    job *j = hp_alloc(sizeof *j);
    j->req = req;
    hp_lock(&W.lock);
    if (W.tail) W.tail->next = j;
    else W.head = j;
    W.tail = j;
    hp_cond_signal(&W.wake);
    hp_unlock(&W.lock);
}

static void reader(void *arg) {
    hp_buf line = {0};
    char *b = hp_alloc(65536);
    for (int64_t n; (n = hp_stdio_read(b, 65536)) > 0;) {
        const char *s = b, *end = b + n;
        for (const char *nl; (nl = memchr(s, '\n', (size_t)(end - s))) != NULL; s = nl + 1) {
            hp_buf_add(&line, s, (size_t)(nl - s));
            take_line(hp_buf_cstr(&line), line.n);
            if (line.cap > 1 << 20) hp_buf_free(&line);     // a picture to edit was in it
            else hp_buf_clear(&line);
        }
        hp_buf_add(&line, s, (size_t)(end - s));
    }
    // the server closed the pipe or is gone
    hp_atomic_set(&W.closing, 1);
    hp_lock(&W.lock);
    hp_cond_signal(&W.wake);
    hp_unlock(&W.lock);
    // a load or a batch can take long, and the operating system frees everything faster than the engine does
    hp_sleep_ms(3000);
    _Exit(0);
}

int hp_worker_main(void) {
    if (!hp_stdio_take()) return 2;
    hp_mutex_init(&W.lock);
    hp_cond_init(&W.wake);
    hp_thread_detach(hp_thread_start(reader, NULL));
    bool media = false;                                 // this process makes images or videos, see worker_media.h
    for (;;) {
        hp_lock(&W.lock);
        while (!W.head && !hp_atomic_get(&W.closing)) hp_cond_wait(&W.wake, &W.lock);
        job *j = W.head;
        if (j && !(W.head = j->next)) W.tail = NULL;
        hp_unlock(&W.lock);
        if (!j || hp_atomic_get(&W.closing)) _Exit(0);
        const char *op = hp_jstr(j->req, "op", "");
        hp_err e = {0};
        if (!strcmp(op, "load") && !W.model && !media) {
            media = hp_jstr(j->req, "kind", NULL) != NULL;
            if (!(media ? hp_media_load(j->req, &e) : op_load(j->req, &e))) {
                hp_ev_error("fatal", 0, &e);
                _Exit(1);
            }
        } else if (!strcmp(op, "chat") && W.ctx) op_chat(j->req);
        else if (!strcmp(op, "bench") && W.ctx) op_bench(j->req);
        else if (!strcmp(op, "make") && media) hp_media_make(j->req);
        hp_json_free(j->req);
        free(j);
    }
}
