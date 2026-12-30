// https.h on libcurl, for Linux and macOS. Uses the proxy from the environment (https_proxy).
//
// Redirects are followed here and not by libcurl: whether it keeps the bearer token for another
// host has changed between versions.
#ifndef _WIN32
#include <curl/curl.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "https.h"

enum { CONNECT_S = 20, IDLE_MS = 30000, MAX_REDIRECTS = 5, SKIP_MAX = 65536, IDLE_HANDLES = 8 };

// ---- handles --------------------------------------------------------------

// Handles keep their connections open, so a download in many parts does not start with a TLS handshake each time.
static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static CURL *pool[IDLE_HANDLES];
static int pooled;

static void global_init(void) { curl_global_init(CURL_GLOBAL_DEFAULT); }

static CURL *take_handle(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, global_init);
    pthread_mutex_lock(&pool_lock);
    CURL *c = pooled ? pool[--pooled] : NULL;
    pthread_mutex_unlock(&pool_lock);
    return c ? c : curl_easy_init();
}

static void give_handle(CURL *c, bool reuse) {
    curl_easy_reset(c);   // keeps the connections, forgets the token and the pointers into our stack
    pthread_mutex_lock(&pool_lock);
    if (reuse && pooled < IDLE_HANDLES) {
        pool[pooled++] = c;
        c = NULL;
    }
    pthread_mutex_unlock(&pool_lock);
    curl_easy_cleanup(c);
}

// ---- one request ----------------------------------------------------------

typedef struct {
    CURL *curl;
    const hp_https_req *req;
    hp_https_res *res;
    hp_err *e;
    const char *host;
    hp_buf location, range;    // headers of the current response
    uint64_t last_data;        // hp_now_ms
    size_t skipped;
    bool begun, failed, stalled;   // failed: e is already filled in
    char why[CURL_ERROR_SIZE];
} transfer;

static bool printable(const char *s) {
    for (; *s; s++) if (*s <= ' ' || *s >= 0x7F) return false;
    return true;
}

