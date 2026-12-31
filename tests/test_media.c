// Checks the list of image and video AIs in media.c: a typing mistake there would only show after a download of 11 GB.
#include "check.h"
#include "hf.h"

static bool is_hex(const char *s, size_t n) { return strlen(s) == n && strspn(s, "0123456789abcdef") == n; }

static void check_entry(const hp_media *m) {
    CHECK(m->kind == HP_IMAGE || m->kind == HP_VIDEO);
    CHECK(m->name && *m->name && m->about && *m->about && m->license && *m->license && hp_starts(m->license_url, "https://"));
    int n = 0;
    int64_t sum = 0;
    for (; n < HP_MEDIA_FILES && m->files[n].role; n++) {
        const hp_media_file *f = &m->files[n];
        const char *name = hp_media_file_name(f);
        CHECK(is_hex(f->revision, 40) && is_hex(f->sha256, 64) && f->size > 0);
        CHECK(!strchr(name, '/') && (hp_ends(name, ".gguf") || hp_ends(name, ".safetensors")) && strchr(f->repo, '/'));
        for (int k = 0; k < n; k++) {
            CHECK(!hp_ieq(name, hp_media_file_name(&m->files[k])) && strcmp(f->role, m->files[k].role) != 0);
            CHECK(strcmp(f->sha256, m->files[k].sha256) != 0);
        }
        sum += f->size;
    }
    CHECK(n > 0 && hp_media_bytes(m) == sum);
    CHECK(m->steps > 0 && m->cfg > 0 && m->sampler && *m->sampler);
    CHECK(m->sizes[0].w > 0);
    for (int i = 0; i < HP_MEDIA_SIZES && m->sizes[i].w; i++) CHECK(m->sizes[i].w % 16 == 0 && m->sizes[i].h > 0 && m->sizes[i].h % 16 == 0);
    if (m->sigmas[0] > 0) {      // one more than the steps, each lower than the one before, the last one 0
        for (int i = 0; i < m->steps; i++) CHECK(m->sigmas[i + 1] < m->sigmas[i]);
        CHECK(m->steps < HP_MEDIA_SIGMAS && m->sigmas[m->steps] == 0);
    }
    bool video = m->kind == HP_VIDEO;
    CHECK(video ? m->fps > 0 && m->max_seconds > 0 : !m->fps && !m->max_seconds);
    CHECK(hp_media_frames(m, 2) == (video ? 2 * m->fps + 1 : 0));
}

// ---- LoRAs, with the names of layers that real ones use

typedef struct { const char *name; int count, width; } layer;       // name has a %d for the number

static uint32_t fits(const layer *l, size_t n, bool *lora) {
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_jw_obj(&w);
    hp_jw_key(&w, "__metadata__");
    hp_jw_obj(&w);
    hp_jw_end(&w);
    for (size_t i = 0; i < n; i++) for (int k = 0; k < l[i].count; k++) {
        char key[200], shape[60];
        int at = (int)(strstr(l[i].name, "%d") - l[i].name);
        hp_snprintf(key, sizeof key, "%.*s%d%s", at, l[i].name, k, l[i].name + at + 2);
        hp_snprintf(shape, sizeof shape, "{\"dtype\":\"F16\",\"shape\":[16,%d]}", l[i].width);
        hp_json *v = hp_json_parse(shape, strlen(shape), NULL);
        hp_jw_key(&w, key);
        hp_jw_value(&w, v);
        hp_json_free(v);
    }
    hp_jw_end(&w);
    hp_json *v = hp_json_parse(b.p, b.n, NULL);
    uint32_t f = hp_lora_fits(v, lora);
    hp_json_free(v);
    hp_buf_free(&b);
    return f;
}

static void check_fits(int line, const layer *l, size_t n, const char *id, bool want_lora) {
    bool lora = !want_lora;
    uint32_t f = fits(l, n, &lora), want = 0;
    for (size_t i = 0; i < hp_media_count; i++) if (id && !strcmp(hp_media_list[i].id, id)) want = UINT32_C(1) << i;
    if (f != want || lora != want_lora) fprintf(stderr, "called from line %d: %x instead of %x\n", line, f, want);
    CHECK(f == want && lora == want_lora && (!id || want));
}
#define FITS(id, lora, ...) check_fits(__LINE__, (const layer[]){__VA_ARGS__}, sizeof((const layer[]){__VA_ARGS__}) / sizeof(layer), id, lora)
#define ZIT "leejet/Z-Image-Turbo-GGUF:image-Q8_0"
#define KLEIN "leejet/FLUX.2-klein-4B-GGUF:image-Q8_0"
#define QWEN "unsloth/Qwen-Image-2512-GGUF:image-Q4_K_M"

