// base.h - growable strings, logging, JSON and SHA-256. No platform code here.
#ifndef HP_BASE_H
#define HP_BASE_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HP_VERSION "0.1.0"

#if defined(__GNUC__) || defined(__clang__)
#define HP_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define HP_PRINTF(a, b)
#endif

#define HP_COUNT(a) (sizeof(a) / sizeof((a)[0]))

// ---- memory ---------------------------------------------------------------
// These never return NULL: an allocation failure ends the process with a message.
void *hp_alloc(size_t n);               // zeroed
void *hp_realloc(void *p, size_t n);
char *hp_strdup(const char *s);         // NULL becomes ""
char *hp_strndup(const char *s, size_t n);

// ---- growable byte string -------------------------------------------------
// Always NUL-terminated once anything was appended. Zero-initialise to start.
typedef struct hp_buf {
    char  *p;
    size_t n;
    size_t cap;
} hp_buf;

void hp_buf_free(hp_buf *b);
void hp_buf_clear(hp_buf *b);                       // keeps the allocation
void hp_buf_reserve(hp_buf *b, size_t extra);
void hp_buf_add(hp_buf *b, const void *data, size_t n);
void hp_buf_str(hp_buf *b, const char *s);
void hp_buf_ch(hp_buf *b, char c);
void hp_buf_fmt(hp_buf *b, const char *fmt, ...) HP_PRINTF(2, 3);
void hp_buf_vfmt(hp_buf *b, const char *fmt, va_list ap);
const char *hp_buf_cstr(const hp_buf *b);           // "" when empty

// ---- strings --------------------------------------------------------------
// Copies with truncation, always terminates. Returns false if it was truncated.
bool hp_strcpy(char *dst, size_t cap, const char *src);
bool hp_snprintf(char *dst, size_t cap, const char *fmt, ...) HP_PRINTF(3, 4); // false if truncated
bool hp_starts(const char *s, const char *prefix);
bool hp_ends(const char *s, const char *suffix);
bool hp_ieq(const char *a, const char *b);          // ASCII case-insensitive equality
// Length of the longest prefix of s[0..n) that does not end inside a UTF-8 sequence.
size_t hp_utf8_complete(const char *s, size_t n);
bool   hp_utf8_valid(const char *s, size_t n);

// ---- errors ---------------------------------------------------------------
// Functions that can fail take an hp_err* (may be NULL). code is a stable,
// machine-readable word; msg is a sentence an administrator can act on.
typedef struct hp_err {
    char code[40];
    char msg[512];
} hp_err;

bool hp_fail(hp_err *e, const char *code, const char *fmt, ...) HP_PRINTF(3, 4); // always returns false

// ---- logging --------------------------------------------------------------
enum { HP_LOG_DEBUG, HP_LOG_INFO, HP_LOG_WARN, HP_LOG_ERROR };
void hp_log_level(int min_level);
void hp_log(int level, const char *fmt, ...) HP_PRINTF(2, 3); // one line to stderr, thread-safe

// ---- JSON reading ---------------------------------------------------------
typedef enum { HP_JNULL, HP_JBOOL, HP_JNUM, HP_JSTR, HP_JARR, HP_JOBJ } hp_jtype;

typedef struct hp_json {
    hp_jtype        type;
    bool            b;
    double          num;
    const char     *str;      // UTF-8, NUL-terminated. May contain NUL bytes: see len
    size_t          len;      // string length in bytes, or number of children
    const char     *key;      // set on members of an object
    struct hp_json *child;    // first element
    struct hp_json *next;     // next sibling
} hp_json;

// Parses one complete JSON value (max depth 64). Free the root with hp_json_free.
hp_json       *hp_json_parse(const char *text, size_t n, hp_err *e);
void           hp_json_free(hp_json *root);
const hp_json *hp_jget(const hp_json *obj, const char *key);                 // NULL if absent or obj is not an object
const char    *hp_jstr(const hp_json *obj, const char *key, const char *def);// def unless the member is a string
double         hp_jnum(const hp_json *obj, const char *key, double def);
int64_t        hp_jint(const hp_json *obj, const char *key, int64_t def);    // clamps, def for NaN
bool           hp_jbool(const hp_json *obj, const char *key, bool def);
#define HP_JEACH(it, parent) \
    for (const hp_json *it = (parent) ? (parent)->child : NULL; it; it = it->next)

// ---- JSON writing ---------------------------------------------------------
// Commas are inserted automatically. Invalid UTF-8 is replaced with U+FFFD.
// The output never contains a raw newline, so one value is always one line.
typedef struct hp_jw {
    hp_buf *out;
    bool    comma;
} hp_jw;

hp_jw hp_jw_to(hp_buf *out);
void  hp_jw_obj(hp_jw *w);               // {
void  hp_jw_end(hp_jw *w);               // }
void  hp_jw_arr(hp_jw *w);               // [
void  hp_jw_arr_end(hp_jw *w);           // ]
void  hp_jw_key(hp_jw *w, const char *key);
void  hp_jw_str(hp_jw *w, const char *s);            // NULL writes null
void  hp_jw_strn(hp_jw *w, const char *s, size_t n);
void  hp_jw_int(hp_jw *w, int64_t v);
void  hp_jw_num(hp_jw *w, double v);                 // NaN and infinities write null
void  hp_jw_bool(hp_jw *w, bool v);
void  hp_jw_null(hp_jw *w);
void  hp_jw_value(hp_jw *w, const hp_json *v);       // copies a parsed value
// key + value in one call
void  hp_jw_kstr(hp_jw *w, const char *key, const char *s);
void  hp_jw_kint(hp_jw *w, const char *key, int64_t v);
void  hp_jw_knum(hp_jw *w, const char *key, double v);
void  hp_jw_kbool(hp_jw *w, const char *key, bool v);

// ---- Base64 ----------------------------------------------------------------
void hp_base64_add(hp_buf *o, const void *data, size_t n);
bool hp_base64_decode(const char *s, size_t n, hp_buf *o);   // false, and nothing usable in o, unless every character is right

// ---- SHA-256 --------------------------------------------------------------
typedef struct hp_sha256 {
    uint32_t h[8];
    uint64_t total;
    uint8_t  block[64];
    size_t   fill;
} hp_sha256;

void hp_sha256_init(hp_sha256 *s);
void hp_sha256_add(hp_sha256 *s, const void *data, size_t n);
void hp_sha256_hex(hp_sha256 *s, char out[65]);      // finishes, lowercase hex

#endif