static int64_t number(const char *s) {
    char *end;
    if (!isdigit((unsigned char)*s)) return -1;
    int64_t v = strtoll(s, &end, 10);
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

static void header_value(const char *line, size_t n, const char *name, hp_buf *out) {
    size_t k = strlen(name);
    if (n < k || strncasecmp(line, name, k) != 0) return;
    while (k < n && (line[k] == ' ' || line[k] == '\t')) k++;
    while (n > k && isspace((unsigned char)line[n - 1])) n--;
    hp_buf_clear(out);
    hp_buf_add(out, line + k, n - k);
}

static size_t on_header(char *line, size_t size, size_t n, void *ud) {
    transfer *t = ud;
    n *= size;
    t->last_data = hp_now_ms();
    if (n >= 5 && memcmp(line, "HTTP/", 5) == 0) {   // an interim response such as 103 may have come before
        hp_buf_clear(&t->location);
        hp_buf_clear(&t->range);
    } else {
        header_value(line, n, "Location:", &t->location);
        header_value(line, n, "Content-Range:", &t->range);
    }
    return n;
}

static bool has_body(int status) { return status == 200 || status == 206; }

// Called once the headers are complete. false: the response cannot be used.
static bool begin(transfer *t) {
    if (t->begun) return !t->failed;
    t->begun = true;
    long status = 0;
    curl_off_t length = -1;
    curl_easy_getinfo(t->curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(t->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
    t->res->status = (int)status;
    t->res->content_length = length;
    int64_t from = -1;
    if (status == 206 && (!parse_range(hp_buf_cstr(&t->range), &from, &t->res->total_size) || from != t->req->range_from)) {
        t->failed = true;
        return hp_fail(t->e, "network", "%s answered with another part of the file than requested.", t->host);
    }
    return true;
}

// Returning another number than n stops the transfer.
static size_t on_body(char *data, size_t size, size_t n, void *ud) {
    transfer *t = ud;
    n *= size;
    if (!begin(t)) return 0;
    if (!has_body(t->res->status)) {
        // reading a short body to the end keeps the connection usable for the next request
        t->skipped += n;
        t->last_data = hp_now_ms();
        return t->skipped > SKIP_MAX ? 0 : n;
    }
    if (n && t->req->on_data && !t->req->on_data(data, n, t->res, t->req->ud)) {
        t->failed = true;
        hp_fail(t->e, "stopped", "The receiver stopped the transfer.");
        return 0;
    }
    t->last_data = hp_now_ms();   // after on_data: a slow disk is not a silent server
    return n;
}

static bool cancelled(const hp_https_req *req) { return req->cancel && hp_atomic_get(req->cancel); }

// libcurl calls this for every piece of data, and about once a second while nothing happens.
static int on_progress(void *ud, curl_off_t dl_total, curl_off_t dl_now, curl_off_t ul_total, curl_off_t ul_now) {
    transfer *t = ud;
    (void)dl_total, (void)dl_now, (void)ul_total, (void)ul_now;
    if (hp_now_ms() - t->last_data > IDLE_MS) t->stalled = true;
    return t->stalled || cancelled(t->req);
}

static bool net_fail(transfer *t, CURLcode rc) {
    const char *why;
    long proxy_status = 0;
    curl_easy_getinfo(t->curl, CURLINFO_HTTP_CONNECTCODE, &proxy_status);
    if (proxy_status == 407) {
        return hp_fail(t->e, "network", "The proxy server of this network asks for a user name and password. Add them to the https_proxy variable.");
    }
    switch (t->stalled ? CURLE_OPERATION_TIMEDOUT : rc) {
    case CURLE_COULDNT_RESOLVE_HOST:
        why = "its address was not found. Check the internet connection and DNS of this computer";
        break;
    case CURLE_COULDNT_RESOLVE_PROXY:
        why = "the address of the proxy server was not found. Check the https_proxy variable";
        break;
    case CURLE_COULDNT_CONNECT:
        why = "no connection was possible. Check the internet connection, the proxy settings and the firewall";
        break;
    case CURLE_OPERATION_TIMEDOUT:
        why = "it did not answer in time";
        break;
    case CURLE_PARTIAL_FILE:
    case CURLE_GOT_NOTHING:
    case CURLE_RECV_ERROR:
    case CURLE_SEND_ERROR:
        why = "the connection was interrupted";
        break;
    case CURLE_SSL_CACERT_BADFILE:
        why = "this computer has no list of trusted certificate authorities. Install the package ca-certificates";
        break;
    default:   // the text names the problem with the certificate
        why = *t->why ? t->why : curl_easy_strerror(rc);
        break;
    }
    return hp_fail(t->e, "network", "Could not reach %s: %s.", t->host, why);
}

static bool set_options(transfer *t) {
    CURL *c = t->curl;
    char range[64];
    CURLcode rc = CURLE_OK;
#define SET(option, value) (rc = rc ? rc : curl_easy_setopt(c, option, value))
#if LIBCURL_VERSION_NUM >= 0x075500
    SET(CURLOPT_PROTOCOLS_STR, "https");
#else
    SET(CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
#endif
#if LIBCURL_VERSION_NUM >= 0x075700
    SET(CURLOPT_QUICK_EXIT, 1L);         // otherwise a cancel waits for a name lookup that hangs
#endif
    SET(CURLOPT_FOLLOWLOCATION, 0L);
    SET(CURLOPT_SSL_VERIFYPEER, 1L);
    SET(CURLOPT_SSL_VERIFYHOST, 2L);
    SET(CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_2);
    SET(CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
    SET(CURLOPT_USERAGENT, "hephaestus/0.1");
    SET(CURLOPT_PATH_AS_IS, 1L);
    SET(CURLOPT_NOSIGNAL, 1L);           // needed in a program with threads
    SET(CURLOPT_CONNECTTIMEOUT, (long)CONNECT_S);   // shorter than IDLE_MS, so that a second address of the host is tried
    SET(CURLOPT_BUFFERSIZE, 256L * 1024);
    SET(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
    SET(CURLOPT_ERRORBUFFER, t->why);
    SET(CURLOPT_HEADERFUNCTION, on_header);
    SET(CURLOPT_HEADERDATA, t);
    SET(CURLOPT_WRITEFUNCTION, on_body);
    SET(CURLOPT_WRITEDATA, t);
    SET(CURLOPT_XFERINFOFUNCTION, on_progress);
    SET(CURLOPT_XFERINFODATA, t);
    SET(CURLOPT_NOPROGRESS, 0L);
    if (t->req->range_from >= 0) {
        hp_snprintf(range, sizeof range, "%lld-%lld", (long long)t->req->range_from, (long long)t->req->range_to);
        SET(CURLOPT_RANGE, range);
    }
#undef SET
    return rc == CURLE_OK || net_fail(t, rc);
}

// One request without following redirects.
static bool get_once(transfer *t, const char *url, struct curl_slist *headers) {
    *t->res = (hp_https_res){.content_length = -1, .total_size = -1};
    t->begun = t->stalled = false;
    t->skipped = 0;
    t->why[0] = 0;
    t->last_data = hp_now_ms();
    hp_buf_clear(&t->location);
    hp_buf_clear(&t->range);
    curl_easy_setopt(t->curl, CURLOPT_HTTPHEADER, headers);
    CURLcode rc = curl_easy_setopt(t->curl, CURLOPT_URL, url);
    if (!rc) rc = curl_easy_perform(t->curl);
    if (t->failed) return false;
    if (rc == CURLE_ABORTED_BY_CALLBACK && !t->stalled) return hp_fail(t->e, "cancelled", "The transfer was cancelled.");
    // the answer counts even when the rest of a body that nobody reads did not arrive
    if (rc && !(t->begun && !has_body(t->res->status))) return net_fail(t, rc);
    return begin(t);
}

// ---- addresses ------------------------------------------------------------

typedef struct {
    CURLU *url;
    char *text, *host, *port;
} address;

static void address_free(address *a) {
    curl_free(a->text);
    curl_free(a->host);
    curl_free(a->port);
    a->text = a->host = a->port = NULL;
}

// url may be relative to the address that is there already. As strict as https_win32.c: libcurl alone
// also accepts "https:///host", port 0 and unusual host names.
static bool address_set(address *a, const char *url) {
    char *scheme = NULL;
    address_free(a);
    bool ok = printable(url) && !strchr(url, '\\') && strncasecmp(url, "https:///", 9) != 0
        && curl_url_set(a->url, CURLUPART_URL, url, CURLU_DISALLOW_USER | CURLU_PATH_AS_IS) == CURLUE_OK
        && curl_url_get(a->url, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK && strcasecmp(scheme, "https") == 0
        && curl_url_get(a->url, CURLUPART_HOST, &a->host, 0) == CURLUE_OK
        && a->host[strspn(a->host, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-")] == 0
        && curl_url_get(a->url, CURLUPART_PORT, &a->port, CURLU_DEFAULT_PORT) == CURLUE_OK && strcmp(a->port, "0") != 0
        && curl_url_get(a->url, CURLUPART_URL, &a->text, 0) == CURLUE_OK;
    curl_free(scheme);
    return ok;
}

bool hp_https_get(const hp_https_req *req, hp_https_res *res, hp_err *e) {
    hp_https_res none;
    if (!res) res = &none;
    *res = (hp_https_res){.content_length = -1, .total_size = -1};
    bool with_token = req->bearer && *req->bearer;
    // a line break in the token would add headers of its own
    if (with_token && !printable(req->bearer)) return hp_fail(e, "bad_token", "The access token contains characters that are not allowed.");

    transfer t = {.curl = take_handle(), .req = req, .res = res, .e = e};
    address now = {.url = curl_url()};
    if (!t.curl || !now.url) {
        curl_easy_cleanup(t.curl);
        curl_url_cleanup(now.url);
        return hp_fail(e, "network", "The HTTPS library could not be started.");
    }
    struct curl_slist *headers = NULL;
    char *first_host = NULL, *first_port = NULL;
    bool ok = strncasecmp(req->url, "https://", 8) == 0 && address_set(&now, req->url);
    if (!ok) hp_fail(e, "bad_url", "Only valid https:// addresses are allowed.");
    else {
        first_host = hp_strdup(now.host);
        first_port = hp_strdup(now.port);
        t.host = now.host;
        ok = set_options(&t);
    }
    if (ok && with_token) {
        hp_buf line = {0};
        hp_buf_fmt(&line, "Authorization: Bearer %s", req->bearer);
        headers = curl_slist_append(NULL, line.p);
        hp_buf_free(&line);
        if (!headers) ok = hp_fail(e, "network", "The HTTPS library could not be started.");
    }
    for (int hop = 0; ok; hop++) {
        // once another host was involved, the token stays off for good
        if (strcasecmp(now.host, first_host) != 0 || strcmp(now.port, first_port) != 0) with_token = false;
        t.host = now.host;
        ok = cancelled(req) ? hp_fail(e, "cancelled", "The transfer was cancelled.") : get_once(&t, now.text, with_token ? headers : NULL);
        int s = res->status;
        if (!ok || !(s == 301 || s == 302 || s == 303 || s == 307 || s == 308)) break;
        if (hop == MAX_REDIRECTS) ok = hp_fail(e, "network", "%s redirected too many times.", first_host);
        else {
            char *from = hp_strdup(now.host);
            ok = t.location.n && address_set(&now, t.location.p);
            if (!ok) hp_fail(e, "network", "%s redirected to an address that is not a valid https:// address.", from);
            free(from);
        }
    }
    give_handle(t.curl, ok);
    curl_slist_free_all(headers);
    address_free(&now);
    curl_url_cleanup(now.url);
    free(first_host);
    free(first_port);
    hp_buf_free(&t.location);
    hp_buf_free(&t.range);
    return ok;
}
#endif
