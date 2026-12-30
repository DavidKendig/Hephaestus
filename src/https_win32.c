// https.h on WinHTTP: system proxy settings, TLS 1.2 or newer, certificates always verified.
//
// The calls look synchronous, but WinHTTP runs in its asynchronous mode underneath: a blocking
// WinHttpReadData cannot be cancelled safely, waiting for an event can.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <winhttp.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "https.h"

enum { READ_SIZE = 128 * 1024, CONNECT_MS = 10000, IDLE_MS = 30000, MAX_REDIRECTS = 5, MAX_URL = 16384 };

#ifndef WINHTTP_OPTION_IPV6_FAST_FALLBACK
#define WINHTTP_OPTION_IPV6_FAST_FALLBACK 140
#endif

// ---- addresses ------------------------------------------------------------

typedef struct {
    char        host[256];
    int         port;
    const char *path;       // starts with '/' or '?', or is empty. Points into the URL
} address;

// Strict on purpose: no user:password@, no brackets, nothing outside printable ASCII.
static bool parse_url(const char *url, address *a) {
    size_t len = strlen(url), n = 0;
    if (len > MAX_URL || _strnicmp(url, "https://", 8) != 0) return false;
    for (const char *s = url; *s; s++) if (*s <= ' ' || *s >= 0x7F || *s == '\\') return false;
    const char *s = url + 8;
    for (; *s && !strchr(":/?#", *s); s++) {
        if (!isalnum((unsigned char)*s) && *s != '.' && *s != '-') return false;
        if (n + 1 >= sizeof a->host) return false;
        a->host[n++] = (char)tolower((unsigned char)*s);
    }
    a->host[n] = 0;
    if (!n) return false;
    a->port = 443;
    if (*s == ':') {
        a->port = 0;
        for (s++; isdigit((unsigned char)*s) && a->port < 65536; s++) a->port = a->port * 10 + (*s - '0');
        if (a->port < 1 || a->port > 65535 || (*s && !strchr("/?#", *s))) return false;
    }
    a->path = s;
    return true;
}

