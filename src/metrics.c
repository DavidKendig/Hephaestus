#include "metrics.h"

#include <stdlib.h>
#include <string.h>

#define KEEP 120
#define ASLEEP_AFTER_MS 10000

// ---- NVML, the driver's library for reading NVIDIA cards ------------------

typedef struct { unsigned long long total, free, used; } nv_memory;
typedef struct { unsigned int gpu, memory; } nv_load;
typedef void *nv_device;

typedef struct nvml {
    int (*init)(void);
    int (*shutdown)(void);
    int (*device)(unsigned int, nv_device *);
    int (*name)(nv_device, char *, unsigned int);
    int (*memory)(nv_device, nv_memory *);
    int (*load)(nv_device, nv_load *);
    int (*power)(nv_device, unsigned int *);
    nv_device dev;
    bool ok, on;
} nvml;

static void nvml_open(nvml *n) {
#ifdef _WIN32
    hp_dl *l = hp_dl_open("nvml.dll", NULL);
#else
    hp_dl *l = hp_dl_open("libnvidia-ml.so.1", NULL);
#endif
    if (!l) return;
#define SYM(field, symbol) *(void **)&n->field = hp_dl_sym(l, symbol)
    SYM(init, "nvmlInit_v2");
    SYM(shutdown, "nvmlShutdown");
    SYM(device, "nvmlDeviceGetHandleByIndex_v2");
    SYM(name, "nvmlDeviceGetName");
    SYM(memory, "nvmlDeviceGetMemoryInfo");
    SYM(load, "nvmlDeviceGetUtilizationRates");
    SYM(power, "nvmlDeviceGetPowerUsage");
#undef SYM
    n->ok = n->init && n->shutdown && n->device && n->name && n->memory && n->load && n->power;
}

// Off while nobody looks: an open NVML session can keep a laptop's graphics card awake.
static void nvml_on(nvml *n, bool on) {
    if (!n->ok || n->on == on) return;
    if (!on) {
        n->shutdown();
        n->on = false;
    } else if (n->init() == 0) {
        n->on = n->device(0, &n->dev) == 0;
        if (!n->on) n->shutdown();
    }
}

// ---- sampling -------------------------------------------------------------

typedef struct sample {
    int64_t t;
    double cpu, cpu_model, tok_s;
    uint64_t ram_used, ram_total, model_ram, model_private, host_ram, vram_used, vram_total;
    int gpu, watts;              // -1: unknown
    const char *phase;
    bool has_model;
} sample;

struct hp_metrics {
    hp_model *model;
    hp_hardware hw;
    nvml nv;
    hp_mutex lock;
    hp_cond wake;
    hp_thread *thread;
    bool quit, watching;
    uint64_t asked;              // when somebody last wanted samples
    sample ring[KEEP];
    int first, n;
    hp_peaks peaks;
};

typedef struct previous {
    bool valid;
    uint64_t ms, busy, total, model_cpu, tokens, phase_no;
    int64_t pid;
} previous;

static void take(hp_metrics *x, previous *p, sample *s) {
    hp_sys_sample sys = {0};
    hp_proc_sample host = {0}, mp = {0};
    hp_model_sample m;
    uint64_t now = hp_now_ms();
    memset(s, 0, sizeof *s);
    hp_sample_system(&sys);
    hp_sample_process(0, &host);
    hp_model_sample_now(x->model, &m);
    s->has_model = m.pid && hp_sample_process(m.pid, &mp);
    s->t = hp_unix_ms();
    s->ram_total = sys.ram_total;
    s->ram_used = sys.ram_total - sys.ram_available;
    s->host_ram = host.rss;
    s->model_ram = mp.rss;
    s->model_private = mp.private_bytes;
    s->phase = m.phase;
    double dt = p->valid && now > p->ms ? (double)(now - p->ms) / 1000 : 0;
    if (dt > 0) {
        if (sys.cpu_total > p->total) s->cpu = 100.0 * (double)(sys.cpu_busy - p->busy) / (double)(sys.cpu_total - p->total);
        if (s->has_model && m.pid == p->pid && mp.cpu_us >= p->model_cpu && sys.cpu_count) {
            s->cpu_model = 100.0 * (double)(mp.cpu_us - p->model_cpu) / 1e6 / dt / sys.cpu_count;
        }
        uint64_t before = m.phase_no == p->phase_no ? p->tokens : 0;
        if (m.tokens > before) s->tok_s = (double)(m.tokens - before) / dt;
    }
    *p = (previous){true, now, sys.cpu_busy, sys.cpu_total, mp.cpu_us, m.tokens, m.phase_no, m.pid};
    s->gpu = s->watts = -1;
    if (x->nv.on) {
        nv_memory mem;
        nv_load load;
        unsigned int mw;
        if (x->nv.memory(x->nv.dev, &mem) == 0) {
            s->vram_used = mem.used;
            s->vram_total = mem.total;
        }
        if (x->nv.load(x->nv.dev, &load) == 0) s->gpu = (int)load.gpu;
        if (x->nv.power(x->nv.dev, &mw) == 0) s->watts = (int)((mw + 500) / 1000);
    }
}

static void peak(uint64_t *a, uint64_t v) {
    if (v > *a) *a = v;
}

