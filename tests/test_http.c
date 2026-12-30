// Tests for http.c with a raw socket client. The slow time limits run on their own server next to the other tests.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock;
#define BAD_SOCK INVALID_SOCKET
#define SHUT_WR SD_SEND
#define MSG_NOSIGNAL 0
#define poll WSAPoll
#define close closesocket
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock;
#define BAD_SOCK (-1)
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#endif
#include <stdlib.h>

#include "check.h"
#include "http.h"

#define MAX_BODY 100000
#define BIG_REPLY (8u << 20)

// The macros in check.h count without a lock.
static hp_mutex check_mu;
static bool check_at(bool ok, int line, const char *what) {
    hp_lock(&check_mu);
    hp_checks++;
    if (!ok) {
        hp_failed++;
        fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, line, what);
    }
    hp_unlock(&check_mu);
    return ok;
}
#undef CHECK
#define CHECK(cond) check_at((cond), __LINE__, #cond)

// ---- the server under test ------------------------------------------------

static hp_atomic handler_faults;    // promises of http.h that did not hold
static hp_atomic gone_seen, streams_ended, flood_ms, in_handler, slow_done;

static void handler(hp_req *r, const hp_req_info *info, void *ud) {
    hp_atomic_add(&in_handler, 1);
    const char *p = info->path;
    bool known = !strcmp(info->method, "GET") || !strcmp(info->method, "POST") || !strcmp(info->method, "PUT") || !strcmp(info->method, "DELETE");
    if (p[0] != '/' || !known || info->body[info->body_len] || !hp_req_header(r, "hOST") || info->body_len > MAX_BODY) hp_atomic_add(&handler_faults, 1);

    if (!strcmp(p, "/")) {
        hp_reply(r, 200, "text/plain", "root", 4);
    } else if (!strcmp(p, "/echo")) {
        char a[16], b[4];
        bool has_a = hp_req_query(r, "a b", a, sizeof a), has_b = hp_req_query(r, "b", b, sizeof b);
        hp_buf out = {0};
        hp_buf_fmt(&out, "%s %s a=%s b=%s x=%s %zu:", info->method, p, has_a ? a : "(none)", has_b ? b : "(none)",
                   hp_req_header(r, "x-test") ? hp_req_header(r, "X-TEST") : "(none)", info->body_len);
        hp_buf_add(&out, info->body, info->body_len);
        hp_reply(r, 200, "text/plain", out.p, out.n);
        hp_buf_free(&out);
    } else if (!strcmp(p, "/none")) {
        // forgets to respond
    } else if (!strcmp(p, "/twice")) {
        hp_reply(r, 200, "text/plain", "first", 5);
        hp_reply(r, 200, "text/plain", "second", 6);
        hp_reply_error(r, 500, "x", "third");
        if (hp_sse_begin(r) || hp_sse_send(r, "1", 1) || hp_sse_comment(r)) hp_atomic_add(&handler_faults, 1);
        hp_sse_end(r);
    } else if (!strcmp(p, "/empty")) {
        hp_reply(r, 204, NULL, NULL, 0);
    } else if (!strcmp(p, "/big")) {
        char *big = hp_alloc(BIG_REPLY);
        for (size_t i = 0; i < BIG_REPLY; i++) big[i] = (char)(i * 7 + (i >> 11));
        hp_reply(r, 200, "application/octet-stream", big, BIG_REPLY);
        free(big);
    } else if (!strcmp(p, "/sse")) {
        if (hp_sse_send(r, "early", 5)) hp_atomic_add(&handler_faults, 1);
        if (!hp_sse_begin(r)) return;
        hp_reply(r, 200, "text/plain", "no", 2);        // must be ignored
        hp_sse_send(r, "{\"n\":1}", 7);
        hp_sse_comment(r);
        hp_sse_send(r, "[DONE]", 6);
        hp_sse_end(r);
        if (hp_sse_send(r, "late", 4)) hp_atomic_add(&handler_faults, 1);
    } else if (!strcmp(p, "/sse-forever")) {
        hp_sse_begin(r);
        while (hp_sse_send(r, "{}", 2)) hp_sleep_ms(5);
        hp_atomic_add(&streams_ended, 1);
    } else if (!strcmp(p, "/sse-flood")) {
        static char block[65536];
        hp_sse_begin(r);
        uint64_t t = hp_now_ms();
        while (hp_sse_send(r, block, sizeof block)) t = hp_now_ms();
        hp_atomic_set(&flood_ms, (long)(hp_now_ms() - t));
        hp_atomic_add(&streams_ended, 1);
    } else if (!strcmp(p, "/until-gone")) {
        for (int i = 0; i < 500 && !hp_req_gone(r); i++) hp_sleep_ms(10);
        if (hp_req_gone(r)) hp_atomic_add(&gone_seen, 1);
        hp_reply(r, 200, "text/plain", "late", 4);
    } else if (!strcmp(p, "/still-there")) {
        bool gone = false;
        for (int i = 0; i < 20; i++) {
            gone = gone || hp_req_gone(r);
            hp_sleep_ms(10);
        }
        hp_reply(r, 200, "text/plain", gone ? "gone" : "here", 4);
    } else if (!strcmp(p, "/slow")) {
        hp_sleep_ms(400);                               // never looks at the connection
        hp_atomic_add(&slow_done, 1);
        hp_reply(r, 200, "text/plain", info->body, info->body_len);
    } else {
        hp_reply_error(r, 404, "not_found", "There is nothing at %s", p);
    }
    hp_atomic_add(&in_handler, -1);
}

static hp_http *server_start(int port, int max_conns) {
    hp_http_cfg cfg = {.port = port, .max_body = MAX_BODY, .max_conns = max_conns, .handler = handler};
    hp_err e = {0};
    hp_http *s = hp_http_start(&cfg, &e);
    if (!s) fprintf(stderr, "start failed: %s %s\n", e.code, e.msg);
    return s;
}

// ---- a raw client ---------------------------------------------------------

typedef struct {
    sock   s;
    int    port;
    hp_buf in;
    bool   eof, broken;
} client;

typedef struct {
    int    status;
    hp_buf head, body;
} response;

static client dial(int port) {
    client c = {.s = socket(AF_INET, SOCK_STREAM, 0), .port = port};
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int on = 1;
    setsockopt(c.s, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof on);
    if (connect(c.s, (struct sockaddr *)&a, sizeof a) != 0) c.broken = true;
    return c;
}

