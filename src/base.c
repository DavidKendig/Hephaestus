#include "base.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// ---- memory ---------------------------------------------------------------

static void out_of_memory(size_t n) {
    fprintf(stderr, "hephaestus: out of memory (%zu bytes)\n", n);
    exit(70);
}

void *hp_alloc(size_t n) {
    void *p = calloc(1, n ? n : 1);
    if (!p) out_of_memory(n);
    return p;
}

void *hp_realloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) out_of_memory(n);
    return q;
}

char *hp_strndup(const char *s, size_t n) {
    char *p = hp_alloc(n + 1);
    if (n) memcpy(p, s, n);
    return p;
}

char *hp_strdup(const char *s) {
    return hp_strndup(s ? s : "", s ? strlen(s) : 0);
}

// ---- growable byte string -------------------------------------------------

void hp_buf_free(hp_buf *b) {
    free(b->p);
    b->p = NULL;
    b->n = b->cap = 0;
}

void hp_buf_clear(hp_buf *b) {
    b->n = 0;
    if (b->p) b->p[0] = 0;
}

void hp_buf_reserve(hp_buf *b, size_t extra) {
    if (extra > SIZE_MAX / 2 - b->n) out_of_memory(extra);
    size_t need = b->n + extra + 1;
    if (need <= b->cap) return;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < need) cap *= 2;
    b->p = hp_realloc(b->p, cap);
    b->cap = cap;
    b->p[b->n] = 0;
}

void hp_buf_add(hp_buf *b, const void *data, size_t n) {
    hp_buf_reserve(b, n);
    if (n) memcpy(b->p + b->n, data, n);
    b->n += n;
    b->p[b->n] = 0;
}

void hp_buf_str(hp_buf *b, const char *s) {
    if (s) hp_buf_add(b, s, strlen(s));
}

void hp_buf_ch(hp_buf *b, char c) {
    hp_buf_add(b, &c, 1);
}

void hp_buf_vfmt(hp_buf *b, const char *fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (n < 0) return;
    hp_buf_reserve(b, (size_t)n);
    vsnprintf(b->p + b->n, (size_t)n + 1, fmt, ap);
    b->n += (size_t)n;
}

void hp_buf_fmt(hp_buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    hp_buf_vfmt(b, fmt, ap);
    va_end(ap);
}

const char *hp_buf_cstr(const hp_buf *b) {
    return b->p ? b->p : "";
}

// ---- strings --------------------------------------------------------------

bool hp_strcpy(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (!cap) return false;
    if (n >= cap) {
        n = hp_utf8_complete(src, cap - 1);
        memcpy(dst, src, n);
        dst[n] = 0;
        return false;
    }
    memcpy(dst, src, n + 1);
    return true;
}

bool hp_snprintf(char *dst, size_t cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(dst, cap, fmt, ap);
    va_end(ap);
    return n >= 0 && (size_t)n < cap;
}

bool hp_starts(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

bool hp_ends(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && memcmp(s + a - b, suffix, b) == 0;
}

bool hp_ieq(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
    }
    return *a == *b;
}

// Length of the valid UTF-8 sequence at s, 0 if it is invalid,
// -1 if s[0..n) ends inside a sequence that could still become valid.
static int utf8_seq(const unsigned char *s, size_t n) {
    unsigned char c = s[0];
    if (c < 0x80) return 1;
    int len;
    unsigned lo = 0x80, hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) len = 2;
    else if (c >= 0xE0 && c <= 0xEF) {
        len = 3;
        if (c == 0xE0) lo = 0xA0;
        if (c == 0xED) hi = 0x9F;      // no surrogates
    } else if (c >= 0xF0 && c <= 0xF4) {
        len = 4;
        if (c == 0xF0) lo = 0x90;
        if (c == 0xF4) hi = 0x8F;      // up to U+10FFFF
    } else return 0;
    for (int i = 1; i < len; i++) {
        if ((size_t)i >= n) return -1;
        if (s[i] < lo || s[i] > hi) return 0;
        lo = 0x80;
        hi = 0xBF;
    }
    return len;
}

size_t hp_utf8_complete(const char *s, size_t n) {
    size_t start = n > 3 ? n - 3 : 0;
    for (size_t i = start; i < n; i++) {
        if (utf8_seq((const unsigned char *)s + i, n - i) == -1) return i;
    }
    return n;
}

bool hp_utf8_valid(const char *s, size_t n) {
    for (size_t i = 0; i < n;) {
        int k = utf8_seq((const unsigned char *)s + i, n - i);
        if (k <= 0) return false;
        i += (size_t)k;
    }
    return true;
}

