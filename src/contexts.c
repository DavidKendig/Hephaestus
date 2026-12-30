#include "contexts.h"

#include <string.h>

bool hp_context_id_ok(const char *id) {
    static const char *const devices[] = {"con", "prn", "aux", "nul", "conin$", "conout$"};
    size_t n = strlen(id);
    if (n < 4 || n > 120 || !hp_ends(id, ".md") || id[0] == '.' || id[0] == ' ' || !hp_utf8_valid(id, n)) return false;
    for (size_t i = 0; i < n; i++) {
        if ((unsigned char)id[i] < 32 || strchr("/\\:*?\"<>|", id[i])) return false;
    }
    // Windows opens a device for these names, whatever the extension
    char stem[121];
    hp_strcpy(stem, sizeof stem, id);
    stem[strcspn(stem, ".")] = 0;
    for (size_t k = strlen(stem); k && stem[k - 1] == ' ';) stem[--k] = 0;
    for (size_t i = 0; i < HP_COUNT(devices); i++) if (hp_ieq(stem, devices[i])) return false;
    if (strlen(stem) >= 4) {
        char port[4] = {stem[0], stem[1], stem[2], 0};
        const char *no = stem + 3;      // a digit, also a raised one
        bool digit = (no[0] >= '0' && no[0] <= '9' && !no[1]) || !strcmp(no, "\xC2\xB9") || !strcmp(no, "\xC2\xB2") || !strcmp(no, "\xC2\xB3");
        if (digit && (hp_ieq(port, "com") || hp_ieq(port, "lpt"))) return false;
    }
    return true;
}

static void path_of(const char *dir, const char *id, char *out, size_t cap) {
    hp_snprintf(out, cap, "%s/%s", dir, id);
}

// The first heading, or the file name without its extension.
static void title_of(const char *dir, const char *id, char *out, size_t cap) {
    char path[1400];
    hp_strcpy(out, cap, id);
    out[strlen(out) > 3 ? strlen(out) - 3 : 0] = 0;
    path_of(dir, id, path, sizeof path);
    hp_err e;
    hp_file *f = hp_file_open(path, false, &e);
    if (!f) return;
    char b[1025];
    int64_t n = hp_file_pread(f, 0, b, sizeof b - 1);
    hp_file_close(f);
    if (n <= 0) return;
    n = (int64_t)hp_utf8_complete(b, (size_t)n);
    b[n] = 0;
    const char *s = hp_starts(b, "\xEF\xBB\xBF") ? b + 3 : b;
    while (*s) {
        size_t len = strcspn(s, "\r\n");
        if (s[0] == '#') {
            size_t i = strspn(s, "#"), end = len;
            while (i < len && s[i] == ' ') i++;
            while (end > i && (s[end - 1] == ' ' || s[end - 1] == '#')) end--;
            if (end > i && end - i < cap) {
                memcpy(out, s + i, end - i);
                out[end - i] = 0;
            }
            return;
        }
        if (strspn(s, " \t") < len) return;     // text before any heading
        s += len;
        s += strspn(s, "\r\n");
    }
}

typedef struct {
    const char *dir;
    hp_jw *w;
} listing;

static bool list_one(const hp_dirent *d, void *ud) {
    listing *l = ud;
    if (d->is_dir || !hp_context_id_ok(d->name)) return true;
    char title[200];
    title_of(l->dir, d->name, title, sizeof title);
    hp_jw_obj(l->w);
    hp_jw_kstr(l->w, "id", d->name);
    hp_jw_kstr(l->w, "title", title);
    hp_jw_kint(l->w, "bytes", d->size);
    hp_jw_kint(l->w, "modified_ms", d->mtime_ms);
    hp_jw_end(l->w);
    return true;
}

void hp_contexts_json(const char *dir, hp_jw *w) {
    listing l = {dir, w};
    hp_jw_obj(w);
    hp_jw_kstr(w, "dir", dir);
    hp_jw_kstr(w, "error", hp_is_dir(dir) ? NULL : "The folder does not exist.");
    hp_jw_key(w, "items");
    hp_jw_arr(w);
    hp_list_dir(dir, list_one, &l);
    hp_jw_arr_end(w);
    hp_jw_end(w);
}

bool hp_context_read(const char *dir, const char *id, hp_buf *text, int64_t *mtime, hp_err *e) {
    char path[1400];
    hp_buf raw = {0};
    if (!hp_context_id_ok(id)) return hp_fail(e, "not_found", "There is no master context with this name.");
    path_of(dir, id, path, sizeof path);
    int64_t t = hp_file_mtime_ms(path);
    if (t < 0) return hp_fail(e, "not_found", "The master context %s does not exist in %s.", id, dir);
    if (hp_file_size(path) > HP_CONTEXT_MAX) return hp_fail(e, "bad_context", "The master context %s is larger than 1 MiB.", id);
    if (!hp_read_file(path, &raw, HP_CONTEXT_MAX, e)) return false;
    if (!hp_utf8_valid(hp_buf_cstr(&raw), raw.n) || (raw.n && memchr(raw.p, 0, raw.n))) {
        hp_buf_free(&raw);
        return hp_fail(e, "bad_context", "The master context %s is not UTF-8 text. Save it as UTF-8 in your editor.", id);
    }
    hp_buf_clear(text);
    size_t i = raw.n >= 3 && !memcmp(raw.p, "\xEF\xBB\xBF", 3) ? 3 : 0;
    for (size_t run = i; i <= raw.n; i++) {
        if (i == raw.n || (raw.p[i] == '\r' && i + 1 < raw.n && raw.p[i + 1] == '\n')) {
            hp_buf_add(text, raw.p ? raw.p + run : "", i - run);
            run = i + 1;
        }
    }
    hp_buf_free(&raw);
    if (mtime) *mtime = t;
    return true;
}

bool hp_context_save(const char *dir, const char *id, const char *text, size_t n, int64_t expected, int64_t *mtime, hp_err *e) {
    char path[1400];
    if (!hp_context_id_ok(id)) return hp_fail(e, "bad_request", "The name must be a plain file name that ends in .md.");
    if (n > HP_CONTEXT_MAX) return hp_fail(e, "too_large", "A master context can have at most 1 MiB.");
    if (memchr(text, 0, n)) return hp_fail(e, "bad_request", "The text contains a NUL character.");
    if (!hp_is_dir(dir)) return hp_fail(e, "not_found", "The folder %s does not exist.", dir);
    path_of(dir, id, path, sizeof path);
    int64_t now = hp_file_mtime_ms(path);
    if (expected < 0 && now >= 0) return hp_fail(e, "exists", "%s exists already. Choose another name.", id);
    if (expected >= 0 && now < 0) return hp_fail(e, "not_found", "%s was deleted in the meantime.", id);
    if (expected >= 0 && now != expected) return hp_fail(e, "changed_on_disk", "%s was changed by somebody else since you opened it.", id);
    if (!hp_write_file(path, text, n, e)) return false;
    *mtime = hp_file_mtime_ms(path);
    return true;
}