// With a reset, which leaves no port in TIME_WAIT.
static void hang_up(client *c) {
    struct linger l = {.l_onoff = 1, .l_linger = 0};
    setsockopt(c->s, SOL_SOCKET, SO_LINGER, (const char *)&l, sizeof l);
    close(c->s);
    hp_buf_free(&c->in);
}

static bool put(client *c, const void *data, size_t n) {
    const char *p = data;
    while (n) {
        int k = (int)send(c->s, p, (int)(n < 1 << 20 ? n : 1 << 20), MSG_NOSIGNAL);
        if (k <= 0) {
            c->broken = true;
            return false;
        }
        p += k;
        n -= (size_t)k;
    }
    return true;
}

// '@' stands for the port.
static char *expand(const char *text, int port) {
    hp_buf b = {0};
    for (; *text; text++) {
        if (*text == '@') hp_buf_fmt(&b, "%d", port);
        else hp_buf_ch(&b, *text);
    }
    return b.p;
}

static bool say(client *c, const char *text) {
    char *t = expand(text, c->port);
    bool ok = put(c, t, strlen(t));
    free(t);
    return ok;
}

// Receives something within ms. False at the end, on an error or a timeout.
static bool more(client *c, int ms) {
    struct pollfd p = {.fd = c->s, .events = POLLIN};
    if (c->eof || c->broken || poll(&p, 1, ms) <= 0) return false;
    hp_buf_reserve(&c->in, 65536);
    int n = (int)recv(c->s, c->in.p + c->in.n, 65536, 0);
    if (n == 0) c->eof = true;
    if (n < 0) c->broken = true;
    if (n <= 0) return false;
    c->in.n += (size_t)n;
    c->in.p[c->in.n] = 0;
    return true;
}

static void drop(client *c, size_t n) {
    memmove(c->in.p, c->in.p + n, c->in.n - n + 1);
    c->in.n -= n;
}

static void response_free(response *r) {
    hp_buf_free(&r->head);
    hp_buf_free(&r->body);
}

// Reads one response and checks what every response must have. status 0: there was none.
static response receive_for(client *c, int ms, bool no_body) {
    response r = {0};
    char *end;
    while (!(end = strstr((char *)hp_buf_cstr(&c->in), "\r\n\r\n"))) if (!more(c, ms)) return r;
    size_t n = (size_t)(end - c->in.p) + 4;
    hp_buf_add(&r.head, c->in.p, n);
    drop(c, n);
    if (!CHECK(sscanf(r.head.p, "HTTP/1.1 %d ", &r.status) == 1)) return r;
    if (r.status == 100) return r;
    CHECK(strstr(r.head.p, "\r\nX-Content-Type-Options: nosniff\r\n") && strstr(r.head.p, "\r\nCache-Control: no-store\r\n") &&
          strstr(r.head.p, "\r\nReferrer-Policy: no-referrer\r\n"));
    CHECK(strstr(r.head.p, "\r\nContent-Security-Policy: default-src 'self'; img-src 'self' data: blob:; media-src blob:; frame-ancestors 'none'; base-uri 'none'; form-action 'none'\r\n") != NULL);
    char *cl = strstr(r.head.p, "\r\nContent-Length: ");
    if (r.status == 204) {
        CHECK(!cl);
        return r;
    }
    if (!cl) {
        CHECK(strstr(r.head.p, "\r\nContent-Type: text/event-stream\r\n") && strstr(r.head.p, "\r\nConnection: close\r\n"));
        while (more(c, ms)) {}
        hp_buf_add(&r.body, c->in.p, c->in.n);
        hp_buf_clear(&c->in);
        return r;
    }
    if (no_body) return r;
    n = (size_t)atoll(cl + 18);
    while (c->in.n < n) if (!more(c, ms)) break;
    if (!CHECK(c->in.n >= n)) return r;
    hp_buf_add(&r.body, c->in.p, n);
    drop(c, n);
    return r;
}

static response receive(client *c) { return receive_for(c, 5000, false); }

static bool ended(client *c, int ms) {      // the server closed, properly and without sending more
    while (more(c, ms)) {}
    return c->eof && !c->broken && !c->in.n;
}

static bool wait_for(hp_atomic *a, long v, int ms) {
    for (int i = 0; i < ms / 5 && hp_atomic_get(a) < v; i++) hp_sleep_ms(5);
    return hp_atomic_get(a) >= v;
}

// One request on its own connection. A rejected request must also end the connection.
static void expect_at(int line, int port, const char *raw, int status, const char *body, bool closes) {
    client c = dial(port);
    say(&c, raw);
    response r = receive(&c);
    bool ok = r.status == status && (!body || !strcmp(hp_buf_cstr(&r.body), body));
    if (!check_at(ok, line, raw)) fprintf(stderr, "    got %d %s\n", r.status, hp_buf_cstr(&r.body));
    if (closes) check_at(strstr(hp_buf_cstr(&r.head), "\r\nConnection: close\r\n") && ended(&c, 2500), line, "the connection ends");
    if (r.status >= 400) check_at(hp_starts(hp_buf_cstr(&r.body), "{\"error\":{\"code\":\""), line, "error is JSON");
    response_free(&r);
    hang_up(&c);
}
#define EXPECT(raw, status, body) expect_at(__LINE__, port, raw, status, body, false)
#define REJECTED(raw, status) expect_at(__LINE__, port, raw, status, NULL, true)

#define H "Host: 127.0.0.1:@\r\n"
#define JSON "Content-Type: application/json\r\n"

// ---- tests ----------------------------------------------------------------

