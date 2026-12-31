#include "worker_media.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine_build.h"
#include "media.h"
#include "stable-diffusion.h"

#define MIB ((size_t)1 << 20)

// From the ggml libraries of this engine. Their header is not included, because llama.cpp's has the same name.
void ggml_backend_load_all_from_path(const char *dir);
void *ggml_backend_dev_by_type(int type);            // the first one of this type, or NULL
const char *ggml_backend_dev_name(void *dev);
const char *ggml_backend_dev_description(void *dev);
enum { GPU = 1, INTEGRATED_GPU = 2 };

#define SD_FUNCTIONS(X) \
    X(sd_set_log_callback) X(sd_get_last_error) X(sd_device_memory) \
    X(sd_ctx_opt_create) X(sd_img_gen_opt_create) X(sd_vid_gen_opt_create) X(sd_opt_free) \
    X(sd_opt_set_bool) X(sd_opt_set_int) X(sd_opt_set_float) X(sd_opt_set_string) X(sd_opt_set_floats) X(sd_opt_set_loras) X(sd_opt_set_tensors) \
    X(sd_ctx_create) X(sd_ctx_get_dgl_ctx) X(sd_ctx_preload_models) \
    X(sd_ctx_set_file_access_callback) X(sd_ctx_set_progress_callback) X(sd_cancel_generation) \
    X(sd_generate_image) X(sd_generate_video) X(sd_result_get_image) X(sd_result_get_video) X(sd_result_free) \
    X(sd_tensor_dim) X(sd_dgl_ctx_set) X(sd_dgl_run) X(sd_dgl_result_root) X(sd_dgl_result_free) \
    X(sd_dgl_value_field) X(sd_dgl_value_get_bytes) X(sd_dgl_value_tensor)
#define GGML_FUNCTIONS(X) X(ggml_backend_load_all_from_path) X(ggml_backend_dev_by_type)
#define GGML_BASE_FUNCTIONS(X) X(ggml_backend_dev_name) X(ggml_backend_dev_description)

enum { READ, DRAW, DECODE, PACK, STAGES };

typedef struct media {
#define X(name) __typeof__(&name) name;
    SD_FUNCTIONS(X)
    GGML_FUNCTIONS(X)
    GGML_BASE_FUNCTIONS(X)
#undef X
    hp_err gpu_error;                    // set if the engine was installed for a graphics card and cannot use one: why
    char gpu[64], gpu_name[160];         // empty: CPU only
    const hp_media *m;
    char path[HP_MEDIA_FILES][1200];     // the only files the engine may read,
    char lora[HP_LORAS][1200];           // together with the LoRAs of the job
    hp_err why;                          // why there is no result, if it is not for the engine to say
    sd_ctx_t *ctx;

    hp_atomic running;                   // the id of the job, 0: none. The reader thread looks at it
    int64_t id;                          // the same for the main thread
    int stage;
    int64_t steps, drawn;                // drawing: how many there are, 0 before it has begun, and how many are done
    uint64_t since, told;                // when the stage began, and when the server heard of it last
    uint64_t ms[STAGES];
} media;

static media M;
static char last_error[400];             // latest error line of the engine, for messages to the administrator

// ---- the engine's libraries -----------------------------------------------

// The levels below INFO contain the whole prompt. The log file must not.
static void engine_log(enum sd_log_level_t level, const char *text, void *ud) {
    if (level < SD_LOG_INFO) return;
    fputs(text, stderr);
    if (level != SD_LOG_ERROR) return;
    hp_strcpy(last_error, sizeof last_error, text);
    // "message --- file.cpp:12"
    char *end = strstr(last_error, " --- ");
    if (!end) end = strchr(last_error, '\n');
    if (end) *end = 0;
}