// ---- errors and logging ---------------------------------------------------

bool hp_fail(hp_err *e, const char *code, const char *fmt, ...) {
    if (e) {
        va_list ap;
        hp_strcpy(e->code, sizeof e->code, code);
        va_start(ap, fmt);
        vsnprintf(e->msg, sizeof e->msg, fmt, ap);
        va_end(ap);
        e->msg[hp_utf8_complete(e->msg, strlen(e->msg))] = 0;
    }
    return false;
}

static int log_min = HP_LOG_INFO;

void hp_log_level(int min_level) {
    log_min = min_level;
}

void hp_log(int level, const char *fmt, ...) {
    static const char *const names[] = {"debug", "info", "warn", "error"};
    if (level < log_min) return;
    hp_buf b = {0};
    char stamp[32] = "";
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    strftime(stamp, sizeof stamp, "%H:%M:%S", &tm);
    hp_buf_fmt(&b, "%s %-5s ", stamp, names[level < 0 ? 0 : level > 3 ? 3 : level]);
    va_list ap;
    va_start(ap, fmt);
    hp_buf_vfmt(&b, fmt, ap);
    va_end(ap);
    while (b.n && (b.p[b.n - 1] == '\n' || b.p[b.n - 1] == '\r')) b.p[--b.n] = 0;
    hp_buf_ch(&b, '\n');
    fwrite(b.p, 1, b.n, stderr);   // one call, so lines from threads do not interleave
    fflush(stderr);
    hp_buf_free(&b);
}

// ---- JSON reading ---------------------------------------------------------

// All nodes and strings live in a chain of blocks owned by the root node.
typedef struct jblock {
    struct jblock *next;
    size_t used, cap;
    // data follows
} jblock;

typedef struct {
    hp_json root;       // first member: hp_json_free casts back
    jblock *blocks;
} jdoc;

typedef struct {
    const char *s, *end, *start;
    jdoc *doc;
    hp_err *err;
    hp_buf tmp;
} jparse;

static void *jalloc(jdoc *d, size_t n) {
    n = (n + 15) & ~(size_t)15;
    jblock *b = d->blocks;
    if (!b || b->cap - b->used < n) {
        size_t cap = n > 8192 ? n : 8192;
        size_t head = (sizeof(jblock) + 15) & ~(size_t)15;
        b = hp_alloc(head + cap);
        b->next = d->blocks;
        b->cap = cap;
        d->blocks = b;
    }
    void *p = (char *)b + ((sizeof(jblock) + 15) & ~(size_t)15) + b->used;
    b->used += n;
    return p;
}

static bool jerr(jparse *j, const char *what) {
    return hp_fail(j->err, "bad_json", "Invalid JSON at byte %zu: %s", (size_t)(j->s - j->start), what);
}