static void test_requests(int port) {
    EXPECT("GET / HTTP/1.1\r\n" H "\r\n", 200, "root");
    EXPECT("GET / HTTP/1.1\r\nhost:LocalHost:@ \r\n\r\n", 200, "root");
    EXPECT("GET /echo HTTP/1.1\r\n" H "X-Test: \t one, two \t\r\n\r\n", 200, "GET /echo a=(none) b=(none) x=one, two 0:");
    EXPECT("GET /%65cho?a+b=1%20%2b+%26&b=&b=9 HTTP/1.1\r\n" H "\r\n", 200, "GET /echo a=1 + & b= x=(none) 0:");
    EXPECT("GET /echo?&&a%20b=x%3dy=z&b=abc HTTP/1.1\r\n" H "\r\n", 200, "GET /echo a=x=y=z b=abc x=(none) 0:");
    EXPECT("GET /echo?b=abcd&a+=1&a+bc=2&%62x=1 HTTP/1.1\r\n" H "\r\n", 200, "GET /echo a=(none) b=(none) x=(none) 0:");
    EXPECT("GET /echo?a+b HTTP/1.1\r\n" H "\r\n", 200, "GET /echo a= b=(none) x=(none) 0:");
    EXPECT("POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 5\r\n\r\nhello", 200, "POST /echo a=(none) b=(none) x=(none) 5:hello");
    EXPECT("PUT /echo HTTP/1.1\r\n" H "Content-Type: APPLICATION/json ; charset=utf-8\r\nContent-Length: 0002\r\n\r\n{}", 200, "PUT /echo a=(none) b=(none) x=(none) 2:{}");
    EXPECT("DELETE /echo HTTP/1.1\r\n" H "Content-Length: 0\r\n\r\n", 200, "DELETE /echo a=(none) b=(none) x=(none) 0:");
    EXPECT("\r\nGET / HTTP/1.1\r\n" H "\r\n", 200, "root");
    // paths are decoded, never interpreted
    EXPECT("GET /a/../%2e%2e//b%2Fc HTTP/1.1\r\n" H "\r\n", 404, "{\"error\":{\"code\":\"not_found\",\"message\":\"There is nothing at /a/../..//b/c\"}}");
    EXPECT("GET /none HTTP/1.1\r\n" H "\r\n", 500, NULL);
    // connections that must end after the response
    expect_at(__LINE__, port, "GET / HTTP/1.0\r\n" H "Connection: keep-alive\r\n\r\n", 200, "root", true);
    expect_at(__LINE__, port, "GET / HTTP/1.1\r\n" H "Connection: Foo , Close\r\n\r\n", 200, "root", true);

    // one connection for many requests, among them those that are easy to get wrong
    client c = dial(port);
    for (int i = 0; i < 100; i++) {
        static const char *const paths[] = {"/", "/twice", "/none", "/empty", "/nothing"};
        static const int want[] = {200, 200, 500, 204, 404};
        char req[200];
        hp_snprintf(req, sizeof req, "GET %s HTTP/1.1\r\n" H "\r\n", paths[i % 5]);
        say(&c, req);
        response r = receive(&c);
        CHECK(r.status == want[i % 5]);
        if (i % 5 == 1) CHECK(!strcmp(r.body.p, "first"));
        response_free(&r);
    }
    say(&c, "HEAD / HTTP/1.1\r\n" H "\r\n");
    response r = receive_for(&c, 5000, true);
    CHECK(r.status == 200 && strstr(r.head.p, "Content-Length: 4\r\n"));
    response_free(&r);
    say(&c, "GET / HTTP/1.1\r\n" H "\r\n");         // a body after HEAD would show here
    r = receive(&c);
    CHECK(r.status == 200 && !strcmp(r.body.p, "root"));
    response_free(&r);

    say(&c, "GET /big HTTP/1.1\r\n" H "\r\n");
    r = receive(&c);
    bool same = r.body.n == BIG_REPLY;
    for (size_t i = 0; same && i < BIG_REPLY; i++) same = r.body.p[i] == (char)(i * 7 + (i >> 11));
    CHECK(same);
    response_free(&r);
    hang_up(&c);
}

