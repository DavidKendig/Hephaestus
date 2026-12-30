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

int main(void) {
    hp_err e = {0};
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