// See open_gpu in engine_api.c.
static bool open_gpu(const hp_dirent *f, void *dir) {
    if (f->is_dir || !hp_starts(f->name, HP_DL_PREFIX "ggml-") || !hp_ends(f->name, HP_DL_EXT) ||
        hp_starts(f->name, HP_DL_PREFIX "ggml-cpu") || hp_starts(f->name, HP_DL_PREFIX "ggml-base")) return true;
    char path[1200];
    hp_snprintf(path, sizeof path, "%s/%s", (const char *)dir, f->name);
    hp_dl_open(path, &M.gpu_error); // stays loaded
    return true;
}

static bool engine_open(const char *dir, hp_err *e) {
    char path[1200];
    hp_buf man = {0};
    hp_snprintf(path, sizeof path, "%s/hephaestus-engine.json", dir);
    if (!hp_read_file(path, &man, 65536, NULL)) {
        return hp_fail(e, "engine_missing", "The engine for images and videos is not installed in %s. Run " HP_INSTALL_MEDIA ".", dir);
    }
    hp_json *j = hp_json_parse(hp_buf_cstr(&man), man.n, NULL);
    bool same = !strcmp(hp_jstr(j, "build", ""), HP_MEDIA_ENGINE_BUILD);
    bool wants_gpu = strcmp(hp_jstr(j, "backend", "cpu"), "cpu") != 0;
    hp_json_free(j);
    hp_buf_free(&man);
    if (!same) {
        return hp_fail(e, "engine_mismatch", "The engine for images and videos in %s is not version " HP_MEDIA_ENGINE_BUILD
                       ". Run " HP_INSTALL_MEDIA " again.", dir);
    }
    // For a video format it cannot write itself the engine would look for the program ffmpeg. No program may run here.
    hp_setenv("SD_FFMPEG_PATH", "/none/|");

    static const char *const names[] = {"ggml-base", "ggml", "stable-diffusion"};
    hp_dl *lib[3];
    hp_err why = {0};
    for (size_t i = 0; i < 3; i++) {
        hp_snprintf(path, sizeof path, "%s/" HP_DL_PREFIX "%s" HP_DL_EXT, dir, names[i]);
        if (!(lib[i] = hp_dl_open(path, &why))) {
            return hp_fail(e, why.code, "The engine for images and videos did not start. If the graphics card or its driver has changed, run "
                           HP_INSTALL_MEDIA " again. On Windows it also needs the Microsoft Visual C++ Redistributable. %s", why.msg);
        }
    }
#define LIB 2
#define X(name) \
    if (!(M.name = (__typeof__(M.name))hp_dl_sym(lib[LIB], #name))) \
        return hp_fail(e, "engine_mismatch", "The engine for images and videos has no function %s.", #name);
    SD_FUNCTIONS(X)
#undef LIB
#define LIB 1
    GGML_FUNCTIONS(X)
#undef LIB
#define LIB 0
    GGML_BASE_FUNCTIONS(X)
#undef LIB
#undef X
    M.sd_set_log_callback(engine_log, NULL, false);
    hp_list_dir(dir, open_gpu, (void *)dir);
    M.ggml_backend_load_all_from_path(dir);
    void *dev = M.ggml_backend_dev_by_type(GPU);
    if (!dev) dev = M.ggml_backend_dev_by_type(INTEGRATED_GPU);
    if (dev) {
        hp_strcpy(M.gpu, sizeof M.gpu, M.ggml_backend_dev_name(dev));
        hp_strcpy(M.gpu_name, sizeof M.gpu_name, M.ggml_backend_dev_description(dev));
    }
    if (M.gpu[0] || !wants_gpu) memset(&M.gpu_error, 0, sizeof M.gpu_error);
    else if (!M.gpu_error.code[0]) hp_fail(&M.gpu_error, "no_gpu", "The engine for images and videos found no graphics card it can use.");
    return true;
}

static size_t gpu_free(void) {
    size_t f = 0, total = 0;
    if (M.gpu[0]) M.sd_device_memory(M.gpu, &f, &total);
    return f;
}

// ---- what the engine may do -----------------------------------------------

// A prompt can name files (see plain_prompt), and the engine has functions that write some. It gets its own model files
// and nothing else. Called from several threads. The path is not logged, because it can be a part of the prompt.
static bool may_open(const char *path, sd_dgl_file_access_t access, void *ud) {
    for (int i = 0; i < HP_MEDIA_FILES && access == SD_DGL_FILE_READ_MODEL; i++) {
        if (M.path[i][0] && !strcmp(path, M.path[i])) return true;
    }
    for (int i = 0; i < HP_LORAS && access == SD_DGL_FILE_READ_MODEL; i++) {
        if (M.lora[i][0] && !strcmp(path, M.lora[i])) return true;
    }
    return false;
}

// Brackets change how much words count, BREAK splits the text, and <image:...> and <embedding:...> name files. People mean
// what they wrote, so each of these is rewritten to what the engine reads as plain text: "(x:1)" is x with the usual weight.
static void plain_prompt(hp_buf *out, const char *s) {
    for (; *s; s++) {
        if (strchr("\\()[]", *s)) hp_buf_ch(out, '\\');
        if (hp_starts(s, "<image:") || hp_starts(s, "<embedding:")) hp_buf_str(out, "(<:1)");
        else if (hp_starts(s, "BREAK")) {
            hp_buf_str(out, "(BREAK:-1)");   // the engine gives it -1, and -1 times -1 is the usual weight
            s += 4;
        } else hp_buf_ch(out, *s);
    }
}

// ---- progress and cancelling ----------------------------------------------

static const char *const stage_names[STAGES] = {"read", "draw", "decode", "pack"};

static void enter(int stage) {
    uint64_t now = hp_now_ms();
    M.ms[M.stage] += now - M.since;
    M.stage = stage;
    M.since = now;
    M.told = 0;
}

static void step(int stage, int64_t done, int64_t total) {
    if (stage != M.stage) enter(stage);
    uint64_t now = hp_now_ms();
    if (now - M.told < 100) return;
    M.told = now;
    hp_jw w = hp_ev_begin("step", M.id);
    hp_jw_kstr(&w, "stage", stage_names[M.stage]);
    hp_jw_kint(&w, "done", done);
    hp_jw_kint(&w, "total", total);
    hp_ev_send(&w);
}

// Called by the engine on the main thread, before and after each piece of work.
static void progress(const sd_generation_progress_t *p, void *ud) {
    if (!M.id) return;
    // a cancel that came before the engine had started went unheard
    if (hp_cancelled(M.id)) M.sd_cancel_generation(M.ctx, SD_CANCEL_ALL);
    if (!strcmp(p->stage, "sampling")) {
        M.steps = p->total;
        M.drawn = p->completed;
        step(DRAW, p->completed, p->total);
    } else if (!strcmp(p->stage, "vae_decode")) step(DECODE, 0, 0);
    else if (!strcmp(p->stage, "tiling") && M.stage == DECODE) step(DECODE, p->completed, p->total);
    else if (!strcmp(p->stage, "loading") && M.stage <= DRAW && !M.drawn) {
        // the files of the part that draws are read when its first step has already been announced
        if (p->completed < p->total || M.stage == READ) step(READ, p->completed, p->total);
        if (p->completed == p->total && M.steps) step(DRAW, 0, M.steps);
    }
}

void hp_media_cancel(void) {
    long id = hp_atomic_get(&M.running);
    if (id && hp_cancelled(id)) M.sd_cancel_generation(M.ctx, SD_CANCEL_ALL);
}

// ---- loading --------------------------------------------------------------

// The engine asks for a file under the name it was given and under the one the system has for it: makes them the same.
static bool own_path(const char *given, char out[1200]) {
    if (!hp_abspath(given, out, 1200)) return false;
#ifdef _WIN32
    for (char *c = out; *c; c++) if (*c == '/') *c = '\\';
#endif
    return true;
}

bool hp_media_load(const hp_json *req, hp_err *e) {
    uint64_t t0 = hp_now_ms();
    const char *memory = hp_jstr(req, "memory", "light"), *dir = hp_jstr(req, "model", "");
    size_t reserve = (size_t)hp_jint(req, "vram_reserve_mib", 1024) * MIB;
    if (!(M.m = hp_media_find(hp_jstr(req, "id", "")))) {
        return hp_fail(e, "unsupported_model", "This version cannot run %s.", hp_jstr(req, "id", "this AI"));
    }
    for (int i = 0; i < HP_MEDIA_FILES && M.m->files[i].role; i++) {
        const hp_media_file *f = &M.m->files[i];
        char given[1200];
        hp_snprintf(given, sizeof given, "%s/%s", dir, hp_media_file_name(f));
        if (!own_path(given, M.path[i]) || hp_file_size(M.path[i]) != f->size) {
            return hp_fail(e, "load_failed", "The file %s of this AI is missing or damaged. Delete the AI and download it again.",
                           hp_media_file_name(f));
        }
    }
    // the graphics driver may need a helper program while it starts, the AI never does: its files are opened behind the lock
    if (!engine_open(hp_jstr(req, "engine", ""), e) || !hp_lock_down(e)) return false;

    hp_sys_sample sys = {0};
    hp_sample_system(&sys);
    int32_t threads = (int32_t)hp_jint(req, "threads", 0);
    if (threads <= 0) threads = sys.cpu_cores > 10 ? 8 : sys.cpu_cores > 3 ? sys.cpu_cores - 2 : 1;
    size_t free0 = gpu_free();
    // without a graphics card the CPU computes everything from the file pages
    if (!M.gpu[0] && !strcmp(memory, "light")) memory = "balanced";

    sd_ctx_opt_t *o = M.sd_ctx_opt_create();
    bool ok = !M.sd_opt_set_int(o, "n_threads", threads) && !M.sd_opt_set_string(o, "backend", M.gpu[0] ? M.gpu : "CPU");
    for (int i = 0; i < HP_MEDIA_FILES && M.path[i][0]; i++) {
        if (strcmp(M.m->files[i].role, HP_MEDIA_LORA) != 0) ok = ok && !M.sd_opt_set_string(o, M.m->files[i].role, M.path[i]);
    }
    // light: read from the SSD whenever a part is needed. Otherwise as much as fits stays in the video memory between two
    // jobs, and what does not is in the file pages (balanced) or in memory of its own (fast).
    if (!strcmp(memory, "light")) ok = ok && !M.sd_opt_set_string(o, "params_backend", "disk");
    else if (strcmp(memory, "fast") != 0) ok = ok && !M.sd_opt_set_bool(o, "enable_mmap", true);
    // the same description with another seed is common, and the text encoder then has nothing to do
    ok = ok && !M.sd_opt_set_int(o, "conditioning_cache_size", 1);
    if (free0) {                         // 0 also if the graphics driver does not tell
        // The engine counts its own buffers only, CUDA needs up to 350 MB beside them (measured)
        size_t keep = reserve + 512 * MIB, least = 1536 * MIB;
        if (free0 < keep + least) {
            return hp_fail(e, "out_of_memory", "This AI needs at least %.0f GB of video memory. %.1f GB are free, and the settings keep %.1f GB "
                           "of them for other programs. Close other programs that use the graphics card, or keep less for them.",
                           (double)(least + 512 * MIB) / (1024.0 * MIB), (double)free0 / (1024.0 * MIB),
                           (double)reserve / (1024.0 * MIB));
        }
        char gib[32];
        snprintf(gib, sizeof gib, "%.3f", (double)(free0 - keep) / (1024.0 * MIB));
        ok = ok && !M.sd_opt_set_string(o, "max_vram", gib);
    }
    sd_status_t rc = ok ? M.sd_ctx_create(o, &M.ctx) : SD_STATUS_INVALID_ARGUMENT;
    if (rc == SD_STATUS_OK) rc = M.sd_ctx_set_file_access_callback(M.ctx, may_open, NULL);
    if (rc == SD_STATUS_OK) rc = M.sd_ctx_set_progress_callback(M.ctx, progress, NULL, NULL);
    // a picture must not tell what was asked for
    if (rc == SD_STATUS_OK && !M.sd_dgl_ctx_set(M.sd_ctx_get_dgl_ctx(M.ctx), "embed_metadata", "off")) rc = SD_STATUS_INVALID_ARGUMENT;
    if (rc == SD_STATUS_OK) rc = M.sd_ctx_preload_models(M.ctx);
    if (rc == SD_STATUS_OUT_OF_MEMORY) {
        return hp_fail(e, "out_of_memory", "Not enough free memory for this AI. Close other programs. %s", last_error);
    }
    if (rc != SD_STATUS_OK) {
        return hp_fail(e, "load_failed", "The AI could not be loaded. If a file is damaged, delete the AI and download it again. %s",
                       M.sd_get_last_error());
    }
    M.sd_opt_free(o);

    hp_jw w = hp_ev_begin("ready", 0);
    hp_jw_key(&w, "info");
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "description", M.m->name);
    hp_jw_kint(&w, "load_ms", (int64_t)(hp_now_ms() - t0));
    size_t free1 = gpu_free();
    hp_jw_kint(&w, "vram_bytes", free0 > free1 ? (int64_t)(free0 - free1) : 0);
    hp_jw_kint(&w, "threads", threads);
    hp_jw_kstr(&w, "memory", memory);
    hp_jw_kstr(&w, "gpu", M.gpu[0] ? M.gpu_name : NULL);
    hp_jw_kstr(&w, "gpu_error", M.gpu_error.code[0] ? M.gpu_error.msg : NULL);
    hp_jw_end(&w);
    hp_ev_send(&w);
    return true;
}

// ---- making ---------------------------------------------------------------

// The picture to edit as a tensor that belongs to *out.
static const sd_tensor_t *decode(const char *b64, sd_dgl_result_t **out) {
    hp_buf raw = {0};
    const sd_tensor_t *t = NULL;
    if (hp_base64_decode(b64, strlen(b64), &raw)) {
        sd_dgl_input_t in = {.name = "data", .kind = SD_DGL_INPUT_BYTES, .value = {.bytes = {raw.p, raw.n}}};
        const char *script = "fn main(data) { return image::decode(data, channels=3) }";
        if (!M.sd_dgl_run(M.sd_ctx_get_dgl_ctx(M.ctx), script, &in, 1, out)) t = M.sd_dgl_value_tensor(M.sd_dgl_result_root(*out));
    }
    hp_buf_free(&raw);
    return t;
}

// The LoRA that belongs to the AI and those of the request
static bool add_loras(sd_opt_t *o, const hp_json *req) {
    const hp_media *m = M.m;
    sd_lora_t all[HP_MEDIA_FILES + HP_LORAS] = {{0}};
    size_t n = 0;
    int own = 0;
    for (int i = 0; i < HP_MEDIA_FILES && m->files[i].role; i++) {
        if (!strcmp(m->files[i].role, HP_MEDIA_LORA)) all[n++] = (sd_lora_t){.multiplier = 1, .path = M.path[i]};
    }
    HP_JEACH(x, hp_jget(req, "loras")) {
        const char *path = hp_jstr(x, "path", "");
        if (own == HP_LORAS || !own_path(path, M.lora[own]) || hp_file_size(M.lora[own]) <= 0) {
            return hp_fail(&M.why, "model_not_found", "A LoRA of this request is no longer there.");
        }
        all[n++] = (sd_lora_t){.multiplier = (float)hp_jnum(x, "strength", 1), .path = M.lora[own++]};
    }
    return !n || !M.sd_opt_set_loras(o, "loras", all, n);
}

static sd_status_t generate(const hp_json *req, int64_t seed, int frames, sd_result_t **out) {
    const hp_media *m = M.m;
    hp_buf prompt = {0};
    plain_prompt(&prompt, hp_jstr(req, "prompt", ""));
    sd_opt_t *o = frames ? M.sd_vid_gen_opt_create() : M.sd_img_gen_opt_create();
    bool ok = !M.sd_opt_set_string(o, "prompt", hp_buf_cstr(&prompt)) &&
              !M.sd_opt_set_int(o, "width", hp_jint(req, "width", m->sizes[0].w)) &&
              !M.sd_opt_set_int(o, "height", hp_jint(req, "height", m->sizes[0].h)) &&
              !M.sd_opt_set_int(o, "seed", seed) &&
              !M.sd_opt_set_int(o, "sample.steps", m->steps) &&
              !M.sd_opt_set_string(o, "sample.method", m->sampler) &&
              !M.sd_opt_set_float(o, "sample.guidance.txt_cfg", m->cfg);
    if (m->sigmas[0] > 0) {
        size_t n = 1;
        while (m->sigmas[n - 1] > 0) n++;
        ok = ok && !M.sd_opt_set_floats(o, "sample.sigmas", m->sigmas, n);
    }
    if (m->shift > 0) ok = ok && !M.sd_opt_set_float(o, "sample.flow_shift", m->shift);
    if (m->negative) ok = ok && !M.sd_opt_set_string(o, "negative_prompt", m->negative);
    memset(M.lora, 0, sizeof M.lora);
    ok = ok && add_loras(o, req);
    const char *image = hp_jstr(req, "image", NULL);
    if (ok && image) {
        sd_dgl_result_t *r = NULL;
        const sd_tensor_t *t = decode(image, &r);
        if (!t) ok = hp_fail(&M.why, "bad_image", "The picture to edit is damaged, or it is a rare kind of PNG or JPEG. Save it again with another program and try once more.");
        else ok = !M.sd_opt_set_tensors(o, "ref_images", &t, 1);
        M.sd_dgl_result_free(r);
    }
    if (m->vae_tile) {
        ok = ok && !M.sd_opt_set_bool(o, "vae_tiling.enabled", true) && !M.sd_opt_set_int(o, "vae_tiling.tile_size_w", m->vae_tile) &&
             !M.sd_opt_set_int(o, "vae_tiling.tile_size_h", m->vae_tile);
    }
    if (frames) ok = ok && !M.sd_opt_set_int(o, "video_frames", frames) && !M.sd_opt_set_int(o, "fps", m->fps);
    hp_buf_free(&prompt);
    sd_status_t rc = !ok ? SD_STATUS_INVALID_ARGUMENT : frames ? M.sd_generate_video(M.ctx, o, out) : M.sd_generate_image(M.ctx, o, out);
    M.sd_opt_free(o);
    return rc;
}

// With the one in decode the only scripts that ever run, apart from the one that the engine writes for itself. None contains
// anything from a request.
static sd_status_t encode(const sd_tensor_t *t, int frames, sd_dgl_result_t **out) {
    char script[200] = "fn main(data) { return image::encode(data, format=\"png\") }";
    if (frames) {
        snprintf(script, sizeof script, "fn main(data) { return video::encode({ frames=data, fps_num=%d, fps_den=1 }, "
                 "format=\"webm\", quality=90) }", M.m->fps);
    }
    sd_dgl_input_t in = {.name = "data", .kind = SD_DGL_INPUT_TENSOR, .value = {.tensor = t}};
    return M.sd_dgl_run(M.sd_ctx_get_dgl_ctx(M.ctx), script, &in, 1, out);
}

// Sends the file, or says why there is none. SD_STATUS_CANCELLED is for the caller.
static sd_status_t make(const hp_json *req, int64_t seed) {
    int frames = (int)hp_jint(req, "frames", 0);
    sd_result_t *r = NULL;
    sd_dgl_result_t *f = NULL;
    if (hp_cancelled(M.id)) return SD_STATUS_CANCELLED;
    sd_status_t rc = generate(req, seed, frames, &r);
    if (rc != SD_STATUS_OK) return rc;
    step(PACK, 0, 0);
    const sd_tensor_t *t = frames ? M.sd_result_get_video(r)->data : M.sd_result_get_image(r, 0);
    int64_t w = M.sd_tensor_dim(t, 1), h = M.sd_tensor_dim(t, 2);
    if (frames) frames = (int)M.sd_tensor_dim(t, 3);
    rc = encode(t, frames, &f);
    M.sd_result_free(r);
    const void *data = NULL;
    size_t n = 0;
    if (rc == SD_STATUS_OK) rc = M.sd_dgl_value_get_bytes(M.sd_dgl_value_field(M.sd_dgl_result_root(f), "data"), &data, &n);
    if (rc == SD_STATUS_OK && hp_cancelled(M.id)) rc = SD_STATUS_CANCELLED;
    if (rc != SD_STATUS_OK) {
        M.sd_dgl_result_free(f);
        return rc;
    }
    hp_jw o = hp_ev_begin("file", M.id);
    hp_jw_kstr(&o, "type", frames ? "video/webm" : "image/png");
    hp_jw_kint(&o, "width", w);
    hp_jw_kint(&o, "height", h);
    hp_jw_kint(&o, "frames", frames);
    hp_jw_kint(&o, "fps", frames ? M.m->fps : 0);
    hp_jw_key(&o, "b64");
    hp_buf_ch(o.out, '"');
    hp_base64_add(o.out, data, n);
    hp_buf_ch(o.out, '"');
    M.sd_dgl_result_free(f);
    hp_ev_send(&o);
    return SD_STATUS_OK;
}

void hp_media_make(const hp_json *req) {
    int64_t seed = hp_jint(req, "seed", -1);
    if (seed < 0) {
        uint64_t r;
        hp_random(&r, sizeof r);
        seed = (int64_t)(r >> 11);       // what a number in JSON and JavaScript holds exactly
    }
    M.id = hp_jint(req, "id", 0);
    M.stage = READ;
    M.since = hp_now_ms();
    M.told = 0;
    M.steps = M.drawn = 0;
    memset(M.ms, 0, sizeof M.ms);
    last_error[0] = 0;
    memset(&M.why, 0, sizeof M.why);
    hp_atomic_set(&M.running, (long)M.id);
    step(READ, 0, 0);
    sd_status_t rc = make(req, seed);
    hp_atomic_set(&M.running, 0);
    enter(M.stage);
    bool cancelled = rc == SD_STATUS_CANCELLED || hp_cancelled(M.id);
    if (rc == SD_STATUS_OK || cancelled) {
        hp_jw w = hp_ev_begin("done", M.id);
        hp_jw_kstr(&w, "finish", rc == SD_STATUS_OK ? "stop" : "cancelled");
        hp_jw_key(&w, "stats");
        hp_jw_obj(&w);
        hp_jw_kint(&w, "seed", seed);
        hp_jw_kint(&w, "read_ms", (int64_t)M.ms[READ]);
        hp_jw_kint(&w, "draw_ms", (int64_t)M.ms[DRAW]);
        hp_jw_kint(&w, "decode_ms", (int64_t)M.ms[DECODE]);
        hp_jw_kint(&w, "total_ms", (int64_t)(M.ms[READ] + M.ms[DRAW] + M.ms[DECODE] + M.ms[PACK]));
        hp_jw_end(&w);
        hp_ev_send(&w);
    } else {
        hp_err e = M.why;
        if (e.code[0]) {
            // said already
        } else if (rc == SD_STATUS_OUT_OF_MEMORY) {
            hp_fail(&e, "engine_failed", "There was not enough free %s. Choose a smaller size, or close other programs%s.",
                    M.gpu[0] ? "video memory" : "memory", M.gpu[0] ? " that use the graphics card" : "");
        } else hp_fail(&e, "engine_failed", "The AI stopped with an error (%d)%s%s", (int)rc, last_error[0] ? ": " : ".", last_error);
        hp_ev_error("error", M.id, &e);
    }
    M.id = 0;
}
