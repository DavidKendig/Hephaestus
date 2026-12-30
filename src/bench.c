#include <stdlib.h>
#include <string.h>

#include "app.h"

#define KEEP_RESULTS 20
#define MAX_RUNS 10

typedef struct bench {
    hp_app *a;
    hp_call *call;
    int prompt, gen, runs;
    char model[300];
    hp_load_opts opts;
} bench;

static int by_value(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double median(double *v, int n) {
    qsort(v, (size_t)n, sizeof *v, by_value);
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

// Puts a result in front of the list and writes the list to the disk. a->lock is held.
static void keep(hp_app *a, const hp_buf *result) {
    hp_buf all = {0};
    hp_buf_str(&all, "[");
    hp_buf_add(&all, a->bench_results.p, a->bench_results.n);
    hp_buf_str(&all, "]");
    hp_json *old = hp_json_parse(all.p, all.n, NULL);
    hp_buf_clear(&all);
    hp_buf_add(&all, result->p, result->n);
    int n = 1;
    HP_JEACH(it, old) {
        if (n++ == KEEP_RESULTS) break;
        hp_buf_ch(&all, ',');
        hp_jw w = hp_jw_to(&all);
        hp_jw_value(&w, it);
    }
    hp_json_free(old);
    hp_buf_free(&a->bench_results);
    a->bench_results = all;
    hp_buf file = {0};
    hp_buf_fmt(&file, "[%s]\n", all.p);
    hp_write_file(a->bench_path, file.p, file.n, NULL);
    hp_buf_free(&file);
}

static void run(void *arg) {
    bench *b = arg;
    hp_app *a = b->a;
    double prompt[MAX_RUNS], gen[MAX_RUNS], first[MAX_RUNS];
    int n = 0;
    int64_t drafted = 0, accepted = 0;
    bool done = false, ok = false;
    hp_err e = {0};
    hp_metrics_watch(a->metrics);
    while (!done) {
        hp_json *ev;
        int position;
        if (!hp_call_next(b->call, 250, &ev, &position, &e)) break;
        hp_lock(&a->lock);
        bool cancel = a->bench_cancel;
        hp_unlock(&a->lock);
        const char *kind = hp_jstr(ev, "ev", "");
        if (!strcmp(kind, "bench") && n < MAX_RUNS) {
            prompt[n] = hp_jnum(ev, "prompt_tok_s", 0);
            gen[n] = hp_jnum(ev, "gen_tok_s", 0);
            first[n++] = hp_jnum(ev, "first_token_ms", 0);
            drafted += hp_jint(ev, "draft_tokens", 0);
            accepted += hp_jint(ev, "draft_accepted", 0);
            hp_lock(&a->lock);
            a->bench_progress = (double)n / b->runs;
            hp_unlock(&a->lock);
        } else if (!strcmp(kind, "done")) {
            done = true;
            ok = n == b->runs;
        } else if (!strcmp(kind, "error")) {
            hp_fail(&e, hp_jstr(ev, "code", "failed"), "%s", hp_jstr(ev, "message", ""));
            done = true;
        }
        hp_json_free(ev);
        if (cancel) break;
    }
    hp_peaks peaks;
    hp_metrics_watched(a->metrics, &peaks);
    hp_call_end(b->call);

    hp_lock(&a->lock);
    if (ok) {
        hp_buf r = {0};
        hp_jw w = hp_jw_to(&r);
        hp_jw_obj(&w);
        hp_jw_kint(&w, "at_ms", hp_unix_ms());
        hp_jw_kstr(&w, "model_id", b->model);
        hp_jw_kstr(&w, "memory", hp_memory_names[b->opts.memory]);
        hp_jw_kint(&w, "ctx", b->opts.ctx);
        hp_jw_kint(&w, "draft_tokens", b->opts.draft_tokens);
        hp_jw_kint(&w, "prompt_tokens", b->prompt);
        hp_jw_kint(&w, "gen_tokens", b->gen);
        hp_jw_kint(&w, "runs", b->runs);
        hp_jw_knum(&w, "prompt_tok_s", median(prompt, n));
        hp_jw_knum(&w, "gen_tok_s", median(gen, n));
        hp_jw_knum(&w, "gen_tok_s_min", gen[0]);        // sorted by median()
        hp_jw_knum(&w, "gen_tok_s_max", gen[n - 1]);
        hp_jw_knum(&w, "first_token_ms", median(first, n));
        hp_jw_kint(&w, "drafted", drafted);
        hp_jw_kint(&w, "draft_accepted", accepted);
        hp_jw_kint(&w, "peak_model_ram", (int64_t)peaks.model_ram);
        hp_jw_kint(&w, "peak_model_private", (int64_t)peaks.model_private);
        hp_jw_key(&w, "peak_vram");
        if (peaks.vram) hp_jw_int(&w, (int64_t)peaks.vram);
        else hp_jw_null(&w);
        hp_jw_knum(&w, "avg_cpu", peaks.cpu);
        hp_jw_key(&w, "avg_gpu");
        if (peaks.vram) hp_jw_num(&w, peaks.gpu);
        else hp_jw_null(&w);
        hp_jw_end(&w);
        keep(a, &r);
        hp_buf_free(&r);
    }
    a->bench_error = e;
    a->bench_running = false;
    hp_unlock(&a->lock);
    free(b);
}

static bool range(const hp_json *body, const char *key, int low, int high, int *v, hp_err *e) {
    const hp_json *j = hp_jget(body, key);
    if (!j) return true;
    if (j->type != HP_JNUM || !(j->num >= low && j->num <= high)) return hp_fail(e, "bad_setting", "%s must be from %d to %d.", key, low, high);
    *v = (int)j->num;
    return true;
}

bool hp_bench_start(hp_app *a, const hp_json *body, hp_err *e) {
    bench *b = hp_alloc(sizeof *b);
    *b = (bench){.a = a, .prompt = 512, .gen = 128, .runs = 3};
    hp_buf line = {0};
    bool ok = range(body, "prompt_tokens", 16, 32768, &b->prompt, e) && range(body, "gen_tokens", 8, 2048, &b->gen, e) &&
              range(body, "runs", 1, MAX_RUNS, &b->runs, e);
    if (ok) {
        hp_buf_fmt(&line, "{\"op\":\"bench\",\"prompt_tokens\":%d,\"gen_tokens\":%d,\"runs\":%d", b->prompt, b->gen, b->runs);
        hp_lock(&a->lock);
        if (a->bench_running) ok = hp_fail(e, "busy", "A benchmark is running already.");
        else if (!hp_model_loaded(a->model, b->model, sizeof b->model, &b->opts)) ok = hp_fail(e, "no_model", "No chat model is loaded. Load one first.");
        else if (!(b->call = hp_call_begin(a->model, HP_CHAT, b->model, &line, true, e))) ok = false;
        else {
            if (a->bench_thread) hp_thread_join(a->bench_thread);    // it has finished: bench_running was false
            a->bench_running = true;
            a->bench_cancel = false;
            a->bench_progress = 0;
            memset(&a->bench_error, 0, sizeof a->bench_error);
            a->bench_thread = hp_thread_start(run, b);
        }
        hp_unlock(&a->lock);
    }
    hp_buf_free(&line);
    if (!ok) free(b);
    return ok;
}

void hp_bench_cancel(hp_app *a) {
    hp_lock(&a->lock);
    a->bench_cancel = true;
    hp_unlock(&a->lock);
}

void hp_bench_json(hp_app *a, hp_jw *w) {
    hp_jw_obj(w);
    hp_jw_kbool(w, "running", a->bench_running);
    hp_jw_key(w, "progress");
    if (a->bench_running) hp_jw_num(w, a->bench_progress);
    else hp_jw_null(w);
    hp_jw_key(w, "error");
    if (a->bench_error.code[0]) {
        hp_jw_obj(w);
        hp_jw_kstr(w, "code", a->bench_error.code);
        hp_jw_kstr(w, "message", a->bench_error.msg);
        hp_jw_end(w);
    } else hp_jw_null(w);
    hp_jw_key(w, "results");
    hp_buf_fmt(w->out, "[%s]", hp_buf_cstr(&a->bench_results));
    w->comma = true;
    hp_jw_end(w);
}

void hp_bench_open(hp_app *a) {
    hp_buf f = {0};
    if (!hp_read_file(a->bench_path, &f, 1 << 20, NULL)) return;
    hp_json *j = hp_json_parse(f.p, f.n, NULL);
    if (j && j->type == HP_JARR) {
        HP_JEACH(it, j) {
            if (it != j->child) hp_buf_ch(&a->bench_results, ',');
            hp_jw w = hp_jw_to(&a->bench_results);
            hp_jw_value(&w, it);
        }
    }
    hp_json_free(j);
    hp_buf_free(&f);
}
