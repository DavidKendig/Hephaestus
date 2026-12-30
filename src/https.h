// https.h - an HTTPS GET client. https_win32.c uses WinHTTP, https_curl.c uses libcurl.
#ifndef HP_HTTPS_H
#define HP_HTTPS_H

#include "plat.h"

typedef struct hp_https_res {
    int     status;            // of the final response
    int64_t content_length;    // -1 if unknown
    int64_t total_size;        // from Content-Range, -1 if absent
} hp_https_res;

typedef struct hp_https_req {
    const char *url;           // https:// only
    const char *bearer;        // sent only to the first host, never after a redirect to another host. May be NULL
    int64_t     range_from;    // -1: no Range header
    int64_t     range_to;      // inclusive
    // Called for the body of a 200 or 206 response only. Return false to stop.
    bool      (*on_data)(const void *data, size_t n, const hp_https_res *res, void *ud);
    void       *ud;
    hp_atomic  *cancel;        // may be NULL. Non-zero stops the transfer within about a second
} hp_https_req;

// true when a response arrived (any status) and the body was read completely.
// Follows up to 5 redirects, https only. Certificates are always verified.
bool hp_https_get(const hp_https_req *req, hp_https_res *res, hp_err *e);

#endif
