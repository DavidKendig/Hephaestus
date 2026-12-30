#include "engine_api.h"

#include <string.h>

typedef struct open_gpu_ctx {
    hp_engine_api *api;
    const char *dir;
} open_gpu_ctx;

// The engine loads its GPU libraries by itself, but on Windows it then looks for what they need (cublas64_13.dll, ...) only
// next to the program, and it skips a library that fails without a word. Loading them here first solves both.
static bool open_gpu(const hp_dirent *f, void *ud) {
    open_gpu_ctx *c = ud;
    if (f->is_dir || !hp_starts(f->name, HP_DL_PREFIX "ggml-") || !hp_ends(f->name, HP_DL_EXT) ||
        hp_starts(f->name, HP_DL_PREFIX "ggml-cpu") || hp_starts(f->name, HP_DL_PREFIX "ggml-base")) return true;
    char path[1200];
    hp_snprintf(path, sizeof path, "%s/%s", c->dir, f->name);
    hp_dl_open(path, &c->api->gpu_error); // stays loaded
    return true;
}

bool hp_engine_open(hp_engine_api *api, const char *dir, hp_err *e) {
    char path[1200];
    hp_buf man = {0};
    // written by the installer (scripts/get-engine), next to the libraries it unpacked
    hp_snprintf(path, sizeof path, "%s/hephaestus-engine.json", dir);
    if (!hp_read_file(path, &man, 65536, NULL)) {
        return hp_fail(e, "engine_missing", "The AI engine is not installed in %s. Run " HP_INSTALL_CHAT ".", dir);
    }
    hp_json *j = hp_json_parse(hp_buf_cstr(&man), man.n, NULL);
    bool same = !strcmp(hp_jstr(j, "build", ""), HP_ENGINE_BUILD);
    bool wants_gpu = strcmp(hp_jstr(j, "backend", "cpu"), "cpu") != 0;
    hp_json_free(j);
    hp_buf_free(&man);
    if (!same) {
        return hp_fail(e, "engine_mismatch", "The AI engine in %s is not version " HP_ENGINE_BUILD ". Run " HP_INSTALL_CHAT " again.", dir);
    }

    static const char *const names[] = {"ggml-base", "ggml", "llama"};
    hp_dl *lib[3];
    for (size_t i = 0; i < 3; i++) {
        hp_snprintf(path, sizeof path, "%s/" HP_DL_PREFIX "%s" HP_DL_EXT, dir, names[i]);
        if (!(lib[i] = hp_dl_open(path, e))) return false;
    }
#define X(name) \
    if (!(api->name = (__typeof__(api->name))hp_dl_sym(lib[LIB], #name))) \
        return hp_fail(e, "engine_mismatch", "The AI engine has no function %s.", #name);
#define LIB 2
    HP_LLAMA_FUNCTIONS(X)
#undef LIB
#define LIB 0
    HP_GGML_BASE_FUNCTIONS(X)
    HP_GGML_CPU_BUFT(X)
#undef LIB
#define LIB 1
    HP_GGML_FUNCTIONS(X)
#undef LIB
#undef X

    // a layout difference between the headers and the library would show in the fields at the end of the structs
    struct llama_context_params c = api->llama_context_default_params();
    struct llama_model_params m = api->llama_model_default_params();
    if (c.type_k != GGML_TYPE_F16 || c.moe_cache_size != 0 || c.samplers || c.n_samplers || c.ctx_other ||
        m.kv_overrides || m.vocab_only || m.no_alloc) {
        return hp_fail(e, "engine_mismatch", "The AI engine does not match this version of Hephaestus.");
    }
    open_gpu_ctx g = {api, dir};
    hp_list_dir(dir, open_gpu, &g);
    api->ggml_backend_load_all_from_path(dir);
    api->llama_backend_init();
    bool found = false;
    for (size_t i = 0; i < api->ggml_backend_dev_count(); i++) {
        if (api->ggml_backend_dev_type(api->ggml_backend_dev_get(i)) == GGML_BACKEND_DEVICE_TYPE_GPU) found = true;
    }
    if (found || !wants_gpu) memset(&api->gpu_error, 0, sizeof api->gpu_error);
    else if (!api->gpu_error.code[0]) hp_fail(&api->gpu_error, "no_gpu", "The AI engine found no graphics card it can use.");
    return true;
}