static void test_loras(void) {
    FITS(ZIT, true, {"diffusion_model.layers.%d.attention.to_q.lora_A.weight", 30, 3840});
    FITS(ZIT, true, {"lora_unet_layers_%d_attention_to_q.lora_down.weight", 30, 3840}, {"lora_unet_noise_refiner_%d_attention_to_q.lora_down.weight", 2, 3840});
    FITS(KLEIN, true, {"transformer.transformer_blocks.%d.attn.to_q.lora_A.weight", 5, 3072}, {"transformer.transformer_blocks.%d.attn.to_k.lora_A.weight", 5, 3072},
         {"transformer.transformer_blocks.%d.attn.to_v.lora_A.weight", 5, 3072}, {"transformer.transformer_blocks.%d.attn.add_k_proj.lora_A.weight", 5, 3072},
         {"transformer.transformer_blocks.%d.ff.linear_in.lora_A.weight", 5, 3072}, {"transformer.transformer_blocks.%d.ff_context.linear_in.lora_A.weight", 5, 3072},
         {"transformer.single_transformer_blocks.%d.attn.to_qkv_mlp_proj.lora_A.weight", 20, 3072});
    FITS(KLEIN, true, {"lora_unet_double_blocks_%d_img_attn_proj.lora_down.weight", 5, 3072}, {"lora_unet_single_blocks_%d_linear2.lora_down.weight", 20, 3072});
    FITS(QWEN, true, {"transformer_blocks.%d.attn.to_q.lora_A.weight", 60, 3072}, {"transformer_blocks.%d.img_mlp.net.0.proj.lora_A.weight", 60, 3072});
    FITS(QWEN, true, {"lora_unet_transformer_blocks_%d_attn_to_q.lokr_w1", 60, 8});       // these have no width to compare
    // FLUX.1 has more layers, the 9B version of klein wider ones, and SDXL others
    FITS(NULL, true, {"transformer.transformer_blocks.%d.attn.to_q.lora_A.weight", 19, 3072}, {"transformer.single_transformer_blocks.%d.attn.to_q.lora_A.weight", 38, 3072});
    FITS(NULL, true, {"diffusion_model.double_blocks.%d.img_attn.qkv.lora_A.weight", 8, 4096}, {"diffusion_model.single_blocks.%d.linear1.lora_A.weight", 24, 4096});
    FITS(NULL, true, {"diffusion_model.single_blocks.%d.linear1.lora_A.weight", 20, 4096});
    FITS(NULL, true, {"lora_unet_down_blocks_1_attentions_%d_proj_in.lora_down.weight", 2, 640});
    FITS(NULL, true, {"lora_te1_text_model_encoder_layers_%d_mlp_fc1.lora_down.weight", 12, 3840});
    // a whole model is not a LoRA
    FITS(NULL, false, {"layers.%d.attention.to_q.weight", 30, 3840});
    bool lora = true;
    CHECK(!hp_lora_fits(NULL, &lora) && !lora);
}

static void test_pictures(void) {
    static const unsigned char png[] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 5, 0, 0, 0, 2, 0xD0, 8, 2},
        jpg[] = {0xFF, 0xD8, 0xFF, 0xE0, 0, 4, 1, 2, 0xFF, 0xFF, 0xC2, 0, 17, 8, 2, 0xD0, 5, 0, 3, 1};
    int w = 0, h = 0;
    CHECK(hp_image_size(png, sizeof png, &w, &h) && w == 1280 && h == 720);
    w = h = 0;
    CHECK(hp_image_size(jpg, sizeof jpg, &w, &h) && w == 1280 && h == 720);
    for (size_t n = 0; n < 24; n++) CHECK(!hp_image_size(png, n, &w, &h));
    for (size_t n = 0; n < sizeof jpg - 1; n++) hp_image_size(jpg, n, &w, &h);       // must not read behind the end
    CHECK(!hp_image_size("GIF89a..................", 24, &w, &h) && !hp_image_size("<svg xmlns=\"http://x\"/>    ", 26, &w, &h));

    static const int sizes[][4] = {{1024, 1024, 1024, 1024}, {1216, 832, 1216, 832}, {4000, 3000, 1184, 880}, {100, 100, 512, 512}, {4000, 1000, 2048, 512}};
    for (size_t i = 0; i < HP_COUNT(sizes); i++) {
        CHECK(hp_edit_size(sizes[i][0], sizes[i][1], &w, &h));
        if (w != sizes[i][2] || h != sizes[i][3]) fprintf(stderr, "%d x %d became %d x %d\n", sizes[i][0], sizes[i][1], w, h);
        CHECK(w == sizes[i][2] && h == sizes[i][3]);
    }
    CHECK(!hp_edit_size(4001, 1000, &w, &h) && !hp_edit_size(100, 401, &w, &h));
    for (int a = 16; a < 9000; a += 37) for (int b = a / 4 + 1; b < a * 4 && b < 9000; b += 211) {
        if (!hp_edit_size(a, b, &w, &h)) continue;
        double shape = (double)w * b / ((double)h * a);
        CHECK(w % 16 == 0 && h % 16 == 0 && w * h <= 1100000 && w * h >= 240000 && shape > 0.95 && shape < 1.05);
    }
}

int main(void) {
    hp_err e = {0};
    test_loras();
    test_pictures();
    CHECK(hp_media_count > 0);
    for (size_t i = 0; i < hp_media_count; i++) {
        const hp_media *m = &hp_media_list[i];
        check_entry(m);
        CHECK(hp_media_find(m->id) == m && hp_media_kind(m->id) == m->kind);      // so no id is there twice
    }
    CHECK(!hp_media_find("") && !hp_media_find("leejet/Z-Image-Turbo-GGUF") && hp_media_kind("unsloth/Qwen4-35B-A3B-GGUF:UD-Q4_K_XL") == HP_CHAT);
    CHECK(hp_media_find("LEEJET/z-image-turbo-gguf:IMAGE-q8_0") != NULL);
    // hf.c accepts all of them as names of folders
    hp_hf *h = hp_hf_open("build/test_media", &e);
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    CHECK(h != NULL);
    if (h) hp_hf_media(h, &w);
    hp_json *v = hp_json_parse(hp_buf_cstr(&b), b.n, NULL);
    CHECK(v && v->len == hp_media_count);
    hp_json_free(v);
    hp_buf_free(&b);
    hp_hf_close(h);
    return CHECK_DONE();
}