static void jspace(jparse *j) {
    while (j->s < j->end && (*j->s == ' ' || *j->s == '\t' || *j->s == '\n' || *j->s == '\r')) j->s++;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool jhex4(jparse *j, unsigned *out) {
    unsigned v = 0;
    if (j->end - j->s < 4) return jerr(j, "incomplete \\u escape");
    for (int i = 0; i < 4; i++) {
        int h = hexval(*j->s++);
        if (h < 0) return jerr(j, "bad \\u escape");
        v = v * 16 + (unsigned)h;
    }
    *out = v;
    return true;
}

static void put_utf8(hp_buf *b, unsigned c) {
    char u[4];
    if (c < 0x80) {
        u[0] = (char)c;
        hp_buf_add(b, u, 1);
    } else if (c < 0x800) {
        u[0] = (char)(0xC0 | c >> 6);
        u[1] = (char)(0x80 | (c & 63));
        hp_buf_add(b, u, 2);
    } else if (c < 0x10000) {
        u[0] = (char)(0xE0 | c >> 12);
        u[1] = (char)(0x80 | (c >> 6 & 63));
        u[2] = (char)(0x80 | (c & 63));
        hp_buf_add(b, u, 3);
    } else {
        u[0] = (char)(0xF0 | c >> 18);
        u[1] = (char)(0x80 | (c >> 12 & 63));
        u[2] = (char)(0x80 | (c >> 6 & 63));
        u[3] = (char)(0x80 | (c & 63));
        hp_buf_add(b, u, 4);
    }
}

static bool jstring(jparse *j, const char **out, size_t *len) {
    hp_buf *b = &j->tmp;
    hp_buf_clear(b);
    j->s++; // opening quote
    for (;;) {
        const char *run = j->s;
        while (j->s < j->end && *j->s != '"' && *j->s != '\\' && (unsigned char)*j->s >= 0x20) j->s++;
        hp_buf_add(b, run, (size_t)(j->s - run));
        if (j->s >= j->end) return jerr(j, "unterminated string");
        char c = *j->s;
        if (c == '"') {
            j->s++;
            break;
        }
        if (c != '\\') return jerr(j, "control character in string");
        j->s++;
        if (j->s >= j->end) return jerr(j, "unterminated string");
        c = *j->s++;
        switch (c) {
        case '"': case '\\': case '/': hp_buf_ch(b, c); break;
        case 'b': hp_buf_ch(b, '\b'); break;
        case 'f': hp_buf_ch(b, '\f'); break;
        case 'n': hp_buf_ch(b, '\n'); break;
        case 'r': hp_buf_ch(b, '\r'); break;
        case 't': hp_buf_ch(b, '\t'); break;
        case 'u': {
            unsigned u, lo;
            if (!jhex4(j, &u)) return false;
            if (u >= 0xD800 && u <= 0xDBFF) {
                if (j->end - j->s >= 6 && j->s[0] == '\\' && j->s[1] == 'u') {
                    const char *save = j->s;
                    j->s += 2;
                    if (!jhex4(j, &lo)) return false;
                    if (lo >= 0xDC00 && lo <= 0xDFFF) u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                    else {
                        j->s = save;
                        u = 0xFFFD;
                    }
                } else u = 0xFFFD;
            } else if (u >= 0xDC00 && u <= 0xDFFF) u = 0xFFFD;
            put_utf8(b, u);
            break;
        }
        default: return jerr(j, "unknown escape");
        }
    }
    if (!hp_utf8_valid(hp_buf_cstr(b), b->n)) return jerr(j, "string is not valid UTF-8");
    char *p = jalloc(j->doc, b->n + 1);
    if (b->n) memcpy(p, b->p, b->n);
    p[b->n] = 0;
    *out = p;
    *len = b->n;
    return true;
}

static bool jnumber(jparse *j, hp_json *v) {
    const char *s = j->s;
    if (s < j->end && *s == '-') s++;
    if (s >= j->end || !isdigit((unsigned char)*s)) return jerr(j, "unexpected character");
    if (*s == '0') s++;
    else while (s < j->end && isdigit((unsigned char)*s)) s++;
    if (s < j->end && *s == '.') {
        s++;
        if (s >= j->end || !isdigit((unsigned char)*s)) return jerr(j, "bad number");
        while (s < j->end && isdigit((unsigned char)*s)) s++;
    }
    if (s < j->end && (*s == 'e' || *s == 'E')) {
        s++;
        if (s < j->end && (*s == '+' || *s == '-')) s++;
        if (s >= j->end || !isdigit((unsigned char)*s)) return jerr(j, "bad number");
        while (s < j->end && isdigit((unsigned char)*s)) s++;
    }
    char num[64];
    size_t n = (size_t)(s - j->s);
    if (n >= sizeof num) return jerr(j, "number is too long");
    memcpy(num, j->s, n);
    num[n] = 0;
    v->type = HP_JNUM;
    v->num = strtod(num, NULL);
    j->s = s;
    return true;
}

static bool jword(jparse *j, const char *word) {
    size_t n = strlen(word);
    if ((size_t)(j->end - j->s) < n || memcmp(j->s, word, n) != 0) return jerr(j, "unexpected character");
    j->s += n;
    return true;
}

static bool jvalue(jparse *j, hp_json *v, int depth) {
    if (depth > 64) return jerr(j, "nested too deeply");
    jspace(j);
    if (j->s >= j->end) return jerr(j, "unexpected end");
    switch (*j->s) {
    case '"':
        v->type = HP_JSTR;
        return jstring(j, &v->str, &v->len);
    case 't':
        v->type = HP_JBOOL;
        v->b = true;
        return jword(j, "true");
    case 'f':
        v->type = HP_JBOOL;
        return jword(j, "false");
    case 'n':
        v->type = HP_JNULL;
        return jword(j, "null");
    case '[':
    case '{': {
        bool obj = *j->s == '{';
        char close = obj ? '}' : ']';
        v->type = obj ? HP_JOBJ : HP_JARR;
        hp_json **tail = &v->child;
        j->s++;
        jspace(j);
        if (j->s < j->end && *j->s == close) {
            j->s++;
            return true;
        }
        for (;;) {
            hp_json *c = jalloc(j->doc, sizeof *c);
            memset(c, 0, sizeof *c);
            if (obj) {
                size_t klen;
                jspace(j);
                if (j->s >= j->end || *j->s != '"') return jerr(j, "expected a member name");
                if (!jstring(j, &c->key, &klen)) return false;
                jspace(j);
                if (j->s >= j->end || *j->s != ':') return jerr(j, "expected ':'");
                j->s++;
            }
            if (!jvalue(j, c, depth + 1)) return false;
            *tail = c;
            tail = &c->next;
            v->len++;
            jspace(j);
            if (j->s >= j->end) return jerr(j, "unexpected end");
            if (*j->s == ',') {
                j->s++;
                continue;
            }
            if (*j->s == close) {
                j->s++;
                return true;
            }
            return jerr(j, "expected ',' or a closing bracket");
        }
    }
    default:
        return jnumber(j, v);
    }
}

hp_json *hp_json_parse(const char *text, size_t n, hp_err *e) {
    jdoc *d = hp_alloc(sizeof *d);
    jparse j = {.s = text, .end = text + n, .start = text, .doc = d, .err = e};
    bool ok = jvalue(&j, &d->root, 0);
    if (ok) {
        jspace(&j);
        if (j.s != j.end) ok = jerr(&j, "text after the value");
    }
    hp_buf_free(&j.tmp);
    if (!ok) {
        hp_json_free(&d->root);
        return NULL;
    }
    return &d->root;
}

void hp_json_free(hp_json *root) {
    if (!root) return;
    jdoc *d = (jdoc *)root;
    for (jblock *b = d->blocks, *next; b; b = next) {
        next = b->next;
        free(b);
    }
    free(d);
}

const hp_json *hp_jget(const hp_json *obj, const char *key) {
    if (!obj || obj->type != HP_JOBJ) return NULL;
    HP_JEACH(c, obj) {
        if (strcmp(c->key, key) == 0) return c;
    }
    return NULL;
}

const char *hp_jstr(const hp_json *obj, const char *key, const char *def) {
    const hp_json *v = hp_jget(obj, key);
    return v && v->type == HP_JSTR ? v->str : def;
}

double hp_jnum(const hp_json *obj, const char *key, double def) {
    const hp_json *v = hp_jget(obj, key);
    return v && v->type == HP_JNUM && isfinite(v->num) ? v->num : def;
}

int64_t hp_jint(const hp_json *obj, const char *key, int64_t def) {
    const hp_json *v = hp_jget(obj, key);
    if (!v || v->type != HP_JNUM || isnan(v->num)) return def;
    if (v->num >= 9007199254740992.0) return INT64_C(9007199254740992);
    if (v->num <= -9007199254740992.0) return -INT64_C(9007199254740992);
    return (int64_t)v->num;
}

bool hp_jbool(const hp_json *obj, const char *key, bool def) {
    const hp_json *v = hp_jget(obj, key);
    return v && v->type == HP_JBOOL ? v->b : def;
}

// ---- JSON writing ---------------------------------------------------------

hp_jw hp_jw_to(hp_buf *out) {
    hp_jw w = {out, false};
    return w;
}

static void jw_sep(hp_jw *w) {
    if (w->comma) hp_buf_ch(w->out, ',');
    w->comma = true;
}

static void jw_quoted(hp_buf *o, const char *s, size_t n) {
    static const char hex[] = "0123456789abcdef";
    hp_buf_ch(o, '"');
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x80) {
            int k = utf8_seq((const unsigned char *)s + i, n - i);
            if (k > 0) {
                hp_buf_add(o, s + i, (size_t)k);
                i += (size_t)k;
            } else {
                hp_buf_str(o, "\xEF\xBF\xBD");
                i++;
            }
            continue;
        }
        i++;
        switch (c) {
        case '"': hp_buf_str(o, "\\\""); break;
        case '\\': hp_buf_str(o, "\\\\"); break;
        case '\n': hp_buf_str(o, "\\n"); break;
        case '\r': hp_buf_str(o, "\\r"); break;
        case '\t': hp_buf_str(o, "\\t"); break;
        default:
            if (c < 0x20 || c == 0x7F) {
                char u[7] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15], 0};
                hp_buf_str(o, u);
            } else hp_buf_ch(o, (char)c);
        }
    }
    hp_buf_ch(o, '"');
}