static void sampler(void *arg) {
    hp_metrics *x = arg;
    previous p = {0};
    hp_lock(&x->lock);
    while (!x->quit) {
        if (!x->watching && hp_now_ms() - x->asked > ASLEEP_AFTER_MS) {
            nvml_on(&x->nv, false);
            p.valid = false;
            x->n = 0;
            hp_cond_wait(&x->wake, &x->lock);
            continue;
        }
        hp_unlock(&x->lock);
        bool first = !p.valid;
        sample s;
        nvml_on(&x->nv, true);
        take(x, &p, &s);
        hp_lock(&x->lock);
        if (!first) {               // the first one has no differences to compute loads from
            x->ring[(x->first + x->n) % KEEP] = s;
            if (x->n < KEEP) x->n++;
            else x->first = (x->first + 1) % KEEP;
            if (x->watching) {
                peak(&x->peaks.model_ram, s.model_ram);
                peak(&x->peaks.model_private, s.model_private);
                peak(&x->peaks.vram, s.vram_used);
                x->peaks.cpu += s.cpu_model;
                x->peaks.gpu += s.gpu > 0 ? s.gpu : 0;
                x->peaks.n++;
            }
        }
        uint64_t end = hp_now_ms() + (first ? 250 : 1000);
        for (uint64_t now; !x->quit && (now = hp_now_ms()) < end;) hp_cond_wait_ms(&x->wake, &x->lock, (uint32_t)(end - now));
    }
    nvml_on(&x->nv, false);
    hp_unlock(&x->lock);
}

hp_metrics *hp_metrics_open(hp_model *m) {
    hp_metrics *x = hp_alloc(sizeof *x);
    x->model = m;
    hp_mutex_init(&x->lock);
    hp_cond_init(&x->wake);
    hp_sys_sample sys = {0};
    hp_sample_system(&sys);
    x->hw.cores = sys.cpu_cores;
    x->hw.threads = sys.cpu_count;
    x->hw.ram_total = sys.ram_total;
    hp_cpu_name(x->hw.cpu, sizeof x->hw.cpu);
    nvml_open(&x->nv);
    nvml_on(&x->nv, true);
    if (x->nv.on) {
        nv_memory mem;
        if (x->nv.name(x->nv.dev, x->hw.gpu, sizeof x->hw.gpu) != 0) x->hw.gpu[0] = 0;
        if (x->nv.memory(x->nv.dev, &mem) == 0) x->hw.vram_total = mem.total;
    }
    nvml_on(&x->nv, false);
    x->asked = hp_now_ms() - 2 * ASLEEP_AFTER_MS;
    x->thread = hp_thread_start(sampler, x);
    return x;
}

void hp_metrics_close(hp_metrics *x) {
    if (!x) return;
    hp_lock(&x->lock);
    x->quit = true;
    hp_cond_broadcast(&x->wake);
    hp_unlock(&x->lock);
    hp_thread_join(x->thread);
    hp_cond_free(&x->wake);
    hp_mutex_free(&x->lock);
    free(x);
}

const hp_hardware *hp_metrics_hardware(const hp_metrics *x) {
    return &x->hw;
}

static void bytes_or_null(hp_jw *w, const char *key, uint64_t v, bool known) {
    hp_jw_key(w, key);
    if (known) hp_jw_int(w, (int64_t)v);
    else hp_jw_null(w);
}

void hp_metrics_json(hp_metrics *x, int64_t after, hp_jw *w) {
    hp_lock(&x->lock);
    x->asked = hp_now_ms();
    hp_cond_broadcast(&x->wake);
    hp_jw_arr(w);
    for (int i = 0; i < x->n; i++) {
        const sample *s = &x->ring[(x->first + i) % KEEP];
        if (s->t <= after) continue;
        hp_jw_obj(w);
        hp_jw_kint(w, "t", s->t);
        hp_jw_knum(w, "cpu", s->cpu);
        hp_jw_knum(w, "cpu_model", s->cpu_model);
        hp_jw_kint(w, "ram_used", (int64_t)s->ram_used);
        hp_jw_kint(w, "ram_total", (int64_t)s->ram_total);
        hp_jw_kint(w, "model_ram", (int64_t)s->model_ram);
        hp_jw_kint(w, "model_private", (int64_t)s->model_private);
        hp_jw_kint(w, "host_ram", (int64_t)s->host_ram);
        bytes_or_null(w, "vram_used", s->vram_used, s->vram_total > 0);
        bytes_or_null(w, "vram_total", s->vram_total, s->vram_total > 0);
        bytes_or_null(w, "gpu", (uint64_t)s->gpu, s->gpu >= 0);
        bytes_or_null(w, "gpu_watts", (uint64_t)s->watts, s->watts >= 0);
        hp_jw_kstr(w, "phase", s->phase);
        hp_jw_knum(w, "tok_s", s->tok_s);
        hp_jw_end(w);
    }
    hp_jw_arr_end(w);
    hp_unlock(&x->lock);
}

void hp_metrics_watch(hp_metrics *x) {
    hp_lock(&x->lock);
    memset(&x->peaks, 0, sizeof x->peaks);
    x->watching = true;
    hp_cond_broadcast(&x->wake);
    hp_unlock(&x->lock);
}

void hp_metrics_watched(hp_metrics *x, hp_peaks *out) {
    hp_lock(&x->lock);
    x->watching = false;
    *out = x->peaks;
    if (out->n) {
        out->cpu /= out->n;
        out->gpu /= out->n;
    }
    hp_unlock(&x->lock);
}
