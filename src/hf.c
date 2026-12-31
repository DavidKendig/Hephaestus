// Model packs from Hugging Face: listing, resumable download, verification, installation.
//
// One runner thread works on one download at a time and starts chunk threads for it. h->lock guards the
// lists and everything hp_hf_downloads reads. It is never held during a request. The job that is
// h->active belongs to the runner: other threads only ask it to stop and wait until it has let go.
//
// On disk, in models_dir/<owner>/<repo>/<pack>/:
//   hephaestus.part.json   the pinned revision and file list of an unfinished download
//   <file>.part            its data so far, full size from the start
//   <file>.part.map        a header that ties it to one content, then one bit per finished chunk
//   <file>                 only after its SHA-256 was checked
//   hephaestus.json        written last. Same format as hephaestus.part.json
//
// There are three kinds of packs: the quantizations of a chat model, the image and video AIs of media.h, and LoRAs. A LoRA is
// a single .safetensors file, and its pack is named "lora-" and the name of the file.
#include "hf.h"
#include "https.h"
#include "media.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    WORKERS = 4,
    MAX_NAME = 200,           // of one path component. Leaves room for ".part.map" and temporary suffixes
    MAX_DIR = 512,
    PATH_CAP = 1500,
    MAX_GGUF = 4096,          // files looked at in one repository
    MAP_HEADER = 128,
    VERIFY_BUF = 1024 * 1024
};
#define MAX_FILE (INT64_C(1) << 44)
#define MAX_LISTING (16u * 1024 * 1024)
#define DISK_RESERVE INT64_C(2000000000)
#define MAX_LORA INT64_C(8000000000)
#define LORA "lora-"
#define INSTALLED "hephaestus.json"
#define UNFINISHED "hephaestus.part.json"

// Replaced by tests/test_hf.c, by nothing else.
bool (*hp_hf_fetch)(const hp_https_req *req, hp_https_res *res, hp_err *e) = hp_https_get;
int64_t (*hp_hf_disk_free)(const char *path) = hp_disk_free;
bool (*hp_hf_remove)(const char *path) = hp_remove;      // of the data of a deleted pack
bool (*hp_hf_link)(const char *existing, const char *link_path) = hp_hardlink;
int64_t hp_hf_chunk = 32 * 1024 * 1024;
uint32_t hp_hf_retry_ms = 1000;
int hp_hf_give_up = 64;       // failed attempts in a row without a single new byte: about half an hour

typedef struct pfile {
    char    *repo, *revision; // NULL: those of the pack. Only the files of an image or video AI come from several places
    char    *path;            // in the repository
    char    *name;            // its last part, which is also the local file name
    int64_t  size;
    char     sha256[65];
    bool     have;            // checked, and stored under its final name
    bool     partial;         // there is a .part file that can be continued
    uint8_t *bits;            // its finished chunks
    int64_t  done;            // bytes in them, or everything if have is set
} pfile;

typedef struct pack {
    char        *repo;        // "owner/repo"
    char        *name;
    char        *revision;    // NULL until the repository was listed
    char        *license;     // may be NULL
    char        *trigger;     // of a LoRA: the words that its publisher says switch it on, or NULL
    uint32_t     fits;        // of a LoRA: see hp_lora_fits
    int64_t      bytes, installed_ms;
    pfile       *files;
    size_t       n;
    struct pack *next;
} pack;

typedef struct listing {
    char *repo, *revision, *license;   // repo as Hugging Face spells it
    bool  gated;
    pack *packs;                       // smallest first
    pack *loras;                       // by name
    char *bases;                       // the models that its publisher says it is for, separated by ", ", or NULL
    int   skipped;                     // LoRAs without a usable name
} listing;

enum { ST_STARTING, ST_DOWNLOADING, ST_VERIFYING, ST_PAUSED, ST_FAILED };
static const char *const state_names[] = {"starting", "downloading", "verifying", "paused", "failed"};

typedef struct job {
    pack       *p;
    int         state;
    uint64_t    order;        // place in the queue
    bool        relist;       // the pinned revision is no longer usable
    bool        stop;         // pause, cancel or close asked for it
    hp_atomic   halt;         // ends requests and loops, because of stop or of an error
    const char *file;         // being worked on
    int64_t     done;         // for display: includes chunks in flight
    int64_t     net;          // bytes received in this run
    uint64_t    rate_t;
    int64_t     rate_bytes;
    double      rate;
    hp_err      err;
    hp_err      trouble;      // why nothing arrives at the moment, while it is still being tried
    struct job *next;
} job;

struct hp_hf {
    char       dir[MAX_DIR + 1];
    char      *token;         // HF_TOKEN or NULL. Never logged
    hp_mutex   lock;
    hp_cond    cond;          // any change of a job, of active or of closing
    hp_thread *runner;
    hp_atomic  closing;
    int        calls;         // calls from outside that are at work without the lock
    int        sweeps;        // those of them that delete the data of a pack
    uint64_t   orders;
    pack      *installed;     // sorted by id
    job       *jobs;
    job       *active;
};

// ---- names ----------------------------------------------------------------

// One path component that means the same harmless thing on every platform: no separators, drives or streams
// (none of their characters are allowed), no "." or "..", no Windows devices, no trailing dot.
static bool safe_name(const char *s, size_t n) {
    static const char *const devices[] = {"con", "prn", "aux", "nul", "com", "lpt"};
    if (!n || n > MAX_NAME || s[0] == '.' || s[n - 1] == '.') return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x80 || (!isalnum(c) && c != '.' && c != '_' && c != '-')) return false;
    }
    // Windows gives the device for "nul.gguf" as well
    size_t stem = 0;
    while (stem < n && s[stem] != '.') stem++;
    for (size_t d = 0; d < HP_COUNT(devices); d++) {
        size_t len = d < 4 ? 3 : 4;
        if (stem != len || (len == 4 && !isdigit((unsigned char)s[3]))) continue;
        if (tolower((unsigned char)s[0]) == devices[d][0] && tolower((unsigned char)s[1]) == devices[d][1] &&
            tolower((unsigned char)s[2]) == devices[d][2]) return false;
    }
    return true;
}

// "a/b/c.gguf": every component must be safe
static bool safe_path(const char *s) {
    for (;;) {
        size_t n = strcspn(s, "/");
        if (!safe_name(s, n)) return false;
        if (!s[n]) return true;
        s += n + 1;
    }
}

static bool is_lora_name(const char *name) {
    return strlen(name) > strlen(LORA) && !memcmp(name, LORA, strlen(LORA));
}

// People give LoRAs names like "Oil painting (v2).safetensors". Such a path only ever goes into an address, where it is
// escaped. On the disk the file gets a safe name, see pack_add_file.
static bool lora_path(const char *s) {
    if (!hp_ends(s, ".safetensors") || strlen(s) > 2 * MAX_NAME || !hp_utf8_valid(s, strlen(s))) return false;
    for (const char *c = s; *c; c++) if ((unsigned char)*c < ' ' || *c == 0x7F || *c == '\\') return false;
    for (;;) {
        size_t n = strcspn(s, "/");
        if (!n || *s == '.') return false;
        if (!s[n]) return true;
        s += n + 1;
    }
}

static void make_safe(char *s) {
    for (; *s; s++) if ((unsigned char)*s >= 0x80 || (!isalnum((unsigned char)*s) && !strchr("._-", *s))) *s = '-';
}

static bool valid_repo(const char *repo) {
    const char *slash = strchr(repo, '/');
    return slash && !strchr(slash + 1, '/') && safe_path(repo);
}

static bool is_hex(const char *s, size_t n) {
    if (strlen(s) != n) return false;
    for (; *s; s++) if (!isxdigit((unsigned char)*s)) return false;
    return true;
}

static bool bad_id(const char *id, hp_err *e) {
    char shown[120];
    hp_strcpy(shown, sizeof shown, id);
    return hp_fail(e, "bad_id", "\"%s\" is not a valid model id. It looks like owner/repository:pack.", shown);
}

// "owner/repo:pack" into its two parts
static bool split_id(const char *id, char *repo, char *name, size_t cap, hp_err *e) {
    const char *colon = strchr(id, ':');
    if (!colon || (size_t)(colon - id) >= cap || strlen(colon + 1) >= cap) return bad_id(id, e);
    memcpy(repo, id, (size_t)(colon - id));
    repo[colon - id] = 0;
    hp_strcpy(name, cap, colon + 1);
    return valid_repo(repo) && safe_name(name, strlen(name)) ? true : bad_id(id, e);
}

// ---- packs ----------------------------------------------------------------

static void pack_clear_files(pack *p) {
    for (size_t i = 0; i < p->n; i++) {
        free(p->files[i].repo);
        free(p->files[i].revision);
        free(p->files[i].path);
        free(p->files[i].name);
        free(p->files[i].bits);
    }
    free(p->files);
    p->files = NULL;
    p->n = 0;
    p->bytes = 0;
}

static void pack_free(pack *p) {
    if (!p) return;
    pack_clear_files(p);
    free(p->repo);
    free(p->name);
    free(p->revision);
    free(p->license);
    free(p->trigger);
    free(p);
}

static pack *pack_new(const char *repo, const char *name) {
    pack *p = hp_alloc(sizeof *p);
    p->repo = hp_strdup(repo);
    p->name = hp_strdup(name);
    return p;
}

static pfile *pack_add_file(pack *p, const char *path, int64_t size, const char *sha256) {
    p->files = hp_realloc(p->files, (p->n + 1) * sizeof *p->files);
    pfile *f = &p->files[p->n++];
    const char *slash = strrchr(path, '/');
    memset(f, 0, sizeof *f);
    f->path = hp_strdup(path);
    f->name = hp_strdup(slash ? slash + 1 : path);
    make_safe(f->name);       // changes nothing in a path that safe_path accepts
    f->size = size;
    for (size_t i = 0; i < 64; i++) f->sha256[i] = (char)tolower((unsigned char)sha256[i]);
    p->bytes += size;
    return f;
}

static void file_from(pfile *f, const char *repo, const char *revision) {
    f->repo = hp_strdup(repo);
    f->revision = hp_strdup(revision);
}

static const hp_media *find_media(const char *repo, const char *name) {
    char id[3 * MAX_NAME + 4];
    hp_snprintf(id, sizeof id, "%s:%s", repo, name);
    return hp_media_find(id);
}

// An image or video AI as this version offers it, NULL if it is not one. Its files are known without asking anybody.
static pack *pack_from_media(const char *repo, const char *name) {
    const hp_media *m = find_media(repo, name);
    if (!m) return NULL;
    pack *p = pack_new(repo, name);
    p->revision = hp_strdup(m->files[0].revision);
    p->license = hp_strdup(m->license);
    for (int i = 0; i < HP_MEDIA_FILES && m->files[i].role; i++) {
        const hp_media_file *f = &m->files[i];
        file_from(pack_add_file(p, f->path, f->size, f->sha256), f->repo, f->revision);
    }
    return p;
}