static void test_rejected(int port) {
    // framing
    REJECTED("GET  / HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("GET / HTTP/1.1 \r\n" H "\r\n", 400);
    REJECTED("GET /\r\n" H "\r\n", 400);
    REJECTED("GET / x HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("GET / http/1.1\r\n" H "\r\n", 400);
    REJECTED("GET / HTTP/1.10\r\n" H "\r\n", 400);
    REJECTED(" GET / HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("G@T(/ / HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("GET / HTTP/2.0\r\n" H "\r\n", 505);
    REJECTED("GET / HTTP/0.9\r\n" H "\r\n", 505);
    REJECTED("GET http://127.0.0.1:@/ HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("OPTIONS * HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("GET /#x HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("GET /\xC3\xA9 HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("GET /a%00b HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("GET /?a=%00 HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("GET /%4 HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("GET /% HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("GET /%zz HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("GET /?%+1 HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("GET / HTTP/1.1\n" H "\r\n", 400);
    REJECTED("GET / HTTP/1.1\r\nHost: 127.0.0.1:@\n\r\n", 400);
    REJECTED("GET / HTTP/1.1\r\n" H "\n", 400);
    REJECTED("GET / HTTP/1.1\r\n" H "a: b\rc: d\r\n\r\n", 400);
    REJECTED("GET / HTTP/1.1\r\n" H "a: b\x01\r\n\r\n", 400);
    REJECTED("GET / HTTP/1.1\r\n" H "a: b\r\n folded\r\n\r\n", 400);
    REJECTED("GET / HTTP/1.1\r\n" H "a : b\r\n\r\n", 400);
    REJECTED("GET / HTTP/1.1\r\n" H ": b\r\n\r\n", 400);
    REJECTED("GET / HTTP/1.1\r\n" H "nocolon\r\n\r\n", 400);
    REJECTED("\r\n\r\nGET / HTTP/1.1\r\n" H "\r\n", 400);
    REJECTED("\x16\x03\x01\x02", 400);              // https
    REJECTED("PATCH / HTTP/1.1\r\n" H "\r\n", 501);
    REJECTED("get / HTTP/1.1\r\n" H "\r\n", 501);
    // bodies
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Transfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\n", 501);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 2\r\nTransfer-Encoding: identity\r\n\r\n{}", 501);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 2\r\nContent-Length: 3\r\n\r\n{} ", 400);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 2, 2\r\n\r\n{}", 400);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Content-Length: +2\r\n\r\n{}", 400);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Content-Length: -2\r\n\r\n{}", 400);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 0x2\r\n\r\n{}", 400);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Content-Length:\r\n\r\n{}", 400);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Expect: something\r\nContent-Length: 2\r\n\r\n{}", 417);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 100001\r\n\r\n", 413);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 99999999999999999999999999999999999999999\r\n\r\n", 413);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 18446744073709551618\r\n\r\n{}", 413);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Expect: 100-continue\r\nContent-Length: 100001\r\n\r\n", 413);
    REJECTED("GET /echo HTTP/1.1\r\n" H "Content-Length: 100001\r\n\r\n", 413);
    // other websites
    REJECTED("GET / HTTP/1.1\r\n\r\n", 400);
    REJECTED("GET / HTTP/1.0\r\n\r\n", 400);
    REJECTED("GET / HTTP/1.1\r\n" H H "\r\n", 400);
    static const char *const hosts[] = {"", "127.0.0.1", "localhost", "127.0.0.1:1", "evil.example:@", "localhost.:@", "127.0.0.1:@.", "127.0.0.1:0@",
                                        "xlocalhost:@", "a@localhost:@", "[::1]:@", "127.1:@", "localhost:@/", "127.0.0.1:@, localhost:@", "localhost :@"};
    for (size_t i = 0; i < HP_COUNT(hosts); i++) {
        char req[200];
        hp_snprintf(req, sizeof req, "GET / HTTP/1.1\r\nHost: %s\r\n\r\n", hosts[i]);
        REJECTED(req, 403);
    }
    static const char *const origins[] = {"", "null", "http://localhost", "https://localhost:@", "http://evil.example", "http://127.0.0.1:1", "http://localhost:@/",
                                          "http://localhost:@.evil.example", "localhost:@", "file://", "http://localhost:@ http://localhost:@", "HTTP://localhost:@"};
    for (size_t i = 0; i < HP_COUNT(origins); i++) {
        char req[200];
        hp_snprintf(req, sizeof req, "GET / HTTP/1.1\r\n" H "Origin: %s\r\n\r\n", origins[i]);
        REJECTED(req, 403);
    }
    EXPECT("GET / HTTP/1.1\r\n" H "Origin: http://LOCALHOST:@\r\nSec-Fetch-Site: same-origin\r\n\r\n", 200, "root");
    EXPECT("GET / HTTP/1.1\r\n" H "Origin: http://127.0.0.1:@\r\nSec-Fetch-Site: none\r\n\r\n", 200, "root");
    EXPECT("GET /?from=mail HTTP/1.1\r\n" H "Sec-Fetch-Site: cross-site\r\nSec-Fetch-Mode: navigate\r\nSec-Fetch-Dest: document\r\n\r\n", 200, "root");
    REJECTED("GET / HTTP/1.1\r\n" H "Sec-Fetch-Site: cross-site\r\nSec-Fetch-Mode: navigate\r\nSec-Fetch-Dest: iframe\r\n\r\n", 403);
    REJECTED("GET / HTTP/1.1\r\n" H "Sec-Fetch-Site: cross-site\r\nSec-Fetch-Mode: no-cors\r\nSec-Fetch-Dest: image\r\n\r\n", 403);
    REJECTED("GET / HTTP/1.1\r\n" H "Sec-Fetch-Site: cross-site\r\n\r\n", 403);
    REJECTED("GET /echo HTTP/1.1\r\n" H "Sec-Fetch-Site: Cross-Site\r\nSec-Fetch-Mode: navigate\r\n\r\n", 403);
    REJECTED("POST / HTTP/1.1\r\n" H "Sec-Fetch-Site: cross-site\r\nSec-Fetch-Mode: navigate\r\n\r\n", 403);
    REJECTED("OPTIONS /echo HTTP/1.1\r\n" H "Origin: http://evil.example\r\nAccess-Control-Request-Method: POST\r\n\r\n", 403);
    REJECTED("POST /echo HTTP/1.1\r\n" H "Content-Length: 2\r\n\r\n{}", 415);
    REJECTED("POST /echo HTTP/1.1\r\n" H "Content-Type: text/plain\r\nContent-Length: 2\r\n\r\n{}", 415);
    REJECTED("PUT /echo HTTP/1.1\r\n" H "Content-Type: application/jsonx\r\nContent-Length: 2\r\n\r\n{}", 415);
    REJECTED("DELETE /echo HTTP/1.1\r\n" H "Content-Type: text/plain; application/json\r\nContent-Length: 2\r\n\r\n{}", 415);
    REJECTED("POST /echo HTTP/1.1\r\n" H JSON "Content-Type: text/plain\r\nContent-Length: 2\r\n\r\n{}", 400);
}

static void test_limits(int port) {
    for (int extra = 0; extra < 2; extra++) {
        // exactly 16 KiB of headers, then one byte more
        char *start = expand("GET / HTTP/1.1\r\n" H "a: ", port);
        hp_buf b = {0};
        hp_buf_str(&b, start);
        while (b.n < 16384 - 4 + (size_t)extra) hp_buf_ch(&b, 'x');
        hp_buf_str(&b, "\r\n\r\n");
        expect_at(__LINE__, port, b.p, extra ? 431 : 200, NULL, extra);
        // 100 fields, then one more
        hp_buf_clear(&b);
        hp_buf_str(&b, "GET / HTTP/1.1\r\n" H);
        for (int i = 0; i < 99 + extra; i++) hp_buf_fmt(&b, "h%d: %d\r\n", i, i);
        hp_buf_str(&b, "\r\n");
        expect_at(__LINE__, port, b.p, extra ? 431 : 200, NULL, extra);
        hp_buf_free(&b);
        free(start);
    }

    // the largest body, and one that is refused while the client is still sending it
    char *body = hp_alloc(8 * 1024 * 1024);
    memset(body, 'b', 8 * 1024 * 1024);
    client c = dial(port);
    say(&c, "POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 100000\r\n\r\n");
    put(&c, body, MAX_BODY);
    response r = receive(&c);
    CHECK(r.status == 200 && r.body.n > MAX_BODY && hp_starts(r.body.p, "POST /echo") && !memcmp(r.body.p + r.body.n - MAX_BODY, body, MAX_BODY));
    response_free(&r);
    say(&c, "POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 8388608\r\n\r\n");
    CHECK(put(&c, body, 8 * 1024 * 1024));
    r = receive(&c);
    CHECK(r.status == 413);
    response_free(&r);
    CHECK(ended(&c, 2500));
    hang_up(&c);
    free(body);

    c = dial(port);
    say(&c, "POST /echo HTTP/1.1\r\n" H JSON "Expect: 100-Continue\r\nContent-Length: 4\r\n\r\n");
    r = receive(&c);
    CHECK(r.status == 100 && !strcmp(r.head.p, "HTTP/1.1 100 Continue\r\n\r\n"));
    response_free(&r);
    say(&c, "body");
    r = receive(&c);
    CHECK(r.status == 200 && hp_ends(r.body.p, " 4:body"));
    response_free(&r);
    // no interim response when the body is already there or there is none
    say(&c, "POST /echo HTTP/1.1\r\n" H JSON "Expect: 100-continue\r\nContent-Length: 4\r\n\r\nBODYGET / HTTP/1.1\r\n" H "Expect: 100-continue\r\n\r\n");
    r = receive(&c);
    CHECK(r.status == 200 && hp_ends(r.body.p, " 4:BODY"));
    response_free(&r);
    r = receive(&c);
    CHECK(r.status == 200 && !strcmp(r.body.p, "root"));
    response_free(&r);
    hang_up(&c);
}

// Two pipelined requests, cut in two at every byte and then sent byte by byte.
static void test_split(int port) {
    char *t = expand("POST /echo?b=1 HTTP/1.1\r\n" H JSON "Content-Length: 7\r\n\r\n{\"a\":1}\r\nGET / HTTP/1.1\r\n" H "\r\n", port);
    size_t n = strlen(t);
    client c = dial(port);
    int good = 0;
    for (size_t cut = 0; cut <= n; cut++) {
        if (cut == n) for (size_t i = 0; i < n; i++) put(&c, t + i, 1);
        else {
            put(&c, t, cut);
            if (cut) hp_sleep_ms(1);
            put(&c, t + cut, n - cut);
        }
        response a = receive(&c), b = receive(&c);
        good += a.status == 200 && hp_ends(hp_buf_cstr(&a.body), "b=1 x=(none) 7:{\"a\":1}") && b.status == 200 && !strcmp(hp_buf_cstr(&b.body), "root");
        response_free(&a);
        response_free(&b);
    }
    CHECK(good == (int)n + 1);

    hp_buf many = {0};
    for (int i = 0; i < 300; i++) {
        hp_buf_fmt(&many, "POST /echo HTTP/1.1\r\nHost: localhost:%d\r\n" JSON "Content-Length: %d\r\n\r\n%0*d", port, i + 1, i + 1, i);
    }
    put(&c, many.p, many.n);
    shutdown(c.s, SHUT_WR);     // everything sent before the end still counts
    good = 0;
    for (int i = 0; i < 300; i++) {
        response a = receive(&c);
        char want[400];
        hp_snprintf(want, sizeof want, " %d:%0*d", i + 1, i + 1, i);
        good += a.status == 200 && hp_ends(hp_buf_cstr(&a.body), want);
        response_free(&a);
    }
    CHECK(good == 300);
    CHECK(ended(&c, 2000));
    hp_buf_free(&many);
    hang_up(&c);
    free(t);
}

static void test_sse(int port) {
    static const char want[] = "data: {\"n\":1}\n\n:\n\ndata: [DONE]\n\n";
    expect_at(__LINE__, port, "GET /sse HTTP/1.1\r\n" H "\r\n", 200, want, false);
    expect_at(__LINE__, port, "GET /sse HTTP/1.0\r\n" H "\r\n", 200, want, false);
    // bytes after the request do not disturb the stream
    expect_at(__LINE__, port, "GET /sse HTTP/1.1\r\n" H "\r\nGET / HTTP/1.1\r\n" H "\r\n", 200, want, false);

    static char junk[40000];
    // the client leaves: 0 closes, 1 resets, 2 only ends its side, 3 closes after sending more than the server keeps
    for (int how = 0; how < 4; how++) {
        long before = hp_atomic_get(&streams_ended);
        client c = dial(port);
        say(&c, "GET /sse-forever HTTP/1.1\r\n" H "\r\n");
        while (c.in.n < 600 && more(&c, 2000)) {}
        CHECK(c.in.n >= 600 && hp_atomic_get(&streams_ended) == before);
        if (how == 3) put(&c, junk, sizeof junk);
        if (how == 2) shutdown(c.s, SHUT_WR);
        else if (how == 1) hang_up(&c);
        else close(c.s);
        uint64_t t = hp_now_ms();
        CHECK(wait_for(&streams_ended, before + 1, 3000));
        CHECK(hp_now_ms() - t < 500);
        if (how == 2) hang_up(&c);
        else hp_buf_free(&c.in);
    }

    // the client leaves before the response begins: 2 after another request, 3 after more than the server keeps
    for (int how = 0; how < 4; how++) {
        long before = hp_atomic_get(&gone_seen);
        client c = dial(port);
        say(&c, "GET /until-gone HTTP/1.1\r\n" H "\r\n");
        if (how == 2) say(&c, "GET / HTTP/1.1\r\n" H "\r\n");
        if (how == 3) put(&c, junk, sizeof junk);
        hp_sleep_ms(50);
        CHECK(hp_atomic_get(&gone_seen) == before);
        if (how == 1) hang_up(&c);
        else close(c.s);
        uint64_t t = hp_now_ms();
        CHECK(wait_for(&gone_seen, before + 1, 3000));
        CHECK(hp_now_ms() - t < 500);
        hp_buf_free(&c.in);
    }

    // hp_req_gone reads ahead. The next requests must survive that, even more of them than fit in its buffer.
    client c = dial(port);
    hp_buf b = {0};
    char *next = expand("POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 1000\r\n\r\n", port);
    for (int i = 0; i < 30; i++) hp_buf_fmt(&b, "%s%01000d", next, i);
    say(&c, "GET /still-there HTTP/1.1\r\n" H "\r\n");
    put(&c, b.p, b.n);
    response r = receive(&c);
    CHECK(r.status == 200 && !strcmp(r.body.p, "here"));
    response_free(&r);
    int good = 0;
    for (int i = 0; i < 30; i++) {
        r = receive(&c);
        good += r.status == 200 && r.body.n > 1000 && atoi(r.body.p + r.body.n - 9) == i;
        response_free(&r);
    }
    CHECK(good == 30);
    hp_buf_free(&b);
    free(next);
    hang_up(&c);
}

// ---- many clients ---------------------------------------------------------

typedef struct {
    int       port, id;
    hp_atomic good, answered;
} job;

static void run_jobs(hp_thread_fn fn, job *jobs, int n, int port) {
    hp_thread *t[64];
    for (int i = 0; i < n; i++) {
        jobs[i] = (job){.port = port, .id = i};
        t[i] = hp_thread_start(fn, &jobs[i]);
    }
    for (int i = 0; i < n; i++) hp_thread_join(t[i]);
}

static void parallel_client(void *arg) {
    job *j = arg;
    client c = dial(j->port);
    for (int i = 0; i < 40; i++) {
        size_t n = (size_t)(1 + (j->id * 997 + i * 7919) % 20000);
        hp_buf b = {0};
        hp_buf_fmt(&b, "POST /echo HTTP/1.1\r\nHost: localhost:%d\r\n" JSON "Content-Length: %zu\r\n\r\n", j->port, n);
        size_t head = b.n;
        for (size_t k = 0; k < n; k++) hp_buf_ch(&b, (char)('a' + (k + (size_t)j->id + (size_t)i) % 26));
        put(&c, b.p, b.n);
        response r = receive_for(&c, 20000, false);
        if (r.status == 200 && r.body.n > n && !memcmp(r.body.p + r.body.n - n, b.p + head, n)) hp_atomic_add(&j->good, 1);
        response_free(&r);
        hp_buf_free(&b);
    }
    hang_up(&c);
}

static unsigned rnd(unsigned *seed, unsigned n) {
    *seed = *seed * 1664525u + 1013904223u;
    return (*seed >> 8) % n;
}

// Random bytes and damaged requests. Each connection must end by itself with a valid response or none.
static void fuzz_client(void *arg) {
    job *j = arg;
    unsigned seed = (unsigned)j->id * 7717u + 1u;
    char *valid = expand("POST /echo?a+b=%41&b=2 HTTP/1.1\r\n" H JSON "Origin: http://localhost:@\r\nConnection: keep-alive\r\nExpect: 100-continue\r\n"
                         "Content-Length: 9\r\n\r\n{\"a\":[1]}GET /echo HTTP/1.1\r\n" H "\r\n", j->port);
    size_t n_valid = strlen(valid);
    static const char spice[] = "\r\n\r\n :%/?&=\0\t0129\x7f\xff";
    for (int i = 0; i < 500; i++) {
        hp_buf b = {0};
        if (i % 4 == 0) {
            for (unsigned n = 1 + rnd(&seed, 600); n; n--) hp_buf_ch(&b, (char)rnd(&seed, 256));
        } else {
            hp_buf_add(&b, valid, n_valid);
            for (unsigned k = 1 + rnd(&seed, 4); k; k--) {
                size_t at = rnd(&seed, (unsigned)b.n - 20);
                char x = rnd(&seed, 2) ? spice[rnd(&seed, sizeof spice)] : (char)rnd(&seed, 256);
                switch (rnd(&seed, 4)) {
                case 0: b.p[at] = x; break;
                case 1: b.p[at] = (char)(b.p[at] ^ 1 << rnd(&seed, 8)); break;
                case 2:                                 // a piece disappears
                    memmove(b.p + at, b.p + at + 10, b.n - at - 10);
                    b.n -= 10;
                    break;
                default:                                // a piece appears twice
                    hp_buf_add(&b, b.p + at, 0);
                    hp_buf_reserve(&b, 20);
                    memmove(b.p + at + 20, b.p + at, b.n - at);
                    b.n += 20;
                }
            }
            if (i % 4 == 1) b.n = 1 + rnd(&seed, (unsigned)b.n);
        }
        client c = dial(j->port);
        size_t cut = rnd(&seed, (unsigned)b.n + 1);
        put(&c, b.p, cut);
        put(&c, b.p + cut, b.n - cut);
        // Most are answered and closed at once. Ending this side first would leave a port in TIME_WAIT for each.
        if (!more(&c, 10) && !c.eof) shutdown(c.s, SHUT_WR);
        while (more(&c, 100)) {}
        if (!c.eof) shutdown(c.s, SHUT_WR);             // answered, and the server waits for more
        while (more(&c, 8000)) {}
        bool ok = c.eof && (!c.in.n || hp_starts(c.in.p, "HTTP/1.1 "));
        if (ok) hp_atomic_add(&j->good, 1);
        else fprintf(stderr, "fuzz %d/%d: eof %d broken %d, %zu bytes\n", j->id, i, c.eof, c.broken, c.in.n);
        if (c.in.n) hp_atomic_add(&j->answered, 1);
        hang_up(&c);
        hp_buf_free(&b);
    }
    free(valid);
}

static void test_crowd(int port) {
    static job jobs[50];
    long good = 0, answered = 0;
    run_jobs(parallel_client, jobs, 50, port);
    for (int i = 0; i < 50; i++) good += jobs[i].good.v;
    CHECK(good == 50 * 40);

    good = 0;
    run_jobs(fuzz_client, jobs, 8, port);
    for (int i = 0; i < 8; i++) {
        good += jobs[i].good.v;
        answered += jobs[i].answered.v;
    }
    CHECK(good == 8 * 500);
    CHECK(answered > 2000);
    expect_at(__LINE__, port, "GET / HTTP/1.1\r\n" H "\r\n", 200, "root", false);
}

static void test_too_many(void) {
    hp_http *s = server_start(0, 3);
    if (!CHECK(s != NULL)) return;
    int port = hp_http_port(s);
    client c[3], extra[40];
    for (int i = 0; i < 3; i++) {
        c[i] = dial(port);
        say(&c[i], "GET /sse-forever HTTP/1.1\r\n" H "\r\n");
        CHECK(more(&c[i], 5000) && hp_starts(c[i].in.p, "HTTP/1.1 200 "));
    }
    REJECTED("GET / HTTP/1.1\r\n" H "\r\n", 503);
    // a crowd of them, all of which stay connected
    int refused = 0;
    for (int i = 0; i < 40; i++) {
        extra[i] = dial(port);
        say(&extra[i], "GET / HTTP/1.1\r\n" H "\r\n");
    }
    for (int i = 0; i < 40; i++) {
        response r = receive(&extra[i]);
        refused += r.status == 503;
        response_free(&r);
    }
    CHECK(refused == 40);
    for (int i = 0; i < 40; i++) hang_up(&extra[i]);
    // the admitted ones still work, and a free place can be used again
    hp_buf_clear(&c[1].in);
    CHECK(more(&c[1], 1000) && more(&c[1], 1000));
    hang_up(&c[0]);
    hp_sleep_ms(100);
    EXPECT("GET / HTTP/1.1\r\n" H "\r\n", 200, "root");
    hp_http_stop(s);
    hang_up(&c[1]);
    hang_up(&c[2]);
}

// Connections that say nothing never keep others out. A web page can open any number of them in the user's browser.
static void test_silent(void) {
    hp_http *s = server_start(0, 3);
    if (!CHECK(s != NULL)) return;
    int port = hp_http_port(s);
    static client silent[300];
    client busy = dial(port);
    say(&busy, "GET /sse-forever HTTP/1.1\r\n" H "\r\n");
    CHECK(more(&busy, 5000));
    int bad = 0;
    for (int i = 0; i < 300; i++) {
        silent[i] = dial(port);
        if (i % 10) continue;
        client c = dial(port);
        hp_sleep_ms(i % 20 ? 0 : 5);
        say(&c, "GET / HTTP/1.1\r\n" H "\r\n");
        response r = receive(&c);
        bad += r.status != 200;
        response_free(&r);
        hang_up(&c);
    }
    CHECK(bad == 0);
    // the oldest had to go, the last ones can still be used, and running requests were left alone
    CHECK(ended(&silent[0], 1000) && ended(&silent[296], 1000));
    for (int i = 297; i < 300; i++) {
        CHECK(!more(&silent[i], 50) && !silent[i].eof && !silent[i].broken);
        if (i == 298) continue;
        say(&silent[i], "GET / HTTP/1.1\r\n" H "\r\n");
        response r = receive(&silent[i]);
        CHECK(r.status == 200);
        response_free(&r);
    }
    hp_buf_clear(&busy.in);
    CHECK(more(&busy, 1000) && more(&busy, 1000));
    hp_http_stop(s);
    CHECK(ended(&silent[298], 1000));
    for (int i = 0; i < 300; i++) hang_up(&silent[i]);
    hang_up(&busy);
}

// ---- start and stop -------------------------------------------------------

static void test_port(void) {
    hp_http *a = server_start(0, 4);
    if (!CHECK(a && hp_http_port(a) > 0)) return;
    int port = hp_http_port(a);
    char number[16];
    hp_snprintf(number, sizeof number, "%d", port);
    hp_http_cfg cfg = {.port = port, .max_body = 1, .max_conns = 1, .handler = handler};
    hp_err e = {0};
    CHECK(!hp_http_start(&cfg, &e));
    CHECK(!strcmp(e.code, "port_in_use") && strstr(e.msg, number));
    hp_http_stop(a);
    a = server_start(port, 4);
    CHECK(a != NULL);
    hp_http_stop(a);

    // a program that does not ask for exclusive use
    sock s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(!bind(s, (struct sockaddr *)&addr, sizeof addr) && !listen(s, 1));
    memset(&e, 0, sizeof e);
    CHECK(!hp_http_start(&cfg, &e) && !strcmp(e.code, "port_in_use"));
    close(s);
    // one that uses all addresses. It does not listen, so that no firewall asks about this test
    s = socket(AF_INET, SOCK_STREAM, 0);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    CHECK(!bind(s, (struct sockaddr *)&addr, sizeof addr));
    memset(&e, 0, sizeof e);
    CHECK(!hp_http_start(&cfg, &e) && !strcmp(e.code, "port_in_use"));
    close(s);
    // the same through IPv6, as Node.js and Go do it
    s = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 six = {.sin6_family = AF_INET6, .sin6_port = htons((uint16_t)port)};
    int off = 0;
    if (s != BAD_SOCK && !setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&off, sizeof off) && !bind(s, (struct sockaddr *)&six, sizeof six)) {
        memset(&e, 0, sizeof e);
        CHECK(!hp_http_start(&cfg, &e) && !strcmp(e.code, "port_in_use"));
    } else printf("no IPv6, skipped\n");
    if (s != BAD_SOCK) close(s);

    cfg.port = 65536;
    CHECK(!hp_http_start(&cfg, &e) && !strcmp(e.code, "bad_port"));
    CHECK(!hp_http_start(&cfg, NULL));
    hp_http_stop(NULL);

    // Browsers leave out port 80. Often it is taken or needs more rights: then there is nothing to test.
    cfg.port = 80;
    cfg.max_conns = 4;
    if ((a = hp_http_start(&cfg, NULL)) != NULL) {
        port = 80;
        EXPECT("GET / HTTP/1.1\r\nHost: localhost\r\nOrigin: http://localhost\r\n\r\n", 200, "root");
        EXPECT("GET / HTTP/1.1\r\n" H "\r\n", 200, "root");
        hp_http_stop(a);
    } else printf("port 80 is not available, skipped\n");
}

static hp_atomic load_over;

static void hammer(void *arg) {
    job *j = arg;
    while (!hp_atomic_get(&load_over)) {
        client c = dial(j->port);
        while (!c.broken && !hp_atomic_get(&load_over)) {
            if (j->id % 3 == 0) say(&c, "GET /big HTTP/1.1\r\n" H "\r\n");
            else say(&c, "POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 2\r\n\r\n{}");
            // the server may stop at any point: look at what arrives, but do not insist on all of it
            size_t before = c.in.n;
            if (!more(&c, 1000)) break;
            if (!before && hp_starts(c.in.p, "HTTP/1.1 200 ")) hp_atomic_add(&j->good, 1);
            while (more(&c, 1)) {}
            hp_buf_clear(&c.in);
        }
        hang_up(&c);
    }
}

static void slow_request(void *arg) {
    job *j = arg;
    client c = dial(j->port);
    say(&c, "POST /slow HTTP/1.1\r\n" H JSON "Content-Length: 6\r\n\r\n\"slow\"");
    response r = receive(&c);
    if (r.status == 200 && !strcmp(hp_buf_cstr(&r.body), "\"slow\"") && strstr(r.head.p, "Connection: close")) hp_atomic_add(&j->good, 1);
    response_free(&r);
    hang_up(&c);
}

static void test_stop(void) {
    // a handler that does not look at the connection finishes, and its client gets the response
    hp_http *s = server_start(0, 100);
    if (!CHECK(s != NULL)) return;
    int port = hp_http_port(s);
    job j = {.port = port};
    long done = hp_atomic_get(&slow_done), busy = hp_atomic_get(&in_handler);
    hp_thread *t = hp_thread_start(slow_request, &j);
    CHECK(wait_for(&in_handler, busy + 1, 2000));
    hp_http_stop(s);
    CHECK(hp_atomic_get(&slow_done) == done + 1);
    hp_thread_join(t);
    CHECK(j.good.v == 1);

    for (int round = 0; round < 4; round++) {
        s = server_start(port, 100);        // the same port, straight after the stop
        if (!CHECK(s != NULL)) return;
        client idle[4], half[4], stream[4], stuck[3];
        for (int i = 0; i < 4; i++) {
            idle[i] = dial(port);
            half[i] = dial(port);
            stream[i] = dial(port);
            say(&idle[i], "GET / HTTP/1.1\r\n" H "\r\n");
            say(&half[i], i % 2 ? "GET / HT" : "POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 100\r\n\r\n{");
            say(&stream[i], "GET /sse-forever HTTP/1.1\r\n" H "\r\n");
        }
        for (int i = 0; i < 3; i++) {
            stuck[i] = dial(port);          // these never read
            say(&stuck[i], i ? "GET /sse-flood HTTP/1.1\r\n" H "\r\n" : "GET /big HTTP/1.1\r\n" H "\r\n");
        }
        hp_atomic_set(&load_over, 0);
        job jobs[20];
        hp_thread *th[20];
        for (int i = 0; i < 20; i++) {
            jobs[i] = (job){.port = port, .id = i};
            th[i] = hp_thread_start(hammer, &jobs[i]);
        }
        hp_sleep_ms(400);
        uint64_t t0 = hp_now_ms();
        hp_http_stop(s);
        uint64_t took = hp_now_ms() - t0;
        if (!CHECK(took < 2000)) fprintf(stderr, "    stop took %d ms\n", (int)took);
        hp_atomic_set(&load_over, 1);
        long good = 0;
        for (int i = 0; i < 20; i++) {
            hp_thread_join(th[i]);
            good += jobs[i].good.v;
        }
        CHECK(good > 20);
        for (int i = 0; i < 4; i++) {
            response r = receive(&idle[i]);
            CHECK(r.status == 200);
            response_free(&r);
            CHECK(ended(&idle[i], 1000));
            hang_up(&idle[i]);
            hang_up(&half[i]);
            hang_up(&stream[i]);
        }
        for (int i = 0; i < 3; i++) hang_up(&stuck[i]);
    }

    uint64_t stopping = 0;
    for (int i = 0; i < 20; i++) {
        hp_http *one = server_start(0, 5);
        uint64_t t0 = hp_now_ms();
        hp_http_stop(one);
        stopping += hp_now_ms() - t0;
    }
    CHECK(stopping < 1000);
}

static void test_idle_cost(int port) {
    client c[20];
    for (int i = 0; i < 20; i++) c[i] = dial(port);
    hp_sleep_ms(200);
    hp_proc_sample a, b;
    hp_sample_process(0, &a);
    hp_sleep_ms(1000);
    hp_sample_process(0, &b);
    if (!CHECK(b.cpu_us - a.cpu_us < 40000)) fprintf(stderr, "    %d us\n", (int)(b.cpu_us - a.cpu_us));
    for (int i = 0; i < 20; i++) hang_up(&c[i]);
}

// ---- time limits ----------------------------------------------------------

static void check_time(int line, uint64_t since, int lo, int hi) {
    int ms = (int)(hp_now_ms() - since);
    if (!check_at(ms >= lo && ms <= hi, line, "time limit")) fprintf(stderr, "    %d ms, want %d to %d\n", ms, lo, hi);
}

static void idle_limit(void *arg) {
    client c = dial(((job *)arg)->port);
    hp_sleep_ms(3000);
    say(&c, "GET / HTTP/1.1\r\n" H "\r\n");
    uint64_t t = hp_now_ms();
    response r = receive(&c);
    CHECK(r.status == 200);
    response_free(&r);
    CHECK(ended(&c, 40000));    // without a 408: a client may just be sending its next request
    check_time(__LINE__, t, 29000, 32000);
    hang_up(&c);
}

static void head_limit(void *arg) {
    client c = dial(((job *)arg)->port);
    hp_sleep_ms(1000);          // does not count
    uint64_t t = hp_now_ms();
    say(&c, "GET / HTTP/1.1\r\nx: ");
    while (!more(&c, 250) && !c.eof && !c.broken && hp_now_ms() - t < 20000) say(&c, "y");
    response r = receive(&c);
    CHECK(r.status == 408);
    check_time(__LINE__, t, 9500, 12000);
    response_free(&r);
    CHECK(ended(&c, 2500));
    hang_up(&c);
}

static void body_limit(void *arg) {
    client c = dial(((job *)arg)->port);
    say(&c, "POST /echo HTTP/1.1\r\n" H JSON "Content-Length: 10\r\n\r\n{");
    uint64_t t = hp_now_ms();
    response r = receive_for(&c, 40000, false);
    CHECK(r.status == 408);
    check_time(__LINE__, t, 29000, 32000);
    response_free(&r);
    hang_up(&c);
}

static void send_limit(void *arg) {
    client c = dial(((job *)arg)->port);
    say(&c, "GET /sse-flood HTTP/1.1\r\n" H "\r\n");
    hp_sleep_ms(23000);
    long ms = hp_atomic_get(&flood_ms);
    if (!CHECK(ms > 19000 && ms < 22000)) fprintf(stderr, "    %ld ms\n", ms);
    hang_up(&c);
}

static void test_time_limits(void) {
    static const hp_thread_fn limits[] = {idle_limit, head_limit, body_limit, send_limit};
    hp_http *s = server_start(0, 20);
    if (!CHECK(s != NULL)) return;
    job j = {.port = hp_http_port(s)};
    hp_thread *t[HP_COUNT(limits)];
    for (size_t i = 0; i < HP_COUNT(limits); i++) t[i] = hp_thread_start(limits[i], &j);
    for (size_t i = 0; i < HP_COUNT(limits); i++) hp_thread_join(t[i]);
    hp_http_stop(s);
}

static void test_serving(void) {
    hp_http *s = server_start(0, 200);
    if (!CHECK(s != NULL)) return;
    int port = hp_http_port(s);
    test_idle_cost(port);
    test_requests(port);
    test_rejected(port);
    test_limits(port);
    test_split(port);
    test_sse(port);
    test_crowd(port);
    hp_http_stop(s);
    CHECK(hp_atomic_get(&in_handler) == 0);
}

// The parts wait for real time limits, so ctest runs them side by side. Without an argument they run one after another.
int main(int argc, char **argv) {
    const char *part = argc > 1 ? argv[1] : "";
#ifdef _WIN32
    WSADATA d;
    WSAStartup(MAKEWORD(2, 2), &d);
#endif
    hp_mutex_init(&check_mu);
    hp_log_level(HP_LOG_ERROR + 1);     // misuse is logged, and here it is on purpose
    if (!*part || !strcmp(part, "serving")) test_serving();
    // before "stopping", which has stuck streams of its own that would overwrite the time send_limit measures
    if (!*part || !strcmp(part, "limits")) test_time_limits();
    if (!*part || !strcmp(part, "stopping")) {
        test_port();
        test_too_many();
        test_silent();
        test_stop();
    }
    CHECK(hp_atomic_get(&in_handler) == 0);
    CHECK(hp_atomic_get(&handler_faults) == 0);
    return CHECK_DONE();
}
