// http.h - a small HTTP/1.1 server for the admin screen and the chat API.
#ifndef HP_HTTP_H
#define HP_HTTP_H

#include "plat.h"

typedef struct hp_http hp_http;
typedef struct hp_req hp_req;

typedef struct hp_req_info {
    const char *method;      // "GET", "POST", "PUT", "DELETE"
    const char *path;        // percent-decoded, without the query. Always starts with '/', never contains NUL
    const char *body;        // NUL-terminated, "" when there is none
    size_t      body_len;
} hp_req_info;

// Runs on the connection's own thread. Must send exactly one response, or one event stream.
typedef void (*hp_http_handler)(hp_req *r, const hp_req_info *info, void *ud);

typedef struct hp_http_cfg {
    int             port;        // 0 picks a free one
    size_t          max_body;    // larger bodies get 413
    int             max_conns;   // further connections get 503. As many again may wait without having sent anything
    hp_http_handler handler;
    void           *ud;
} hp_http_cfg;

// Listens on 127.0.0.1 only. Before a request reaches the handler, the server rejects (403):
//   - a Host header other than 127.0.0.1:<port> or localhost:<port>            (DNS rebinding)
//   - an Origin header other than http://127.0.0.1:<port>, http://localhost:<port> (cross-site requests)
//   - Sec-Fetch-Site: cross-site, except for a plain GET navigation to "/"
//   - POST/PUT/DELETE with a body whose Content-Type is not application/json   (415)
hp_http *hp_http_start(const hp_http_cfg *cfg, hp_err *e);
int      hp_http_port(const hp_http *s);
void     hp_http_stop(hp_http *s);   // stops accepting, closes connections, waits for handlers, frees s

const char *hp_req_header(const hp_req *r, const char *name);              // case-insensitive, NULL if absent
bool        hp_req_query(const hp_req *r, const char *key, char *out, size_t cap); // decoded. false if absent or too long

void hp_reply(hp_req *r, int status, const char *content_type, const void *data, size_t n);
void hp_reply_json(hp_req *r, int status, const hp_buf *json);
// {"error":{"code":"...","message":"..."}}
void hp_reply_error(hp_req *r, int status, const char *code, const char *fmt, ...) HP_PRINTF(4, 5);

// Server-sent events. Each send writes "data: <json>\n\n". false: the client has disconnected.
bool hp_sse_begin(hp_req *r);
bool hp_sse_send(hp_req *r, const char *json, size_t n);
bool hp_sse_comment(hp_req *r);      // keep-alive line, also detects a client that is gone
void hp_sse_end(hp_req *r);
bool hp_req_gone(hp_req *r);         // non-blocking check whether the client has disconnected

#endif