static bool same_id(const pack *p, const char *repo, const char *name) {
    // Windows folders and Hugging Face names both ignore case
    return hp_ieq(p->repo, repo) && hp_ieq(p->name, name);
}

static void pack_path(const hp_hf *h, const pack *p, const char *file, const char *suffix, char out[PATH_CAP]) {
    hp_snprintf(out, PATH_CAP, "%s/%s/%s%s%s%s", h->dir, p->repo, p->name, file ? "/" : "", file ? file : "", suffix);
}

static bool pack_write(const hp_hf *h, const pack *p, const char *file, hp_err *e) {
    char path[PATH_CAP];
    hp_buf b = {0};
    hp_jw w = hp_jw_to(&b);
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "repo", p->repo);
    hp_jw_kstr(&w, "pack", p->name);
    hp_jw_kstr(&w, "revision", p->revision);
    hp_jw_kstr(&w, "license", p->license);
    if (p->trigger) hp_jw_kstr(&w, "trigger", p->trigger);
    hp_jw_kint(&w, "installed_ms", p->installed_ms);
    hp_jw_key(&w, "files");
    hp_jw_arr(&w);
    for (size_t i = 0; i < p->n; i++) {
        hp_jw_obj(&w);
        if (p->files[i].repo) {
            hp_jw_kstr(&w, "repo", p->files[i].repo);
            hp_jw_kstr(&w, "revision", p->files[i].revision);
        }
        hp_jw_kstr(&w, "path", p->files[i].path);
        hp_jw_kint(&w, "size", p->files[i].size);
        hp_jw_kstr(&w, "sha256", p->files[i].sha256);
        hp_jw_end(&w);
    }
    hp_jw_arr_end(&w);
    hp_jw_end(&w);
    hp_buf_ch(&b, '\n');
    pack_path(h, p, NULL, "", path);
    bool ok = hp_mkdirs(path) || hp_fail(e, "write_failed", "Could not create the folder %s.", path);
    pack_path(h, p, file, "", path);
    ok = ok && hp_write_file(path, b.p, b.n, e);
    hp_buf_free(&b);
    return ok;
}

// NULL if the file is missing, damaged or describes another pack.
static pack *pack_read(const hp_hf *h, const char *repo, const char *name, const char *file) {
    char path[PATH_CAP];
    hp_buf b = {0};
    pack *p = pack_new(repo, name);
    bool media = find_media(repo, name) != NULL;
    pack_path(h, p, file, "", path);
    hp_json *v = hp_exists(path) && hp_read_file(path, &b, MAX_LISTING, NULL) ? hp_json_parse(hp_buf_cstr(&b), b.n, NULL) : NULL;
    const char *rev = hp_jstr(v, "revision", NULL), *license = hp_jstr(v, "license", NULL), *trigger = hp_jstr(v, "trigger", NULL);
    bool lora = is_lora_name(name);
    const hp_json *files = hp_jget(v, "files");
    bool ok = v && files && files->type == HP_JARR && hp_ieq(hp_jstr(v, "repo", ""), repo) && hp_ieq(hp_jstr(v, "pack", ""), name);
    if (ok && files->len) {
        ok = rev && is_hex(rev, 40);
        p->revision = hp_strdup(rev);
        p->license = license ? hp_strdup(license) : NULL;
        p->trigger = trigger ? hp_strdup(trigger) : NULL;
        p->installed_ms = hp_jint(v, "installed_ms", 0);
        HP_JEACH(f, files) {
            const char *fp = hp_jstr(f, "path", ""), *sha = hp_jstr(f, "sha256", "");
            const char *from = hp_jstr(f, "repo", NULL), *at = hp_jstr(f, "revision", "");
            int64_t size = hp_jint(f, "size", 0);
            ok = ok && (lora ? lora_path(fp) && !p->n : safe_path(fp) && (hp_ends(fp, ".gguf") || (media && hp_ends(fp, ".safetensors")))) && size > 0 && size <= MAX_FILE &&
                 is_hex(sha, 64) && p->n < MAX_GGUF && (!from || (valid_repo(from) && is_hex(at, 40)));
            if (!ok) break;
            pfile *added = pack_add_file(p, fp, size, sha);
            if (from) file_from(added, from, at);
            ok = safe_name(added->name, strlen(added->name));
        }
    }
    hp_json_free(v);
    hp_buf_free(&b);
    if (ok) return p;
    pack_free(p);
    return NULL;
}

// ---- which packs a repository has -----------------------------------------

typedef struct entry {
    const char *path;
    size_t      dir;          // length of the folder with its slash, 0 at the top
    size_t      stem;         // length without the shard suffix and ".gguf"
    int         part, parts;  // 0 when the name has no shard suffix
    int64_t     size;
    const char *sha256;
} entry;

typedef struct group {
    const entry *e;
    size_t       n;
    char         name[MAX_NAME + 1];
    bool         by_file;     // named after the file, not after the folder
    bool         drop;
} group;

static bool contains_i(const char *s, const char *word) {
    size_t n = strlen(word);
    for (; *s; s++) {
        size_t i = 0;
        while (i < n && tolower((unsigned char)s[i]) == word[i]) i++;
        if (i == n) return true;
    }
    return false;
}

static bool starts_i(const char *s, const char *word) {
    for (; *word; s++, word++) if (tolower((unsigned char)*s) != *word) return false;
    return true;
}

// Vision projectors, draft models and calibration data are no chat models by themselves.
static bool is_companion(const char *name) {
    return contains_i(name, "mmproj") || starts_i(name, "mtp-") || starts_i(name, "dflash") || contains_i(name, "imatrix");
}