void hp_jw_obj(hp_jw *w) {
    jw_sep(w);
    hp_buf_ch(w->out, '{');
    w->comma = false;
}

void hp_jw_end(hp_jw *w) {
    hp_buf_ch(w->out, '}');
    w->comma = true;
}

void hp_jw_arr(hp_jw *w) {
    jw_sep(w);
    hp_buf_ch(w->out, '[');
    w->comma = false;
}

void hp_jw_arr_end(hp_jw *w) {
    hp_buf_ch(w->out, ']');
    w->comma = true;
}

void hp_jw_key(hp_jw *w, const char *key) {
    jw_sep(w);
    jw_quoted(w->out, key, strlen(key));
    hp_buf_ch(w->out, ':');
    w->comma = false;
}

void hp_jw_strn(hp_jw *w, const char *s, size_t n) {
    jw_sep(w);
    jw_quoted(w->out, s, n);
}

void hp_jw_str(hp_jw *w, const char *s) {
    if (!s) hp_jw_null(w);
    else hp_jw_strn(w, s, strlen(s));
}

void hp_jw_int(hp_jw *w, int64_t v) {
    jw_sep(w);
    hp_buf_fmt(w->out, "%lld", (long long)v);
}

void hp_jw_num(hp_jw *w, double v) {
    if (!isfinite(v)) {
        hp_jw_null(w);
        return;
    }
    jw_sep(w);
    char t[40];
    if (v == floor(v) && fabs(v) < 9007199254740992.0) snprintf(t, sizeof t, "%.0f", v);
    else {
        snprintf(t, sizeof t, "%.10g", v);
        if (strtod(t, NULL) != v) snprintf(t, sizeof t, "%.17g", v);
    }
    hp_buf_str(w->out, t);
}