// The target of a Location header, which may be relative to the current address.
static bool resolve_location(const address *from, const char *loc, hp_buf *out) {
    const char *scheme = strstr(loc, "://");
    hp_buf_clear(out);
    if (scheme && scheme - loc == (ptrdiff_t)strspn(loc, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz")) {
        hp_buf_str(out, loc);
    } else if (hp_starts(loc, "//")) {
        hp_buf_fmt(out, "https:%s", loc);
    } else {
        hp_buf_fmt(out, "https://%s:%d", from->host, from->port);
        if (*loc != '/') {
            size_t keep = strcspn(from->path, "?#");
            while (keep && from->path[keep - 1] != '/') keep--;
            if (keep) hp_buf_add(out, from->path, keep);
            else hp_buf_ch(out, '/');
        }
        hp_buf_str(out, loc);
    }
    address a;
    return parse_url(hp_buf_cstr(out), &a);
}

static wchar_t *ascii_wide(const char *s) {
    size_t n = strlen(s) + 1;
    wchar_t *w = hp_alloc(n * sizeof *w);
    for (size_t i = 0; i < n; i++) w[i] = (unsigned char)s[i];
    return w;
}

// ---- one request ----------------------------------------------------------

typedef struct {
    HINTERNET connect, request;
    HANDLE    event;        // a step finished, see error and bytes
    HANDLE    closed;       // WinHTTP is done with this struct
    DWORD     error;
    DWORD     bytes;
    DWORD     certificate;  // WINHTTP_CALLBACK_STATUS_FLAG_*
    char      data[READ_SIZE];
} call;

static void CALLBACK on_status(HINTERNET h, DWORD_PTR ctx, DWORD status, LPVOID info, DWORD len) {
    call *c = (call *)ctx;
    (void)h;
    if (!c) return;
    switch (status) {
    case WINHTTP_CALLBACK_STATUS_SECURE_FAILURE:
        if (info) c->certificate = *(DWORD *)info;
        break;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
        c->error = ((WINHTTP_ASYNC_RESULT *)info)->dwError;
        SetEvent(c->event);
        break;
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
        c->error = 0;
        c->bytes = status == WINHTTP_CALLBACK_STATUS_READ_COMPLETE ? len : 0;
        SetEvent(c->event);
        break;
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
        SetEvent(c->closed);     // c may be gone after this line
        break;
    default: break;
    }
}

// One session for the whole process, so that connections are reused between requests.
static HINTERNET session(void) {
    static HINTERNET s;
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL pending;
    if (InitOnceBeginInitialize(&once, 0, &pending, NULL) && pending) {
        s = WinHttpOpen(L"hephaestus/0.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                        WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
        if (s) {
            DWORD tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3, on = 1;
            bool ok = WinHttpSetOption(s, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof tls) != 0;
            if (!ok) {              // Windows 10 before 20H1 has no TLS 1.3
                tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
                ok = WinHttpSetOption(s, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof tls) != 0;
            }
            WinHttpSetOption(s, WINHTTP_OPTION_IPV6_FAST_FALLBACK, &on, sizeof on);   // optional
            ok = ok && WinHttpSetTimeouts(s, CONNECT_MS, CONNECT_MS, IDLE_MS, IDLE_MS);
            ok = ok && WinHttpSetStatusCallback(s, on_status, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS |
                                                WINHTTP_CALLBACK_FLAG_HANDLES | WINHTTP_CALLBACK_FLAG_SECURE_FAILURE, 0)
                           != WINHTTP_INVALID_STATUS_CALLBACK;
            if (!ok) {
                WinHttpCloseHandle(s);
                s = NULL;
            }
        }
        InitOnceComplete(&once, 0, NULL);
    }
    return s;
}

static bool net_fail(hp_err *e, const call *c, const char *host, DWORD err) {
    const char *why;
    switch (err) {
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
        why = "its address was not found. Check the internet connection and DNS of this computer";
        break;
    case ERROR_WINHTTP_CANNOT_CONNECT:
        why = "no connection was possible. Check the internet connection, the proxy settings and the firewall";
        break;
    case ERROR_WINHTTP_TIMEOUT:
        why = "it did not answer in time";
        break;
    case ERROR_WINHTTP_CONNECTION_ERROR:
        why = "the connection was interrupted";
        break;
    case ERROR_WINHTTP_SECURE_FAILURE: {
        DWORD f = c->certificate;
        why = f & WINHTTP_CALLBACK_STATUS_FLAG_CERT_DATE_INVALID ? "its certificate has expired, or the clock of this computer is wrong"
            : f & WINHTTP_CALLBACK_STATUS_FLAG_CERT_CN_INVALID ? "its certificate belongs to another host"
            : f & WINHTTP_CALLBACK_STATUS_FLAG_INVALID_CA ? "its certificate comes from an authority this computer does not trust. A security product may be intercepting the connection"
            : f & WINHTTP_CALLBACK_STATUS_FLAG_CERT_REVOKED ? "its certificate was revoked"
            : "no secure connection was possible";
        break;
    }
    default:
        return hp_fail(e, "network", "Could not reach %s (WinHTTP error %lu).", host, err);
    }
    return hp_fail(e, "network", "Could not reach %s: %s.", host, why);
}

// Waits for the step that was just started. ok is the result of starting it.
static bool step(call *c, BOOL ok, const char *host, hp_atomic *cancel, uint32_t limit_ms, hp_err *e) {
    if (!ok) return net_fail(e, c, host, GetLastError());
    uint64_t end = hp_now_ms() + limit_ms;
    while (WaitForSingleObject(c->event, 100) != WAIT_OBJECT_0) {
        if (cancel && hp_atomic_get(cancel)) return hp_fail(e, "cancelled", "The transfer was cancelled.");
        if (hp_now_ms() > end) return net_fail(e, c, host, ERROR_WINHTTP_TIMEOUT);
    }
    return c->error ? net_fail(e, c, host, c->error) : true;
}

// A response header, "" if it is absent. Free with hp_buf_free.
static void header(call *c, DWORD which, hp_buf *out) {
    DWORD size = 0;
    hp_buf_clear(out);
    WinHttpQueryHeaders(c->request, which, WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER, &size, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size > 256 * 1024) return;
    wchar_t *w = hp_alloc(size + sizeof *w);
    if (WinHttpQueryHeaders(c->request, which, WINHTTP_HEADER_NAME_BY_INDEX, w, &size, WINHTTP_NO_HEADER_INDEX)) {
        for (wchar_t *p = w; *p; p++) hp_buf_ch(out, *p < 0x80 ? (char)*p : '\x7F');   // 0x7F: rejected later on
    }
    free(w);
}

static int64_t number(const char *s) {
    char *end;
    if (!isdigit((unsigned char)*s)) return -1;
    int64_t v = _strtoi64(s, &end, 10);
    return *end ? -1 : v;
}

// "bytes 0-15/1234" or "bytes 0-15/*"
static bool parse_range(const char *s, int64_t *from, int64_t *total) {
    long long a, b;
    int used = 0;
    if (sscanf(s, "bytes %lld-%lld/%n", &a, &b, &used) != 2 || !used || a < 0 || b < a) return false;
    *from = a;
    *total = number(s + used);
    return true;
}

static void close_call(call *c) {
    bool finished = true;
    if (c->request) {
        WinHttpCloseHandle(c->request);
        // WinHTTP may still write to c->data until it reports the handle as closed
        finished = WaitForSingleObject(c->closed, 10000) == WAIT_OBJECT_0;
    }
    if (c->connect) WinHttpCloseHandle(c->connect);
    if (!finished) return;       // never seen. A leak is better than a write to freed memory
    if (c->event) CloseHandle(c->event);
    if (c->closed) CloseHandle(c->closed);
    free(c);
}

static bool open_request(call *c, const address *a, const hp_https_req *req, bool with_token, hp_err *e) {
    HINTERNET s = session();
    c->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    c->closed = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!s || !c->event || !c->closed) return hp_fail(e, "network", "The Windows HTTP service could not be started.");
    wchar_t *host = ascii_wide(a->host);
    c->connect = WinHttpConnect(s, host, (INTERNET_PORT)a->port, 0);
    free(host);
    if (!c->connect) return net_fail(e, c, a->host, GetLastError());

    size_t n = strcspn(a->path, "#");
    char *path = hp_alloc(n + 2);
    if (*a->path != '/') path[0] = '/';
    memcpy(path + strlen(path), a->path, n);
    wchar_t *wpath = ascii_wide(path);
    // signed addresses must arrive exactly as they were given out, so nothing is escaped again
    c->request = WinHttpOpenRequest(c->connect, L"GET", wpath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                    WINHTTP_FLAG_SECURE | WINHTTP_FLAG_ESCAPE_DISABLE | WINHTTP_FLAG_ESCAPE_DISABLE_QUERY);
    free(wpath);
    free(path);
    if (!c->request) return net_fail(e, c, a->host, GetLastError());

    DWORD_PTR ctx = (DWORD_PTR)c;
    if (!WinHttpSetOption(c->request, WINHTTP_OPTION_CONTEXT_VALUE, &ctx, sizeof ctx)) {
        DWORD err = GetLastError();
        SetEvent(c->closed);     // without the context there will be no closing notice
        return net_fail(e, c, a->host, err);
    }
    DWORD off = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    if (!WinHttpSetOption(c->request, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off)) return net_fail(e, c, a->host, GetLastError());

    char line[4200];
    if (req->range_from >= 0) {
        wchar_t range[80];
        swprintf(range, HP_COUNT(range), L"Range: bytes=%lld-%lld", (long long)req->range_from, (long long)req->range_to);
        if (!WinHttpAddRequestHeaders(c->request, range, (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD)) return net_fail(e, c, a->host, GetLastError());
    }
    if (with_token) {
        if (!hp_snprintf(line, sizeof line, "Authorization: Bearer %s", req->bearer)) return hp_fail(e, "bad_token", "The access token is too long.");
        wchar_t *w = ascii_wide(line);
        BOOL ok = WinHttpAddRequestHeaders(c->request, w, (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);
        SecureZeroMemory(w, wcslen(w) * sizeof *w);
        SecureZeroMemory(line, sizeof line);
        free(w);
        if (!ok) return net_fail(e, c, a->host, GetLastError());
    }
    return true;
}

static bool read_body(call *c, const char *host, const hp_https_req *req, const hp_https_res *res, bool deliver, hp_err *e) {
    int64_t got = 0;
    for (;;) {
        if (req->cancel && hp_atomic_get(req->cancel)) return hp_fail(e, "cancelled", "The transfer was cancelled.");
        if (!step(c, WinHttpReadData(c->request, c->data, READ_SIZE, NULL), host, req->cancel, IDLE_MS + 5000, e)) return false;
        if (!c->bytes) break;
        got += c->bytes;
        if (deliver && req->on_data && !req->on_data(c->data, c->bytes, res, req->ud)) {
            return hp_fail(e, "stopped", "The receiver stopped the transfer.");
        }
    }
    if (res->content_length >= 0 && got != res->content_length) return net_fail(e, c, host, ERROR_WINHTTP_CONNECTION_ERROR);
    return true;
}

// One request without following redirects. *next is set when the answer is one.
static bool get_once(const address *a, const hp_https_req *req, bool with_token, hp_https_res *res, hp_buf *next, hp_err *e) {
    call *c = hp_alloc(sizeof *c);
    hp_buf h = {0};
    hp_buf_clear(next);
    *res = (hp_https_res){.content_length = -1, .total_size = -1};
    bool ok = open_request(c, a, req, with_token, e);
    // looking up the proxy, the name, connecting and TLS each have their own limit inside WinHTTP
    ok = ok && step(c, WinHttpSendRequest(c->request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, (DWORD_PTR)c),
                    a->host, req->cancel, 3 * CONNECT_MS, e);
    ok = ok && step(c, WinHttpReceiveResponse(c->request, NULL), a->host, req->cancel, IDLE_MS + 5000, e);
    if (ok) {
        DWORD status = 0, size = sizeof status;
        if (!WinHttpQueryHeaders(c->request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                 &status, &size, WINHTTP_NO_HEADER_INDEX)) ok = net_fail(e, c, a->host, GetLastError());
        res->status = (int)status;
    }
    if (ok) {
        header(c, WINHTTP_QUERY_CONTENT_LENGTH, &h);
        res->content_length = number(hp_buf_cstr(&h));
        if (res->status == 206) {
            int64_t from = -1;
            header(c, WINHTTP_QUERY_CONTENT_RANGE, &h);
            if (!parse_range(hp_buf_cstr(&h), &from, &res->total_size) || from != req->range_from) {
                ok = hp_fail(e, "network", "%s answered with another part of the file than requested.", a->host);
            }
        }
    }
    if (ok) {
        int s = res->status;
        bool redirect = s == 301 || s == 302 || s == 303 || s == 307 || s == 308;
        if (s == 407) ok = hp_fail(e, "network", "The proxy server of this network asks for a user name and password, which is not supported.");
        else if (s == 200 || s == 206) ok = read_body(c, a->host, req, res, true, e);
        // reading a short body to the end keeps the connection usable for the next request
        else if (res->content_length >= 0 && res->content_length <= 65536) read_body(c, a->host, req, res, false, NULL);
        if (ok && redirect) {
            header(c, WINHTTP_QUERY_LOCATION, &h);
            if (!h.n || !resolve_location(a, h.p, next)) {
                hp_buf_clear(next);
                ok = hp_fail(e, "network", "%s redirected to an address that is not a valid https:// address.", a->host);
            }
        }
    }
    hp_buf_free(&h);
    close_call(c);
    return ok;
}

bool hp_https_get(const hp_https_req *req, hp_https_res *res, hp_err *e) {
    hp_https_res none;
    if (!res) res = &none;
    *res = (hp_https_res){.content_length = -1, .total_size = -1};
    address first, now;
    if (!parse_url(req->url, &first)) return hp_fail(e, "bad_url", "Only valid https:// addresses are allowed.");
    bool with_token = req->bearer && *req->bearer;
    if (with_token) {
        for (const char *s = req->bearer; *s; s++) {
            if (*s <= ' ' || *s >= 0x7F) return hp_fail(e, "bad_token", "The access token contains characters that are not allowed.");
        }
    }
    hp_buf url = {0}, next = {0};
    hp_buf_str(&url, req->url);
    bool ok = false;
    for (int hop = 0;; hop++) {
        if (req->cancel && hp_atomic_get(req->cancel)) {
            hp_fail(e, "cancelled", "The transfer was cancelled.");
            break;
        }
        parse_url(url.p, &now);
        // once another host was involved, the token stays off for good
        if (strcmp(now.host, first.host) != 0 || now.port != first.port) with_token = false;
        ok = get_once(&now, req, with_token, res, &next, e);
        if (!ok || !next.n) break;
        if (hop == MAX_REDIRECTS) {
            ok = hp_fail(e, "network", "%s redirected too many times.", first.host);
            break;
        }
        hp_buf t = url;
        url = next;
        next = t;
    }
    hp_buf_free(&url);
    hp_buf_free(&next);
    return ok;
}
#endif