static int digits5(const char *s) {
    int v = 0;
    for (int i = 0; i < 5; i++) {
        if (!isdigit((unsigned char)s[i])) return -1;
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

static bool make_entry(const char *path, int64_t size, const char *sha256, entry *out) {
    if (!hp_ends(path, ".gguf") || !safe_path(path) || !is_hex(sha256, 64) || size <= 0 || size > MAX_FILE) return false;
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
    if (is_companion(name)) return false;
    *out = (entry){.path = path, .dir = (size_t)(name - path), .stem = strlen(path) - 5, .size = size, .sha256 = sha256};
    // name-00001-of-00002
    const char *tail = out->stem - out->dir > 15 ? path + out->stem - 15 : "";
    if (tail[0] == '-' && memcmp(tail + 6, "-of-", 4) == 0) {
        int part = digits5(tail + 1), parts = digits5(tail + 10);
        if (part >= 0 && parts >= 0) {
            if (part < 1 || part > parts) return false;
            out->part = part;
            out->parts = parts;
            out->stem -= 15;
        }
    }
    return true;
}

static int cmp_text(const char *a, size_t an, const char *b, size_t bn) {
    int c = memcmp(a, b, an < bn ? an : bn);
    return c ? c : an < bn ? -1 : an > bn;
}

static int cmp_entry(const void *x, const void *y) {
    const entry *a = x, *b = y;
    int c = cmp_text(a->path, a->dir, b->path, b->dir);
    if (!c) c = cmp_text(a->path, a->stem, b->path, b->stem);
    if (!c) c = a->parts - b->parts;
    return c ? c : a->part - b->part;
}

static bool same_dir(const entry *a, const entry *b) {
    return cmp_text(a->path, a->dir, b->path, b->dir) == 0;
}

static bool is_sep(char c) { return c == '-' || c == '_' || c == '.'; }

// "Qwen4-35B-A3B-UD-Q4_K_M" in "unsloth/Qwen4-35B-A3B-GGUF" becomes "UD-Q4_K_M".
static void name_by_file(const char *repo, const entry *e, char out[MAX_NAME + 1]) {
    char stem[MAX_NAME + 1];
    const char *base = strchr(repo, '/') + 1;
    size_t n = strlen(base), i = 0;
    hp_snprintf(stem, sizeof stem, "%.*s", (int)(e->stem - e->dir), e->path + e->dir);
    if (n > 5 && hp_ieq(base + n - 5, "-gguf")) n -= 5;
    while (i < n && (tolower((unsigned char)base[i]) == tolower((unsigned char)stem[i]) || (is_sep(base[i]) && is_sep(stem[i])))) i++;
    const char *rest = stem + i + 1;
    hp_strcpy(out, MAX_NAME + 1, i == n && is_sep(stem[i]) && safe_name(rest, strlen(rest)) ? rest : stem);
}

static bool name_taken(const group *g, size_t n, size_t self) {
    for (size_t i = 0; i < n; i++) if (i != self && !g[i].drop && hp_ieq(g[i].name, g[self].name)) return true;
    return false;
}

static int cmp_pack(const void *x, const void *y) {
    const pack *a = *(pack *const *)x, *b = *(pack *const *)y;
    return a->bytes != b->bytes ? (a->bytes < b->bytes ? -1 : 1) : strcmp(a->name, b->name);
}

// Sorts the entries and appends one pack per loadable model to l.
static void group_entries(listing *l, entry *en, size_t n) {
    if (!n) return;
    qsort(en, n, sizeof *en, cmp_entry);
    group *g = hp_alloc(n * sizeof *g);
    size_t ng = 0;
    for (size_t i = 0, j; i < n; i = j) {
        bool whole = true;
        for (j = i + 1; j < n && same_dir(&en[i], &en[j]) && en[i].parts == en[j].parts &&
                        !cmp_text(en[i].path, en[i].stem, en[j].path, en[j].stem); j++) {}
        for (size_t k = i; k < j && en[i].parts; k++) whole = whole && en[k].part == (int)(k - i) + 1;
        if (whole && j - i == (size_t)(en[i].parts ? en[i].parts : 1)) {
            g[ng].e = &en[i];
            g[ng++].n = j - i;
        }
    }
    for (size_t i = 0; i < ng; i++) {
        const entry *e = g[i].e;
        bool alone = (i == 0 || !same_dir(e, g[i - 1].e)) && (i + 1 == ng || !same_dir(e, g[i + 1].e));
        g[i].by_file = !e->dir || !alone;
        if (g[i].by_file) name_by_file(l->repo, e, g[i].name);
        else {
            size_t from = e->dir - 1;
            while (from && e->path[from - 1] != '/') from--;
            hp_snprintf(g[i].name, sizeof g[i].name, "%.*s", (int)(e->dir - 1 - from), e->path + from);
        }
    }
    // "phi-2/model-f16" and "bert/model-f16" would both be "model-f16": put the folder in front
    char (*longer)[MAX_NAME + 1] = hp_alloc(ng * sizeof *longer + 1);
    for (size_t i = 0; i < ng; i++) {
        const entry *e = g[i].e;
        if (!e->dir || !name_taken(g, ng, i)) continue;
        char own[MAX_NAME + 1];
        if (g[i].by_file) hp_strcpy(own, sizeof own, g[i].name);
        else name_by_file(l->repo, e, own);
        if (!hp_snprintf(longer[i], sizeof longer[i], "%.*s-%s", (int)(e->dir - 1), e->path, own)) longer[i][0] = 0;
        for (char *c = longer[i]; *c; c++) if (*c == '/') *c = '-';
    }
    for (size_t i = 0; i < ng; i++) if (longer[i][0]) hp_strcpy(g[i].name, sizeof g[i].name, longer[i]);
    free(longer);

    pack **list = hp_alloc(ng * sizeof *list + 1);
    size_t np = 0;
    for (size_t i = 0; i < ng; i++) {
        if (!safe_name(g[i].name, strlen(g[i].name)) || is_lora_name(g[i].name) || name_taken(g, ng, i)) {
            g[i].drop = true;
            hp_log(HP_LOG_WARN, "%s: skipped a pack without a usable name", l->repo);
            continue;
        }
        pack *p = pack_new(l->repo, g[i].name);
        p->revision = hp_strdup(l->revision);
        p->license = l->license ? hp_strdup(l->license) : NULL;
        for (size_t k = 0; k < g[i].n; k++) pack_add_file(p, g[i].e[k].path, g[i].e[k].size, g[i].e[k].sha256);
        list[np++] = p;
    }
    if (np) qsort(list, np, sizeof *list, cmp_pack);
    while (np) {
        list[--np]->next = l->packs;
        l->packs = list[np];
    }
    free(list);
    free(g);
}

// "styles/Oil painting (v2).safetensors" becomes "lora-styles-Oil-painting--v2-"
static void add_lora(listing *l, const char *path, int64_t size, const char *sha256, const char *trigger) {
    char name[3 * MAX_NAME];
    hp_snprintf(name, sizeof name, LORA "%.*s", (int)(strlen(path) - strlen(".safetensors")), path);
    make_safe(name);
    size_t n = strlen(name);
    while (n && name[n - 1] == '.') name[--n] = '-';
    pack **at = &l->loras;
    while (*at && strcmp((*at)->name, name) < 0) at = &(*at)->next;
    bool taken = false;
    for (const pack *p = l->loras; p; p = p->next) taken = taken || hp_ieq(p->name, name);
    pack *p = pack_new(l->repo, name);
    pfile *f = pack_add_file(p, path, size, sha256);
    if (taken || !safe_name(name, n) || !safe_name(f->name, strlen(f->name))) {
        l->skipped++;
        pack_free(p);
        return;
    }
    p->revision = hp_strdup(l->revision);
    p->license = l->license ? hp_strdup(l->license) : NULL;
    p->trigger = trigger ? hp_strdup(trigger) : NULL;
    p->next = *at;
    *at = p;
}

static void free_packs(pack *p) {
    for (pack *next; p; p = next) {
        next = p->next;
        pack_free(p);
    }
}

static void listing_free(listing *l) {
    free_packs(l->packs);
    free_packs(l->loras);
    free(l->bases);
    free(l->repo);
    free(l->revision);
    free(l->license);
    *l = (listing){0};
}

static char *find_license(const hp_json *v) {
    const char *s = hp_jstr(hp_jget(v, "cardData"), "license", NULL);
    HP_JEACH(t, hp_jget(v, "tags")) {
        if (!s && t->type == HP_JSTR && hp_starts(t->str, "license:")) s = t->str + 8;
    }
    return s && *s ? hp_strndup(s, hp_utf8_complete(s, strlen(s) > 100 ? 100 : strlen(s))) : NULL;
}

// The text of a field that is one text or a list of them, "a, b". NULL if there is none
static char *join_texts(const hp_json *v) {
    hp_buf b = {0};
    if (v && v->type == HP_JSTR) hp_buf_str(&b, v->str);
    if (v && v->type == HP_JARR) HP_JEACH(x, v) if (x->type == HP_JSTR && b.n < 200) hp_buf_fmt(&b, "%s%s", b.n ? ", " : "", x->str);
    char *s = b.n ? hp_strndup(b.p, hp_utf8_complete(b.p, b.n > 300 ? 300 : b.n)) : NULL;
    hp_buf_free(&b);
    return s;
}

static bool parse_listing(const char *repo, const hp_json *v, listing *l, hp_err *e) {
    const char *sha = hp_jstr(v, "sha", ""), *id = hp_jstr(v, "id", "");
    const hp_json *files = hp_jget(v, "siblings"), *gated = hp_jget(v, "gated");
    if (!is_hex(sha, 40) || !files || files->type != HP_JARR) {
        return hp_fail(e, "network", "Hugging Face sent an answer for %s that this version does not understand.", repo);
    }
    // a renamed repository answers under its new name
    l->repo = hp_strdup(valid_repo(id) ? id : repo);
    l->revision = hp_strdup(sha);
    l->license = find_license(v);
    l->gated = gated && (gated->type == HP_JSTR || gated->b);
    l->bases = join_texts(hp_jget(hp_jget(v, "cardData"), "base_model"));
    char *trigger = join_texts(hp_jget(hp_jget(v, "cardData"), "instance_prompt"));
    int loras = 0;
    entry *en = hp_alloc((files->len < MAX_GGUF ? files->len : MAX_GGUF) * sizeof *en);
    size_t n = 0;
    HP_JEACH(f, files) {
        const char *path = hp_jstr(f, "rfilename", "");
        const hp_json *lfs = hp_jget(f, "lfs");
        int64_t size = hp_jint(lfs, "size", 0);
        // without a published hash the content could not be checked, so such a file is not offered
        const char *sha256 = hp_jstr(lfs, "sha256", "");
        if (size != hp_jint(f, "size", size)) continue;
        if (n < MAX_GGUF && make_entry(path, size, sha256, &en[n])) n++;
        else if (loras < MAX_GGUF && size > 0 && size <= MAX_LORA && is_hex(sha256, 64) && lora_path(path)) {
            add_lora(l, path, size, sha256, trigger);
            loras++;
        }
    }
    free(trigger);
    group_entries(l, en, n);
    free(en);
    return true;
}

static bool http_fail(const hp_hf *h, const char *repo, int status, hp_err *e) {
    switch (status) {
    case 401:
        if (h->token) return hp_fail(e, "repo_gated", "Hugging Face does not accept the access token in HF_TOKEN. Create a new one at huggingface.co/settings/tokens.");
        // it gives the same answer for a private repository and for one that does not exist
        // fall through
    case 404:
        return hp_fail(e, "repo_not_found", "Hugging Face has no public repository named %s. Check the spelling. A private one needs an access token in the environment variable HF_TOKEN.", repo);
    case 403:
        return hp_fail(e, "repo_gated", "Hugging Face refuses access to %s. Accept its terms on huggingface.co/%s and put an access token of that account into the environment variable HF_TOKEN.", repo, repo);
    case 429:
        return hp_fail(e, "network", "Hugging Face received too many requests from this network. Try again in five minutes.");
    default:
        return hp_fail(e, "network", "Hugging Face answered with status %d. Try again later.", status);
    }
}

typedef struct text_sink {
    hp_buf b;
    bool   too_large;
} text_sink;

static bool collect(const void *data, size_t n, const hp_https_res *res, void *ud) {
    text_sink *s = ud;
    s->too_large = s->b.n + n > MAX_LISTING;
    if (!s->too_large) hp_buf_add(&s->b, data, n);
    return !s->too_large;
}

// One request gives the revision, the licence and all files with size and hash, so they always fit together.
static bool list_repo(const hp_hf *h, const char *repo, hp_atomic *cancel, listing *l, hp_err *e) {
    hp_buf url = {0};
    text_sink body = {0};
    hp_https_res res = {0};
    hp_buf_fmt(&url, "https://huggingface.co/api/models/%s?blobs=true", repo);
    hp_https_req req = {.url = url.p, .bearer = h->token, .range_from = -1, .range_to = -1, .on_data = collect, .ud = &body, .cancel = cancel};
    bool ok = hp_hf_fetch(&req, &res, e);
    if (body.too_large) ok = hp_fail(e, "network", "The file list of %s is too large.", repo);
    else if (ok && res.status != 200) ok = http_fail(h, repo, res.status, e);
    if (ok) {
        hp_json *v = hp_json_parse(hp_buf_cstr(&body.b), body.b.n, NULL);
        ok = parse_listing(repo, v, l, e);
        hp_json_free(v);
    }
    hp_buf_free(&url);
    hp_buf_free(&body.b);
    return ok;
}

// ---- lists. h->lock is held -----------------------------------------------

static job *find_job(hp_hf *h, const char *repo, const char *name) {
    for (job *j = h->jobs; j; j = j->next) if (same_id(j->p, repo, name)) return j;
    return NULL;
}

static pack *find_installed(hp_hf *h, const char *repo, const char *name) {
    for (pack *p = h->installed; p; p = p->next) if (same_id(p, repo, name)) return p;
    return NULL;
}

static void add_installed(hp_hf *h, pack *p) {
    pack **at = &h->installed;
    while (*at) {
        int c = strcmp((*at)->repo, p->repo);
        if (c > 0 || (!c && strcmp((*at)->name, p->name) > 0)) break;
        at = &(*at)->next;
    }
    p->next = *at;
    *at = p;
}

static void unlink_installed(hp_hf *h, pack *p) {
    pack **at = &h->installed;
    while (*at != p) at = &(*at)->next;
    *at = p->next;
    p->next = NULL;
}

static job *add_job(hp_hf *h, pack *p, int state) {
    job *j = hp_alloc(sizeof *j), **at = &h->jobs;
    j->p = p;
    j->state = state;
    while (*at) at = &(*at)->next;
    *at = j;
    return j;
}

static void remove_job(hp_hf *h, job *j) {
    job **at = &h->jobs;
    while (*at != j) at = &(*at)->next;
    *at = j->next;
    pack_free(j->p);
    free(j);
}

// An installed file with this content, NULL if there is none.
static const pfile *find_twin(hp_hf *h, const pfile *f, const pack **owner) {
    for (const pack *p = h->installed; p; p = p->next) {
        for (size_t i = 0; i < p->n; i++) {
            if (p->files[i].size != f->size || strcmp(p->files[i].sha256, f->sha256) != 0) continue;
            *owner = p;
            return &p->files[i];
        }
    }
    return NULL;
}

// ---- files on the disk ----------------------------------------------------

static int64_t chunk_count(const pfile *f) { return (f->size + hp_hf_chunk - 1) / hp_hf_chunk; }

static int64_t chunk_size(const pfile *f, int64_t c) {
    int64_t left = f->size - c * hp_hf_chunk;
    return left < hp_hf_chunk ? left : hp_hf_chunk;
}

static bool has_chunk(const pfile *f, int64_t c) { return f->bits[c / 8] >> (c % 8) & 1; }

static void map_header(const pfile *f, char out[MAP_HEADER]) {
    memset(out, 0, MAP_HEADER);
    hp_snprintf(out, MAP_HEADER, "hpmap1 %lld %lld %s\n", (long long)hp_hf_chunk, (long long)f->size, f->sha256);
}

// Reads which chunks are finished: none if there is nothing that can be continued.
static void load_map(const hp_hf *h, const pack *p, pfile *f) {
    char path[PATH_CAP], head[MAP_HEADER];
    size_t n = (size_t)(chunk_count(f) + 7) / 8;
    hp_buf b = {0};
    free(f->bits);
    f->bits = hp_alloc(n);
    f->done = 0;
    pack_path(h, p, f->name, ".part", path);
    bool ok = hp_file_size(path) == f->size;
    pack_path(h, p, f->name, ".part.map", path);
    ok = ok && hp_file_size(path) == (int64_t)(MAP_HEADER + n) && hp_read_file(path, &b, MAP_HEADER + n, NULL);
    map_header(f, head);
    ok = ok && b.n == MAP_HEADER + n && memcmp(b.p, head, MAP_HEADER) == 0;
    if (ok) {
        memcpy(f->bits, b.p + MAP_HEADER, n);
        for (int64_t c = 0; c < chunk_count(f); c++) if (has_chunk(f, c)) f->done += chunk_size(f, c);
    }
    f->partial = ok;
    hp_buf_free(&b);
}

static bool write_map(const hp_hf *h, const pack *p, const pfile *f, uint8_t fill, hp_err *e) {
    char path[PATH_CAP];
    size_t n = MAP_HEADER + (size_t)(chunk_count(f) + 7) / 8;
    char *data = hp_alloc(n);
    map_header(f, data);
    memset(data + MAP_HEADER, fill, n - MAP_HEADER);
    pack_path(h, p, f->name, ".part.map", path);
    bool ok = hp_write_file(path, data, n, e);
    free(data);
    return ok;
}

static void remove_part(const hp_hf *h, const pack *p, const char *name) {
    char path[PATH_CAP];
    pack_path(h, p, name, ".part.map", path);
    hp_remove(path);
    pack_path(h, p, name, ".part", path);
    hp_remove(path);
}

// Looks at every file of a pack. Returns the bytes that are there.
static int64_t measure(const hp_hf *h, pack *p) {
    char path[PATH_CAP];
    int64_t sum = 0;
    for (size_t i = 0; i < p->n; i++) {
        pfile *f = &p->files[i];
        pack_path(h, p, f->name, "", path);
        f->have = hp_file_size(path) == f->size;
        if (f->have) f->done = f->size;
        else load_map(h, p, f);
        sum += f->done;
    }
    return sum;
}

static bool complete(const pack *p) {
    for (size_t i = 0; i < p->n; i++) if (!p->files[i].have) return false;
    return p->n > 0;
}

typedef struct names {
    char **v;
    size_t n;
    const pack *owner;
} names;

static void names_add(names *l, const char *s) {
    l->v = hp_realloc(l->v, (l->n + 1) * sizeof *l->v);
    l->v[l->n++] = hp_strdup(s);
}

static bool collect_ours(const hp_dirent *e, void *ud) {
    names *l = ud;
    if (e->is_dir) return true;
    // A pack can share its directory with user files. Only the manifest identifies our weights.
    bool ours = !strcmp(e->name, INSTALLED) || !strcmp(e->name, UNFINISHED);
    for (size_t i = 0; !ours && i < l->owner->n; i++) {
        const char *name = l->owner->files[i].name;
        if (!hp_starts(e->name, name)) continue;
        const char *suffix = e->name + strlen(name);
        ours = !*suffix || !strcmp(suffix, ".part") || !strcmp(suffix, ".part.map");
    }
    if (ours) names_add(l, e->name);
    return true;
}

static void names_free(names *l) {
    for (size_t i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
}

// A model file, with something behind its name
static bool is_weights(const char *name, const char *suffix) {
    static const char *const ext[] = {".gguf", ".safetensors"};
    size_t n = strlen(name), k = strlen(suffix);
    if (n < k || strcmp(name + n - k, suffix) != 0) return false;
    for (size_t i = 0; i < HP_COUNT(ext); i++) {
        size_t len = strlen(ext[i]);
        if (n - k >= len && !memcmp(name + n - k - len, ext[i], len)) return true;
    }
    return false;
}

static bool is_data(const char *name) { return is_weights(name, "") || is_weights(name, ".part"); }

// Deleting a pack, first part: afterwards it is no longer a pack, and its data has other names. These go into *data, and
// the folder as the last one.
// If that is interrupted, or the second part fails, clean_leftovers finds them by these names at the next start.
static bool wipe(const hp_hf *h, const pack *p, names *data, hp_err *e) {
    char from[PATH_CAP], to[PATH_CAP];
    names l = {.owner = p};
    bool ok = true;
    pack_path(h, p, NULL, "", from);
    hp_list_dir(from, collect_ours, &l);
    // Renaming shows whether another program holds a file while everything can still be put back.
    size_t moved = 0;
    for (; moved < l.n && ok; moved++) {
        if (!is_data(l.v[moved])) continue;
        pack_path(h, p, l.v[moved], "", from);
        pack_path(h, p, l.v[moved], ".deleted", to);
        ok = !hp_exists(to) && hp_rename(from, to);
    }
    if (!ok) {
        moved--;
        hp_fail(e, "file_in_use", "%s is in use by another program or write-protected, so nothing was deleted. Unload the model or check the permissions of its folder, then try again.", l.v[moved]);
    }
    for (size_t i = 0; i < l.n; i++) {
        bool is = is_data(l.v[i]);
        pack_path(h, p, l.v[i], "", from);
        pack_path(h, p, l.v[i], ".deleted", to);
        if (!ok) {
            if (is && i < moved) hp_rename(to, from);
        } else if (is) names_add(data, to);
        else if (!hp_remove(from)) hp_log(HP_LOG_WARN, "Could not delete %s", from);
    }
    names_free(&l);
    pack_path(h, p, NULL, "", from);
    if (ok) names_add(data, from);
    return ok;
}

// Second part: the data, and then the folders as far as they are empty. Large files take seconds, so h->lock is released meanwhile.
static void sweep(hp_hf *h, names *data) {
    h->calls++;
    h->sweeps++;
    hp_unlock(&h->lock);
    size_t last = data->n - 1;
    for (size_t i = 0; i < last; i++) {
        if (!hp_hf_remove(data->v[i])) hp_log(HP_LOG_WARN, "Could not delete %s. The next start of the program tries again", data->v[i]);
    }
    hp_lock(&h->lock);
    for (int i = 0; i < 3 && hp_remove(data->v[last]); i++) *strrchr(data->v[last], '/') = 0;
    names_free(data);
    h->sweeps--;
    h->calls--;
    hp_cond_broadcast(&h->cond);
}

// ---- running a download ---------------------------------------------------

static bool halted(job *j) { return hp_atomic_get(&j->halt) != 0; }

// Ends the current run. The first reason counts, and a request to stop is more important than an error.
static void halt_with(hp_hf *h, job *j, const hp_err *e) {
    hp_lock(&h->lock);
    if (e && !halted(j)) j->err = *e;
    hp_atomic_set(&j->halt, 1);
    hp_cond_broadcast(&h->cond);
    hp_unlock(&h->lock);
}

// Sleeps, but not longer than the run lasts.
static void pause_job(hp_hf *h, job *j, uint64_t ms) {
    hp_lock(&h->lock);
    uint64_t now = hp_now_ms(), end = now + ms;
    for (; !halted(j) && now < end; now = hp_now_ms()) hp_cond_wait_ms(&h->cond, &h->lock, (uint32_t)(end - now));
    hp_unlock(&h->lock);
}

static void add_progress(hp_hf *h, job *j, int64_t n, bool from_net) {
    uint64_t now = hp_now_ms();
    hp_lock(&h->lock);
    j->done += n;
    j->rate_bytes += n;
    if (from_net) {
        j->net += n;
        j->trouble.code[0] = 0;
    }
    if (now - j->rate_t >= 1000) {
        double r = (double)j->rate_bytes * 1000 / (double)(now - j->rate_t);
        j->rate = j->rate > 0 ? j->rate * 0.6 + r * 0.4 : r;
        j->rate_t = now;
        j->rate_bytes = 0;
    }
    hp_unlock(&h->lock);
}

static void set_phase(hp_hf *h, job *j, int state, int64_t done) {
    hp_lock(&h->lock);
    j->state = state;
    j->done = done;
    j->rate = 0;
    j->rate_bytes = 0;
    j->rate_t = hp_now_ms();
    hp_unlock(&h->lock);
}

static void set_file(hp_hf *h, job *j, const char *name) {
    hp_lock(&h->lock);
    j->file = name;
    hp_unlock(&h->lock);
}

static bool disk_check(const hp_hf *h, int64_t need, hp_err *e) {
    int64_t avail = hp_hf_disk_free(h->dir);
    if (avail < 0 || avail >= need + DISK_RESERVE) return true;
    return hp_fail(e, "disk_full", "Not enough disk space for this download: it needs %.1f GB including a reserve of 2 GB, and %.1f GB are free on the drive of %s.",
                   (double)(need + DISK_RESERVE) / 1e9, (double)avail / 1e9, h->dir);
}

static bool disk_fail(const hp_hf *h, const char *name, hp_err *e) {
    int64_t avail = hp_hf_disk_free(h->dir);
    if (avail >= 0 && avail < 2 * hp_hf_chunk) return hp_fail(e, "disk_full", "The drive of %s is full. Free some space, then continue the download.", h->dir);
    return hp_fail(e, "write_failed", "Could not write %s in %s. Check the drive and the permissions of the folder.", name, h->dir);
}

typedef struct transfer {
    hp_hf   *h;
    job     *j;
    pfile   *f;
    char    *url;
    hp_file *out, *map;
    hp_mutex map_lock;        // keeps the bytes of the map file in the order of the bits
    int64_t  next;            // all chunks before this one are finished or taken
} transfer;

typedef struct span {
    transfer *t;
    int64_t   off, left;      // what is still missing of this chunk
    int64_t   asked;          // length of the current request
    bool      fatal;          // retrying cannot help
    hp_err    err;
} span;

static void need_listing(span *s) {
    s->fatal = true;
    hp_lock(&s->t->h->lock);
    s->t->j->relist = true;
    hp_unlock(&s->t->h->lock);
}

static bool size_changed(span *s) {
    need_listing(s);
    return hp_fail(&s->err, "size_changed", "%s has another size on Hugging Face than its listing said. Start the download again to read the listing again.", s->t->f->name);
}

static bool store(const void *data, size_t n, const hp_https_res *res, void *ud) {
    span *s = ud;
    transfer *t = s->t;
    if (halted(t->j)) return false;
    bool whole = s->off == 0 && s->asked == t->f->size;
    if (res->status != 206 && !(res->status == 200 && whole)) {
        return hp_fail(&s->err, "network", "The server sent the whole file instead of the requested part. A proxy may be the reason.");
    }
    if (res->total_size >= 0 && res->total_size != t->f->size) return size_changed(s);
    if ((res->content_length >= 0 && res->content_length != s->asked) || (int64_t)n > s->left) {
        return hp_fail(&s->err, "network", "The server sent another amount of data than requested.");
    }
    if (!hp_file_pwrite(t->out, s->off, data, n)) {
        s->fatal = true;
        return disk_fail(t->h, t->f->name, &s->err);
    }
    s->off += (int64_t)n;
    s->left -= (int64_t)n;
    add_progress(t->h, t->j, (int64_t)n, true);
    return true;
}

// Judges a response without a usable body.
static void judge(span *s, int status) {
    transfer *t = s->t;
    const char *repo = t->f->repo ? t->f->repo : t->j->p->repo;
    if (status == 401) {
        s->fatal = true;
        if (t->h->token) http_fail(t->h, repo, status, &s->err);
        else http_fail(t->h, repo, 403, &s->err);
    } else if (status == 404 || status == 410) {
        need_listing(s);
        // the files of an image or video AI are part of this program, so asking again would not find others
        if (t->f->repo) hp_fail(&s->err, "revision_gone", "Hugging Face no longer has %s from %s. A newer version of Hephaestus may offer a replacement.", t->f->name, repo);
        else hp_fail(&s->err, "revision_gone", "Hugging Face no longer has this version of %s. Start the download again to get the current one.", t->f->name);
    } else if (status == 416) {
        size_changed(s);
    } else {
        http_fail(t->h, repo, status, &s->err);
    }
}

static bool commit(transfer *t, int64_t c, hp_err *e) {
    // the data must be on the disk before the bit is, or a power failure would leave a hole
    if (!hp_file_flush(t->out)) return disk_fail(t->h, t->f->name, e);
    hp_lock(&t->map_lock);
    hp_lock(&t->h->lock);
    t->f->bits[c / 8] |= (uint8_t)(1 << (c % 8));
    t->f->done += chunk_size(t->f, c);
    uint8_t byte = t->f->bits[c / 8];
    hp_unlock(&t->h->lock);
    bool ok = hp_file_pwrite(t->map, MAP_HEADER + c / 8, &byte, 1);
    hp_unlock(&t->map_lock);
    return ok || disk_fail(t->h, t->f->name, e);
}

static bool fetch_chunk(transfer *t, int64_t c, hp_err *e) {
    hp_hf *h = t->h;
    job *j = t->j;
    span s = {.t = t, .off = c * hp_hf_chunk, .left = chunk_size(t->f, c)};
    int64_t seen = -1;
    int fails = 0, refused = 0;
    while (s.left > 0) {
        hp_https_res res = {0};
        hp_err net = {0};
        // every attempt resolves the file again, because the signed address behind it expires
        hp_https_req req = {.url = t->url, .bearer = h->token, .range_from = s.off, .range_to = s.off + s.left - 1,
                            .on_data = store, .ud = &s, .cancel = &j->halt};
        s.asked = s.left;
        s.err.code[0] = 0;
        bool ok = hp_hf_fetch(&req, &res, &net);
        if (s.left <= 0) break;
        if (halted(j)) return false;
        if (!s.err.code[0]) {
            if (!ok) s.err = net;
            else if (res.status == 200 || res.status == 206) hp_fail(&s.err, "network", "The connection ended early.");
            else judge(&s, res.status);
        }
        // the storage behind Hugging Face also says 403 for an expired address, so one is no proof
        refused = ok && res.status == 403 ? refused + 1 : 0;
        if (s.fatal || refused == 3) {
            *e = s.err;
            return false;
        }
        hp_lock(&h->lock);
        if (j->net != seen) fails = 0;
        seen = j->net;
        fails++;
        if (fails >= 3) j->trouble = s.err;
        uint64_t wait = (uint64_t)hp_hf_retry_ms << (fails < 6 ? fails - 1 : 5);
        if (wait > 30 * (uint64_t)hp_hf_retry_ms) wait = 30 * (uint64_t)hp_hf_retry_ms;
        if (res.status == 429 && wait < 15 * (uint64_t)hp_hf_retry_ms) wait = 15 * (uint64_t)hp_hf_retry_ms;
        hp_unlock(&h->lock);
        hp_log(HP_LOG_DEBUG, "%s, failed attempt %d: %s", t->f->name, fails, s.err.msg);
        if (fails >= hp_hf_give_up) {
            return hp_fail(e, s.err.code, "The download stopped after %d attempts without progress. What is there is kept, so it can be continued later. Last problem: %s",
                           fails, s.err.msg);
        }
        pause_job(h, j, wait);
        if (halted(j)) return false;
    }
    return commit(t, c, e);
}

static void fetch_chunks(void *arg) {
    transfer *t = arg;
    int64_t count = chunk_count(t->f);
    while (!halted(t->j)) {
        hp_err e = {0};
        hp_lock(&t->h->lock);
        while (t->next < count && has_chunk(t->f, t->next)) t->next++;
        int64_t c = t->next++;
        hp_unlock(&t->h->lock);
        if (c >= count) return;
        if (!fetch_chunk(t, c, &e)) halt_with(t->h, t->j, &e);
    }
}

static void file_url(hp_buf *url, const pack *p, const pfile *f) {
    hp_buf_fmt(url, "https://huggingface.co/%s/resolve/%s/", f->repo ? f->repo : p->repo, f->repo ? f->revision : p->revision);
    for (const char *c = f->path; *c; c++) {
        if ((unsigned char)*c < 0x80 && (isalnum((unsigned char)*c) || strchr("/._-", *c))) hp_buf_ch(url, *c);
        else hp_buf_fmt(url, "%%%02X", (unsigned char)*c);
    }
}

static bool download_file(hp_hf *h, job *j, pfile *f, hp_err *e) {
    pack *p = j->p;
    char part[PATH_CAP], map[PATH_CAP];
    transfer t = {.h = h, .j = j, .f = f};
    pack_path(h, p, f->name, ".part", part);
    pack_path(h, p, f->name, ".part.map", map);
    bool fresh = !f->partial;
    if (!fresh && f->done == f->size) return true;
    if (fresh) {
        remove_part(h, p, f->name);
        // never write into an old file: it could be a link
        if (hp_exists(part)) return hp_fail(e, "file_in_use", "%s is in use by another program.", part);
    }
    t.out = hp_file_open(part, true, e);
    if (!t.out) return false;
    bool ok = true;
    if (fresh) ok = hp_file_resize(t.out, f->size) ? write_map(h, p, f, 0, e) : disk_fail(h, f->name, e);
    if (ok) ok = (t.map = hp_file_open(map, true, e)) != NULL;
    if (ok) {
        hp_buf url = {0};
        file_url(&url, p, f);
        t.url = url.p;
        hp_mutex_init(&t.map_lock);
        hp_thread *more[WORKERS - 1] = {0};
        for (int i = 0; i < WORKERS - 1 && i + 1 < chunk_count(f); i++) more[i] = hp_thread_start(fetch_chunks, &t);
        fetch_chunks(&t);
        for (int i = 0; i < WORKERS - 1; i++) if (more[i]) hp_thread_join(more[i]);
        hp_mutex_free(&t.map_lock);
        hp_buf_free(&url);
        ok = !halted(j);
    }
    hp_file_close(t.map);
    hp_file_close(t.out);
    return ok;
}

// Reuse the download verifier for installed files. A shared file is only counted once it is linked.
static bool check_content(hp_hf *h, job *j, const pfile *f, const char *path, bool progress, hp_err *e) {
    char got[65];
    hp_file *in = hp_file_open(path, false, e);
    if (!in) return false;
    char *buf = hp_alloc(VERIFY_BUF);
    hp_sha256 sha;
    hp_sha256_init(&sha);
    int64_t off = 0, n = 0;
    while (off < f->size && !halted(j) && (n = hp_file_pread(in, off, buf, VERIFY_BUF)) > 0) {
        hp_sha256_add(&sha, buf, (size_t)n);
        off += n;
        if (progress) add_progress(h, j, n, false);
    }
    free(buf);
    hp_file_close(in);
    if (halted(j)) return false;
    if (n < 0) return hp_fail(e, "read_failed", "Could not read %s again to check it. The drive may be failing.", path);
    hp_sha256_hex(&sha, got);
    return (off == f->size && !strcmp(got, f->sha256)) || hp_fail(e, "hash_mismatch", "%s does not match its published SHA-256.", f->name);
}

static bool verify_file(hp_hf *h, job *j, pfile *f, hp_err *e) {
    char part[PATH_CAP], final[PATH_CAP];
    pack_path(h, j->p, f->name, ".part", part);
    pack_path(h, j->p, f->name, "", final);
    hp_err why = {0};
    if (!check_content(h, j, f, part, true, &why)) {
        if (halted(j) || strcmp(why.code, "hash_mismatch")) {
            if (e) *e = why;
            return false;
        }
        remove_part(h, j->p, f->name);
        hp_lock(&h->lock);
        f->done = 0;
        hp_unlock(&h->lock);
        return hp_fail(e, "hash_mismatch", "%s arrived damaged (its SHA-256 is not the published one) and was deleted. Start the download again to fetch it again.", f->name);
    }
    // a virus scanner can hold a file of this size for a while
    bool ok = false;
    for (int i = 0; i < 10 && !ok && !halted(j); i++) ok = hp_rename(part, final);
    if (!ok) return halted(j) ? false : hp_fail(e, "write_failed", "Could not rename %s. Another program is using it.", part);
    pack_path(h, j->p, f->name, ".part.map", part);
    hp_remove(part);
    hp_lock(&h->lock);
    f->have = true;
    f->done = f->size;
    hp_unlock(&h->lock);
    return true;
}

// Takes over the file list of a new listing and sorts out what is on the disk from before.
static bool adopt_listing(hp_hf *h, job *j, hp_err *e) {
    bool lora = is_lora_name(j->p->name);
    listing l = {.packs = pack_from_media(j->p->repo, j->p->name)};
    char final[PATH_CAP], part[PATH_CAP];
    // short trouble must not end a download that waited in the queue all night. Anything longer is reported soon
    bool listed = l.packs || list_repo(h, j->p->repo, &j->halt, &l, e);
    for (int i = 0; i < 3 && !listed && e && !strcmp(e->code, "network"); i++) {
        pause_job(h, j, (uint64_t)hp_hf_retry_ms << i);
        if (halted(j)) return false;
        listed = list_repo(h, j->p->repo, &j->halt, &l, e);
    }
    if (!listed) return false;
    pack *now = lora ? l.loras : l.packs, *old = j->p;
    while (now && !hp_ieq(now->name, old->name)) now = now->next;
    if (!now || (l.gated && !h->token)) {
        if (now) http_fail(h, old->repo, 403, e);
        else hp_fail(e, "pack_not_found", "%s has no pack named %s any more.", old->repo, old->name);
        listing_free(&l);
        return false;
    }
    for (size_t i = 0; i < old->n; i++) {
        bool keep = false;
        for (size_t k = 0; k < now->n; k++) keep = keep || !strcmp(now->files[k].name, old->files[i].name);
        if (keep) continue;
        pack_path(h, old, old->files[i].name, "", final);
        hp_remove(final);
        remove_part(h, old, old->files[i].name);
    }
    bool ok = true;
    for (size_t k = 0; k < now->n && ok; k++) {
        pfile *f = &now->files[k];
        bool known = false, replaced = false;
        for (size_t i = 0; i < old->n; i++) {
            if (strcmp(old->files[i].name, f->name) != 0) continue;
            known = old->files[i].size == f->size && !strcmp(old->files[i].sha256, f->sha256);
            replaced = !known;
        }
        // a finished file of unknown origin is checked like a download instead of being trusted or thrown away
        pack_path(h, old, f->name, "", final);
        pack_path(h, old, f->name, ".part", part);
        if (known || !hp_exists(final)) continue;
        remove_part(h, old, f->name);
        if (replaced || hp_file_size(final) != f->size) hp_remove(final);
        else ok = hp_rename(final, part) ? write_map(h, old, f, 0xFF, e) : hp_fail(e, "file_in_use", "%s is in use by another program.", final);
    }
    if (ok) {
        hp_lock(&h->lock);
        pfile *files = old->files;
        size_t n = old->n;
        old->files = now->files;
        old->n = now->n;
        old->bytes = now->bytes;
        now->files = files;
        now->n = n;
        free(old->revision);
        free(old->license);
        old->revision = hp_strdup(now->revision);
        old->license = now->license ? hp_strdup(now->license) : NULL;
        free(old->trigger);
        old->trigger = now->trigger ? hp_strdup(now->trigger) : NULL;
        j->relist = false;
        hp_unlock(&h->lock);
    }
    listing_free(&l);
    return ok;
}

static void link_files(hp_hf *h, job *j) {
    char from[PATH_CAP], to[PATH_CAP];
    for (size_t i = 0; i < j->p->n && !halted(j); i++) {
        pfile *f = &j->p->files[i];
        const pack *owner = NULL;
        if (f->have) continue;
        hp_lock(&h->lock);
        const pfile *twin = find_twin(h, f, &owner);
        if (twin) pack_path(h, owner, twin->name, "", from);
        hp_unlock(&h->lock);
        if (!twin || hp_file_size(from) != f->size) continue;
        set_file(h, j, f->name);
        if (!check_content(h, j, f, from, false, NULL)) {
            if (!halted(j)) hp_log(HP_LOG_WARN, "Could not verify %s. Downloading a fresh copy.", from);
            continue;
        }
        pack_path(h, j->p, f->name, "", to);
        hp_remove(to);
        if (!hp_hf_link(from, to)) {
            hp_log(HP_LOG_INFO, "%s cannot be shared with another pack on this drive and is downloaded", f->name);
            continue;
        }
        remove_part(h, j->p, f->name);
        hp_lock(&h->lock);
        f->have = true;
        f->done = f->size;
        hp_unlock(&h->lock);
    }
}

static int64_t sum_done(const pack *p) {
    int64_t sum = 0;
    for (size_t i = 0; i < p->n; i++) sum += p->files[i].done;
    return sum;
}

// Space that unfinished files already take beyond their finished chunks. That is all of it on drives without sparse files.
static int64_t reserved(const hp_hf *h, const pack *p) {
    char part[PATH_CAP];
    int64_t sum = 0;
    for (size_t i = 0; i < p->n; i++) {
        const pfile *f = &p->files[i];
        if (f->have || !f->partial) continue;
        pack_path(h, p, f->name, ".part", part);
        int64_t more = hp_file_allocated(part) - f->done;
        if (more > 0) sum += more < f->size - f->done ? more : f->size - f->done;
    }
    return sum;
}

// ---- what a LoRA is for ----------------------------------------------------
// A .safetensors file begins with the length of a JSON text in 8 bytes, and that text, which names all its tensors.

// Reads the first n bytes of the file, from path or, if that is NULL, from Hugging Face.
static bool read_start(const hp_hf *h, job *j, const char *path, int64_t n, hp_buf *out) {
    hp_buf_clear(out);
    if (path) {
        hp_file *in = hp_file_open(path, false, NULL);
        if (!in) return false;
        hp_buf_reserve(out, (size_t)n);
        int64_t got = 0;
        for (int64_t k = 0; got < n && (k = hp_file_pread(in, got, out->p + got, (size_t)(n - got))) > 0;) got += k;
        hp_file_close(in);
        out->n = (size_t)got;
        return got == n;
    }
    hp_buf url = {0};
    text_sink body = {0};
    hp_https_res res = {0};
    file_url(&url, j->p, &j->p->files[0]);
    hp_https_req req = {.url = url.p, .bearer = h->token, .range_from = 0, .range_to = n - 1, .on_data = collect, .ud = &body, .cancel = &j->halt};
    bool ok = hp_hf_fetch(&req, &res, NULL) && res.status == 206 && (int64_t)body.b.n == n;
    hp_buf_free(&url);
    hp_buf_free(out);
    *out = body.b;
    return ok;
}

// Says which of the image AIs the LoRA fits, as *fits and *lora of hp_lora_fits. false: the file could not be read.
static bool inspect_lora(const hp_hf *h, job *j, const char *path, const pfile *f, uint32_t *fits, bool *lora) {
    hp_buf b = {0};
    int64_t have = f->size < 256 * 1024 ? f->size : 256 * 1024;
    bool ok = f->size > 8 && read_start(h, j, path, have, &b);
    *fits = 0;
    *lora = false;
    if (ok) {
        uint64_t n = 0;
        for (int i = 7; i >= 0; i--) n = n << 8 | (unsigned char)b.p[i];
        if (n <= HP_LORA_HEADER && (int64_t)n <= f->size - 8) {
            if ((int64_t)n > have - 8) ok = read_start(h, j, path, (int64_t)n + 8, &b);
            hp_json *v = ok ? hp_json_parse(b.p + 8, (size_t)n, NULL) : NULL;
            if (v) *fits = hp_lora_fits(v, lora);
            hp_json_free(v);
        }
    }
    hp_buf_free(&b);
    return ok;
}

static bool refuse_lora(const pfile *f, bool lora, hp_err *e) {
    char names[300] = "";
    for (size_t i = 0; i < hp_media_count; i++) {
        if (!hp_media_list[i].width) continue;
        hp_snprintf(names + strlen(names), sizeof names - strlen(names), "%s%s", *names ? ", " : "", hp_media_list[i].name);
    }
    if (!lora) return hp_fail(e, "not_a_lora", "%s is not a LoRA. Cancel this download and choose another file.", f->name);
    return hp_fail(e, "lora_unfit", "%s was made for another model. LoRAs work here for: %s. Cancel this download and choose another one.", f->name, names);
}

static bool run_job(hp_hf *h, job *j, hp_err *e) {
    pack *p = j->p;
    char path[PATH_CAP];
    if ((!p->n || j->relist) && !adopt_listing(h, j, e)) return false;
    if (!pack_write(h, p, UNFINISHED, e)) return false;
    hp_lock(&h->lock);
    measure(h, p);
    hp_unlock(&h->lock);
    link_files(h, j);
    set_phase(h, j, ST_STARTING, sum_done(p));
    // somebody may have deleted a model to make room for this one
    hp_lock(&h->lock);
    while (h->sweeps && !halted(j)) hp_cond_wait(&h->cond, &h->lock);
    hp_unlock(&h->lock);
    if (halted(j)) return false;
    bool lora = is_lora_name(p->name), is = false;
    uint32_t fits = 0;
    // The start of the file already says whether it is of any use. If it cannot be had, the check after the download decides.
    if (lora && !complete(p) && inspect_lora(h, j, NULL, &p->files[0], &fits, &is) && !fits) return refuse_lora(&p->files[0], is, e);
    if (halted(j)) return false;
    if (!complete(p)) {
        int64_t missing = p->bytes - sum_done(p), need = missing - reserved(h, p);
        if (need > 0 && !disk_check(h, need, e)) return false;
        if (missing) hp_log(HP_LOG_INFO, "Downloading %s:%s, %.2f GB to go", p->repo, p->name, (double)missing / 1e9);
        set_phase(h, j, ST_DOWNLOADING, sum_done(p));
        for (size_t i = 0; i < p->n; i++) {
            if (p->files[i].have) continue;
            set_file(h, j, p->files[i].name);
            if (!download_file(h, j, &p->files[i], e)) return false;
        }
        int64_t checked = 0;
        for (size_t i = 0; i < p->n; i++) if (p->files[i].have) checked += p->files[i].size;
        set_phase(h, j, ST_VERIFYING, checked);
        for (size_t i = 0; i < p->n; i++) {
            if (p->files[i].have) continue;
            set_file(h, j, p->files[i].name);
            if (!verify_file(h, j, &p->files[i], e)) return false;
        }
    }
    if (lora) {
        pack_path(h, p, p->files[0].name, "", path);
        if (!inspect_lora(h, j, path, &p->files[0], &fits, &is)) return hp_fail(e, "read_failed", "Could not read %s again to check it.", path);
        if (!fits) return refuse_lora(&p->files[0], is, e);
        p->fits = fits;
    }
    p->installed_ms = hp_unix_ms();
    if (!pack_write(h, p, INSTALLED, e)) return false;
    pack_path(h, p, UNFINISHED, "", path);
    hp_remove(path);
    return true;
}

static void runner(void *arg) {
    hp_hf *h = arg;
    hp_lock(&h->lock);
    while (!hp_atomic_get(&h->closing)) {
        job *j = NULL;
        for (job *k = h->jobs; k; k = k->next) if (k->state == ST_STARTING && (!j || k->order < j->order)) j = k;
        if (!j) {
            hp_cond_wait(&h->cond, &h->lock);
            continue;
        }
        h->active = j;
        j->stop = false;
        j->net = 0;
        j->err = j->trouble = (hp_err){0};
        hp_atomic_set(&j->halt, 0);
        hp_unlock(&h->lock);

        hp_err e = {0};
        bool ok = run_job(h, j, &e);

        hp_lock(&h->lock);
        h->active = NULL;
        if (ok) {
            pack *p = j->p;
            hp_log(HP_LOG_INFO, "Installed %s:%s", p->repo, p->name);
            j->p = NULL;
            remove_job(h, j);
            add_installed(h, p);
        } else {
            // an error of a chunk thread is in j->err already
            if (!j->err.code[0]) j->err = e;
            j->state = j->stop ? ST_PAUSED : ST_FAILED;
            j->file = NULL;
            j->rate = 0;
            j->done = sum_done(j->p);
            if (!j->stop) hp_log(HP_LOG_WARN, "Download of %s:%s failed: %s", j->p->repo, j->p->name, j->err.msg);
        }
        hp_cond_broadcast(&h->cond);
    }
    hp_unlock(&h->lock);
}

// Asks a job to stop and waits until the runner has let go of it. Returns the job, or NULL if it is gone.
// for_good: the caller is going to remove it, so starting it again in the meantime does not count.
static job *stop_job(hp_hf *h, const char *repo, const char *name, bool for_good) {
    for (bool asked = false;; asked = true) {
        job *j = find_job(h, repo, name);
        if (!j || h->active != j) {
            if (j && j->state == ST_STARTING && (for_good || !asked)) j->state = ST_PAUSED;
            return j;
        }
        if (asked && !for_good && !j->stop) return j;
        j->stop = true;
        hp_atomic_set(&j->halt, 1);
        hp_cond_broadcast(&h->cond);
        hp_cond_wait(&h->cond, &h->lock);
    }
}

// ---- the interface --------------------------------------------------------

typedef struct scan {
    hp_hf *h;
    int    depth;             // 0: owners, 1: repositories, 2: packs
    char   rel[2 * MAX_NAME + 4];
} scan;

typedef struct leftovers {
    char path[PATH_CAP];
    int  removed;
} leftovers;

// Atomic writes use <manifest or chunk map>.<process>-<serial>.tmp.
// Older versions also used a bare .tmp or a short hexadecimal identifier.
static bool temporary_name(const char *name) {
    char base[MAX_NAME + 64];
    if (!hp_ends(name, ".tmp") || !hp_strcpy(base, sizeof base, name)) return false;
    base[strlen(base) - 4] = 0;
    if (!strcmp(base, INSTALLED) || !strcmp(base, UNFINISHED)) return true;
    char *dot = strrchr(base, '.');
    if (!dot || !dot[1]) return false;
    *dot++ = 0;
    if (strcmp(base, INSTALLED) && strcmp(base, UNFINISHED) && !is_weights(base, ".part.map")) return false;
    const char *end = dot + strspn(dot, "0123456789");
    if (end > dot && *end == '-' && end[1]) return !end[1 + strspn(end + 1, "0123456789")];
    return strlen(dot) <= 16 && strspn(dot, "0123456789abcdefABCDEF") == strlen(dot);
}

// Only names that this program makes, see wipe() and hp_write_file(): people keep other files in the models folder, too.
static bool clean_leftovers(const hp_dirent *e, void *ud) {
    char path[PATH_CAP];
    leftovers *l = ud;
    bool ours = is_weights(e->name, ".deleted") || is_weights(e->name, ".part.deleted") || temporary_name(e->name);
    if (!e->is_dir && ours && hp_snprintf(path, sizeof path, "%s/%s", l->path, e->name)) l->removed += hp_remove(path);
    return true;
}

// Whether an image or video AI on the disk still is the one that this version works with. Every chat pack is.
static bool is_current(const pack *p) {
    pack *now = pack_from_media(p->repo, p->name);
    bool same = !now || now->n == p->n;
    for (size_t i = 0; now && same && i < p->n; i++) {
        same = !strcmp(now->files[i].name, p->files[i].name) && !strcmp(now->files[i].sha256, p->files[i].sha256);
    }
    pack_free(now);
    return same;
}

static void open_pack(hp_hf *h, const char *repo, const char *name) {
    char path[PATH_CAP];
    leftovers l = {0};
    pack *p = pack_read(h, repo, name, INSTALLED);
    bool installed = p != NULL;
    if (!p) p = pack_read(h, repo, name, UNFINISHED);
    hp_snprintf(l.path, sizeof l.path, "%s/%s/%s", h->dir, repo, name);
    hp_list_dir(l.path, clean_leftovers, &l);
    if (!p) {
        // the rest of a deleted pack: its folders, as far as they are empty
        for (int i = 0; l.removed && i < 3 && hp_remove(l.path); i++) *strrchr(l.path, '/') = 0;
        return;
    }
    int64_t done = measure(h, p);
    bool current = !p->n || is_current(p);
    if (installed && current && complete(p)) {
        pack_path(h, p, UNFINISHED, "", path);
        if (hp_exists(path)) hp_remove(path);
        if (is_lora_name(p->name)) {
            bool is;
            pack_path(h, p, p->files[0].name, "", path);
            inspect_lora(h, NULL, path, &p->files[0], &p->fits, &is);     // another version of this program may know other AIs
        }
        add_installed(h, p);
        return;
    }
    if (installed) hp_log(HP_LOG_WARN, "%s:%s has missing, incomplete or outdated files. Start its download to repair it", repo, name);
    job *j = add_job(h, p, ST_PAUSED);
    j->done = done;
    j->relist = !current;
}

static bool scan_entry(const hp_dirent *e, void *ud) {
    const scan *s = ud;
    scan sub = {.h = s->h, .depth = s->depth + 1};
    if (!e->is_dir || !safe_name(e->name, strlen(e->name))) return true;
    if (s->depth == 2) {
        open_pack(s->h, s->rel, e->name);
        return true;
    }
    char path[PATH_CAP];
    hp_snprintf(sub.rel, sizeof sub.rel, "%s%s%s", s->rel, *s->rel ? "/" : "", e->name);
    hp_snprintf(path, sizeof path, "%s/%s", s->h->dir, sub.rel);
    hp_list_dir(path, scan_entry, &sub);
    return true;
}

static char *read_token(void) {
    const char *t = getenv("HF_TOKEN");
    if (!t) return NULL;
    while (isspace((unsigned char)*t)) t++;
    size_t n = strlen(t);
    while (n && isspace((unsigned char)t[n - 1])) n--;
    for (size_t i = 0; i < n; i++) {
        if (t[i] > ' ' && t[i] < 0x7F) continue;
        hp_log(HP_LOG_WARN, "HF_TOKEN contains characters that cannot be part of an access token and is ignored");
        return NULL;
    }
    return n ? hp_strndup(t, n) : NULL;
}

hp_hf *hp_hf_open(const char *models_dir, hp_err *e) {
    hp_hf *h = hp_alloc(sizeof *h);
    if (!*models_dir || !hp_mkdirs(models_dir)) {
        hp_fail(e, "models_dir", "The models folder %s could not be created.", models_dir);
        free(h);
        return NULL;
    }
    if (!hp_abspath(models_dir, h->dir, sizeof h->dir)) {
        hp_fail(e, "models_dir", "The path of the models folder %s is too long.", models_dir);
        free(h);
        return NULL;
    }
    h->token = read_token();
    hp_mutex_init(&h->lock);
    hp_cond_init(&h->cond);
    scan top = {.h = h};
    hp_list_dir(h->dir, scan_entry, &top);
    h->runner = hp_thread_start(runner, h);
    if (!h->runner) {
        hp_fail(e, "no_thread", "The download thread could not be started.");
        hp_hf_close(h);
        return NULL;
    }
    return h;
}

void hp_hf_stop(hp_hf *h) {
    hp_lock(&h->lock);
    hp_atomic_set(&h->closing, 1);
    if (h->active) {
        h->active->stop = true;
        hp_atomic_set(&h->active->halt, 1);
    }
    hp_cond_broadcast(&h->cond);
    hp_unlock(&h->lock);
}

void hp_hf_close(hp_hf *h) {
    if (!h) return;
    hp_hf_stop(h);
    hp_lock(&h->lock);
    while (h->calls) hp_cond_wait(&h->cond, &h->lock);
    hp_unlock(&h->lock);
    if (h->runner) hp_thread_join(h->runner);
    while (h->jobs) remove_job(h, h->jobs);
    while (h->installed) {
        pack *p = h->installed;
        h->installed = p->next;
        pack_free(p);
    }
    hp_cond_free(&h->cond);
    hp_mutex_free(&h->lock);
    free(h->token);
    free(h);
}

// What still has to be fetched of a pack: not what a job has, and not what another pack can share. h->lock is held
static int64_t still_missing(hp_hf *h, const pack *p) {
    const job *j = find_job(h, p->repo, p->name);
    int64_t missing = 0;
    for (size_t i = 0; i < p->n; i++) {
        const pfile *f = &p->files[i];
        const pack *owner;
        int64_t left = find_twin(h, f, &owner) ? 0 : f->size;
        for (size_t k = 0; j && left && k < j->p->n; k++) {
            if (!strcmp(j->p->files[k].sha256, f->sha256)) left = f->size - j->p->files[k].done;
        }
        missing += left;
    }
    return missing;
}

bool hp_hf_repo(hp_hf *h, const char *repo, hp_jw *out, hp_err *e) {
    listing l = {0};
    if (!valid_repo(repo)) {
        return hp_fail(e, "bad_repo", "A repository name looks like owner/name, for example unsloth/Qwen4-35B-A3B-GGUF.");
    }
    hp_lock(&h->lock);
    h->calls++;
    hp_unlock(&h->lock);
    bool ok = list_repo(h, repo, &h->closing, &l, e);

    hp_lock(&h->lock);
    if (ok) {
        hp_jw_obj(out);
        hp_jw_kstr(out, "repo", l.repo);
        hp_jw_kstr(out, "revision", l.revision);
        hp_jw_kstr(out, "license", l.license);
        hp_jw_kbool(out, "gated", l.gated);
        hp_jw_kstr(out, "base_models", l.bases);
        for (int lora = 0; lora < 2; lora++) {
            hp_jw_key(out, lora ? "loras" : "packs");
            hp_jw_arr(out);
            for (const pack *p = lora ? l.loras : l.packs; p; p = p->next) {
                char id[3 * MAX_NAME + 4];
                hp_snprintf(id, sizeof id, "%s:%s", p->repo, p->name);
                hp_jw_obj(out);
                hp_jw_kstr(out, "id", id);
                hp_jw_kstr(out, "pack", p->name);
                if (lora) hp_jw_kstr(out, "file", p->files[0].path);
                hp_jw_kint(out, "bytes", p->bytes);
                hp_jw_kint(out, "files", (int64_t)p->n);
                hp_jw_kint(out, "download_bytes", still_missing(h, p));
                hp_jw_kbool(out, "installed", find_installed(h, p->repo, p->name) != NULL);
                hp_jw_end(out);
            }
            hp_jw_arr_end(out);
        }
        hp_jw_kint(out, "loras_skipped", l.skipped);
        hp_jw_end(out);
    }
    h->calls--;
    hp_cond_broadcast(&h->cond);
    hp_unlock(&h->lock);
    listing_free(&l);
    return ok;
}

bool hp_hf_start(hp_hf *h, const char *id, hp_err *e) {
    char repo[2 * MAX_NAME + 2], name[2 * MAX_NAME + 2];
    if (!split_id(id, repo, name, sizeof repo, e)) return false;
    bool ok = true;
    hp_lock(&h->lock);
    job *j;
    // a pause that is still taking effect comes first
    while ((j = find_job(h, repo, name)) != NULL && h->active == j && j->stop) hp_cond_wait(&h->cond, &h->lock);
    if (find_installed(h, repo, name)) ok = hp_fail(e, "already_installed", "%s is already installed.", id);
    else if (!j) {
        // on the disk from the start, so that it is still known after a restart
        pack *p = pack_new(repo, name);
        ok = pack_write(h, p, UNFINISHED, e);
        if (ok) j = add_job(h, p, ST_PAUSED);
        else pack_free(p);
    }
    if (ok && (j->state == ST_PAUSED || j->state == ST_FAILED)) {
        j->state = ST_STARTING;
        j->err = (hp_err){0};
        j->order = ++h->orders;
        hp_cond_broadcast(&h->cond);
    }
    hp_unlock(&h->lock);
    return ok;
}

bool hp_hf_pause(hp_hf *h, const char *id, hp_err *e) {
    char repo[2 * MAX_NAME + 2], name[2 * MAX_NAME + 2];
    if (!split_id(id, repo, name, sizeof repo, e)) return false;
    hp_lock(&h->lock);
    // it may have finished in this moment, which is fine as well
    bool ok = find_job(h, repo, name) != NULL;
    if (ok) stop_job(h, repo, name, false);
    hp_unlock(&h->lock);
    return ok || hp_fail(e, "download_not_found", "There is no download of %s.", id);
}

bool hp_hf_cancel(hp_hf *h, const char *id, hp_err *e) {
    char repo[2 * MAX_NAME + 2], name[2 * MAX_NAME + 2];
    if (!split_id(id, repo, name, sizeof repo, e)) return false;
    hp_lock(&h->lock);
    job *j = stop_job(h, repo, name, true);
    names data = {0};
    bool ok = j ? wipe(h, j->p, &data, e) : hp_fail(e, "download_not_found", "There is no unfinished download of %s.", id);
    if (ok) {
        remove_job(h, j);
        hp_cond_broadcast(&h->cond);
        sweep(h, &data);
    }
    hp_unlock(&h->lock);
    return ok;
}

static bool unknown_model(const char *id, hp_err *e) {
    return hp_fail(e, "model_not_found", "%s is not installed.", id);
}

bool hp_hf_delete(hp_hf *h, const char *id, hp_err *e) {
    char repo[2 * MAX_NAME + 2], name[2 * MAX_NAME + 2];
    if (!split_id(id, repo, name, sizeof repo, e)) return false;
    hp_lock(&h->lock);
    pack *p = find_installed(h, repo, name);
    names data = {0};
    bool ok = p ? wipe(h, p, &data, e) : unknown_model(id, e);
    if (ok) {
        unlink_installed(h, p);
        pack_free(p);
        sweep(h, &data);
    }
    hp_unlock(&h->lock);
    return ok;
}

void hp_hf_downloads(hp_hf *h, hp_jw *out) {
    uint64_t now = hp_now_ms();
    hp_jw_arr(out);
    hp_lock(&h->lock);
    for (const job *j = h->jobs; j; j = j->next) {
        char id[3 * MAX_NAME + 4];
        // the rate is only renewed when data arrives
        double rate = now > j->rate_t + 5000 ? 0 : j->rate;
        hp_snprintf(id, sizeof id, "%s:%s", j->p->repo, j->p->name);
        hp_jw_obj(out);
        hp_jw_kstr(out, "id", id);
        hp_jw_kstr(out, "state", state_names[j->state]);
        hp_jw_kint(out, "bytes_done", j->done);
        hp_jw_kint(out, "bytes_total", j->p->bytes);
        hp_jw_kint(out, "bytes_per_s", (int64_t)rate);
        hp_jw_key(out, "eta_s");
        if (rate >= 1) hp_jw_int(out, (int64_t)((double)(j->p->bytes - j->done) / rate) + 1);
        else hp_jw_null(out);
        hp_jw_kstr(out, "file", j->file);
        hp_jw_key(out, "error");
        const hp_err *err = j->state == ST_FAILED ? &j->err : j->state == ST_DOWNLOADING && j->trouble.code[0] ? &j->trouble : NULL;
        if (err) {
            hp_jw_obj(out);
            hp_jw_kstr(out, "code", err->code);
            hp_jw_kstr(out, "message", err->msg);
            hp_jw_end(out);
        } else hp_jw_null(out);
        hp_jw_end(out);
    }
    hp_unlock(&h->lock);
    hp_jw_arr_end(out);
}

void hp_hf_models(hp_hf *h, hp_jw *out) {
    hp_jw_arr(out);
    hp_lock(&h->lock);
    for (const pack *p = h->installed; p; p = p->next) {
        char id[3 * MAX_NAME + 4];
        if (is_lora_name(p->name)) continue;
        hp_snprintf(id, sizeof id, "%s:%s", p->repo, p->name);
        hp_jw_obj(out);
        hp_jw_kstr(out, "id", id);
        hp_jw_kstr(out, "repo", p->repo);
        hp_jw_kstr(out, "pack", p->name);
        const hp_media *m = hp_media_find(id);
        hp_jw_kstr(out, "kind", hp_kind_names[m ? m->kind : HP_CHAT]);
        hp_jw_kstr(out, "name", m ? m->name : NULL);
        hp_jw_kint(out, "bytes", p->bytes);
        hp_jw_kint(out, "files", (int64_t)p->n);
        hp_jw_kstr(out, "license", p->license);
        hp_jw_kstr(out, "revision", p->revision);
        hp_jw_kint(out, "installed_ms", p->installed_ms);
        hp_jw_end(out);
    }
    hp_unlock(&h->lock);
    hp_jw_arr_end(out);
}

void hp_hf_loras(hp_hf *h, hp_jw *out) {
    hp_jw_arr(out);
    hp_lock(&h->lock);
    for (const pack *p = h->installed; p; p = p->next) {
        char id[3 * MAX_NAME + 4];
        if (!is_lora_name(p->name)) continue;
        hp_snprintf(id, sizeof id, "%s:%s", p->repo, p->name);
        const char *path = p->files[0].path, *slash = strrchr(path, '/'), *file = slash ? slash + 1 : path;
        hp_jw_obj(out);
        hp_jw_kstr(out, "id", id);
        hp_jw_kstr(out, "repo", p->repo);
        hp_jw_key(out, "name");
        hp_jw_strn(out, file, strlen(file) - strlen(".safetensors"));
        hp_jw_kstr(out, "trigger", p->trigger);
        hp_jw_key(out, "fits");
        hp_jw_arr(out);
        for (size_t i = 0; i < hp_media_count && i < 32; i++) if (p->fits >> i & 1) hp_jw_str(out, hp_media_list[i].id);
        hp_jw_arr_end(out);
        hp_jw_kint(out, "bytes", p->bytes);
        hp_jw_kstr(out, "license", p->license);
        hp_jw_kstr(out, "revision", p->revision);
        hp_jw_kint(out, "installed_ms", p->installed_ms);
        hp_jw_end(out);
    }
    hp_unlock(&h->lock);
    hp_jw_arr_end(out);
}

bool hp_hf_lora_path(hp_hf *h, const char *id, const hp_media *ai, char *file, size_t cap, hp_err *e) {
    char repo[2 * MAX_NAME + 2], name[2 * MAX_NAME + 2], path[PATH_CAP];
    if (!split_id(id, repo, name, sizeof repo, e)) return false;
    hp_lock(&h->lock);
    const pack *p = find_installed(h, repo, name);
    bool ok = p && is_lora_name(p->name), fits = false;
    for (size_t i = 0; ok && i < hp_media_count && i < 32; i++) fits = fits || (&hp_media_list[i] == ai && p->fits >> i & 1);
    if (!ok) hp_fail(e, "model_not_found", "The LoRA %s is not installed.", id);
    else if (!fits) ok = hp_fail(e, "bad_request", "The LoRA %s does not fit %s.", id, ai->name);
    else {
        pack_path(h, p, p->files[0].name, "", path);
        ok = hp_file_size(path) == p->files[0].size ? hp_strcpy(file, cap, path) || hp_fail(e, "path_too_long", "The path of %s is too long.", id) :
             hp_fail(e, "model_damaged", "The file of the LoRA %s is missing or damaged. Delete it and download it again.", id);
    }
    hp_unlock(&h->lock);
    return ok;
}

bool hp_hf_find(hp_hf *h, const char *want, hp_kind kind, char *id, size_t cap) {
    char repo[2 * MAX_NAME + 2], name[2 * MAX_NAME + 2];
    if (*want && !split_id(want, repo, name, sizeof repo, NULL)) return false;
    hp_lock(&h->lock);
    const pack *p = *want ? find_installed(h, repo, name) : h->installed;
    while (p && !*want) {
        const hp_media *m = find_media(p->repo, p->name);
        if ((m ? m->kind : HP_CHAT) == kind && !is_lora_name(p->name)) break;
        p = p->next;
    }
    if (p && is_lora_name(p->name)) p = NULL;        // nothing that can be loaded by itself
    bool ok = p && hp_snprintf(id, cap, "%s:%s", p->repo, p->name);
    hp_unlock(&h->lock);
    return ok;
}

bool hp_hf_model_path(hp_hf *h, const char *id, char *file, size_t cap, hp_err *e) {
    char repo[2 * MAX_NAME + 2], name[2 * MAX_NAME + 2], path[PATH_CAP];
    if (!split_id(id, repo, name, sizeof repo, e)) return false;
    hp_lock(&h->lock);
    pack *p = find_installed(h, repo, name);
    bool ok = p && !is_lora_name(p->name);
    if (!ok) unknown_model(id, e);
    else {
        int64_t done = measure(h, p);
        if (!complete(p)) {
            unlink_installed(h, p);
            add_job(h, p, ST_PAUSED)->done = done;
            ok = hp_fail(e, "model_damaged", "Files of %s are missing or have the wrong size. Start its download again to repair it.", id);
        } else {
            // the worker finds the files of an image or video AI by their names
            pack_path(h, p, find_media(p->repo, p->name) ? NULL : p->files[0].name, "", path);
            ok = hp_strcpy(file, cap, path) || hp_fail(e, "path_too_long", "The path of %s is too long.", id);
        }
    }
    hp_unlock(&h->lock);
    return ok;
}

void hp_hf_media(hp_hf *h, hp_jw *out) {
    hp_jw_arr(out);
    hp_lock(&h->lock);
    for (size_t i = 0; i < hp_media_count; i++) {
        const hp_media *m = &hp_media_list[i];
        char repo[2 * MAX_NAME + 2], name[2 * MAX_NAME + 2];
        if (!split_id(m->id, repo, name, sizeof repo, NULL)) continue;
        pack *p = pack_from_media(repo, name);
        hp_jw_obj(out);
        hp_jw_kstr(out, "id", m->id);
        hp_jw_kstr(out, "kind", hp_kind_names[m->kind]);
        hp_jw_kstr(out, "name", m->name);
        hp_jw_kstr(out, "about", m->about);
        hp_jw_kstr(out, "license", m->license);
        hp_jw_kstr(out, "license_url", m->license_url);
        hp_jw_kstr(out, "terms", m->terms);
        hp_jw_kint(out, "bytes", p->bytes);
        hp_jw_kint(out, "download_bytes", still_missing(h, p));
        hp_jw_kbool(out, "installed", find_installed(h, repo, name) != NULL);
        hp_jw_key(out, "sizes");
        hp_jw_arr(out);
        for (int k = 0; k < HP_MEDIA_SIZES && m->sizes[k].w; k++) {
            char size[32];
            hp_snprintf(size, sizeof size, "%dx%d", m->sizes[k].w, m->sizes[k].h);
            hp_jw_str(out, size);
        }
        hp_jw_arr_end(out);
        hp_jw_kint(out, "max_seconds", m->max_seconds);
        hp_jw_kbool(out, "edits", m->edits);
        hp_jw_kbool(out, "takes_loras", m->width > 0);
        hp_jw_end(out);
        pack_free(p);
    }
    hp_unlock(&h->lock);
    hp_jw_arr_end(out);
}