void hp_jw_bool(hp_jw *w, bool v) {
    jw_sep(w);
    hp_buf_str(w->out, v ? "true" : "false");
}

void hp_jw_null(hp_jw *w) {
    jw_sep(w);
    hp_buf_str(w->out, "null");
}

void hp_jw_value(hp_jw *w, const hp_json *v) {
    if (!v) {
        hp_jw_null(w);
        return;
    }
    switch (v->type) {
    case HP_JNULL: hp_jw_null(w); break;
    case HP_JBOOL: hp_jw_bool(w, v->b); break;
    case HP_JNUM: hp_jw_num(w, v->num); break;
    case HP_JSTR: hp_jw_strn(w, v->str, v->len); break;
    case HP_JARR:
        hp_jw_arr(w);
        HP_JEACH(c, v) hp_jw_value(w, c);
        hp_jw_arr_end(w);
        break;
    case HP_JOBJ:
        hp_jw_obj(w);
        HP_JEACH(c, v) {
            hp_jw_key(w, c->key);
            hp_jw_value(w, c);
        }
        hp_jw_end(w);
        break;
    }
}

void hp_jw_kstr(hp_jw *w, const char *key, const char *s) { hp_jw_key(w, key); hp_jw_str(w, s); }
void hp_jw_kint(hp_jw *w, const char *key, int64_t v)     { hp_jw_key(w, key); hp_jw_int(w, v); }
void hp_jw_knum(hp_jw *w, const char *key, double v)      { hp_jw_key(w, key); hp_jw_num(w, v); }
void hp_jw_kbool(hp_jw *w, const char *key, bool v)       { hp_jw_key(w, key); hp_jw_bool(w, v); }

// ---- Base64 ----------------------------------------------------------------

void hp_base64_add(hp_buf *o, const void *data, size_t n) {
    static const char c[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const uint8_t *s = data;
    hp_buf_reserve(o, (n + 2) / 3 * 4);
    char *d = o->p + o->n;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)s[i] << 16 | (i + 1 < n ? (uint32_t)s[i + 1] << 8 : 0) | (i + 2 < n ? s[i + 2] : 0);
        *d++ = c[v >> 18];
        *d++ = c[v >> 12 & 63];
        *d++ = i + 1 < n ? c[v >> 6 & 63] : '=';
        *d++ = i + 2 < n ? c[v & 63] : '=';
    }
    o->n = (size_t)(d - o->p);
    *d = 0;
}

static int base64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    return c == '+' ? 62 : c == '/' ? 63 : -1;
}

bool hp_base64_decode(const char *s, size_t n, hp_buf *o) {
    if (!n || n % 4) return false;
    size_t pad = s[n - 1] != '=' ? 0 : s[n - 2] != '=' ? 1 : 2;
    hp_buf_reserve(o, n / 4 * 3);
    uint8_t *d = (uint8_t *)o->p + o->n;
    for (size_t i = 0; i < n; i += 4) {
        uint32_t v = 0;
        for (size_t k = 0; k < 4; k++) {
            int x = i + k >= n - pad ? 0 : base64_value(s[i + k]);
            if (x < 0) return false;
            v = v << 6 | (uint32_t)x;
        }
        *d++ = (uint8_t)(v >> 16);
        *d++ = (uint8_t)(v >> 8);
        *d++ = (uint8_t)v;
    }
    o->n += n / 4 * 3 - pad;
    o->p[o->n] = 0;
    return true;
}
