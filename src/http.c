// HTTP/1.1 server, see http.h. One thread per connection, from its first byte on. Sockets never block: every wait goes through
// wait_io, which also watches the wake socket, so hp_http_stop ends all waits at once and nothing polls on a timer,
// except while a client does not read, see conn_send.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "http.h"

enum {
    MAX_HEAD = 16 * 1024,       // request line and headers
    MAX_FIELDS = 100,
    MAX_REFUSING = 16,          // threads that tell surplus clients about it politely
    IO_CHUNK = 64 * 1024,       // Windows would copy a larger send into the kernel in one piece
    IDLE_MS = 30000,            // between requests, and between two pieces of a body
    HEAD_MS = 10000,            // for all headers, from their first byte
    SEND_MS = 20000,            // without any progress
    SEND_RETRY_MS = 1000,
    STOP_SEND_MS = 500,         // the same once the server is stopping
    LINGER_MS = 2000,           // for the client to close its side
};

// ---- sockets --------------------------------------------------------------

#ifdef _WIN32
typedef SOCKET sock;
#define BAD_SOCK INVALID_SOCKET
#define SHUT_WR SD_SEND
#define MSG_NOSIGNAL 0
#define poll WSAPoll
static bool net_init(void) {
    WSADATA d;
    return WSAStartup(MAKEWORD(2, 2), &d) == 0;
}
static void net_done(void) { WSACleanup(); }
static int  net_error(void) { return WSAGetLastError(); }
static bool would_block(void) { return WSAGetLastError() == WSAEWOULDBLOCK; }
// WSAEACCES: another program holds the port exclusively, or Windows has reserved it
static bool is_port_taken(int err) { return err == WSAEADDRINUSE || err == WSAEACCES; }
static void sock_close(sock s) { closesocket(s); }
static void sock_nonblock(sock s) {
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
}
#else
typedef int sock;
#define BAD_SOCK (-1)
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0          // macOS uses SO_NOSIGPIPE
#endif
static bool net_init(void) { return true; }
static void net_done(void) {}
static int  net_error(void) { return errno; }
static bool would_block(void) { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
static bool is_port_taken(int err) { return err == EADDRINUSE; }
static void sock_close(sock s) { close(s); }
static void sock_nonblock(sock s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
#endif

static void sock_option(sock s, int level, int name, int value) {
    setsockopt(s, level, name, (const char *)&value, sizeof value);
}

static sock sock_new(int family) {
    sock s = socket(family, SOCK_STREAM, IPPROTO_TCP);
#ifndef _WIN32
    if (s != BAD_SOCK) fcntl(s, F_SETFD, FD_CLOEXEC);
#endif
    return s;
}

// For a socket from accept().
static void sock_setup(sock s) {
    sock_nonblock(s);
    sock_option(s, IPPROTO_TCP, TCP_NODELAY, 1);
#ifndef _WIN32
    fcntl(s, F_SETFD, FD_CLOEXEC);  // the model worker must not keep a client's connection open
#endif
#ifdef SO_NOSIGPIPE
    sock_option(s, SOL_SOCKET, SO_NOSIGPIPE, 1);
#endif
}

// Listens on 127.0.0.1. *addr receives the address with the real port. BAD_SOCK and *err on failure.
static sock listen_local(int port, struct sockaddr_in *addr, int *err) {
    socklen_t n = sizeof *addr;
    memset(addr, 0, sizeof *addr);
    addr->sin_family = AF_INET;
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr->sin_port = htons((uint16_t)port);
    sock s = sock_new(AF_INET);
    if (s != BAD_SOCK) {
#ifdef _WIN32
        // SO_REUSEADDR on Windows would let another program take over the port
        sock_option(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
        sock_option(s, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
        if (!bind(s, (struct sockaddr *)addr, sizeof *addr) && !listen(s, SOMAXCONN) &&
            !getsockname(s, (struct sockaddr *)addr, &n)) return s;
    }
    *err = net_error();
    if (s != BAD_SOCK) sock_close(s);
    return BAD_SOCK;
}

// Windows and macOS would let us listen on 127.0.0.1 next to a program that listens on all addresses, and then
// give us that program's local clients. Linux refuses by itself.
static bool is_port_shared(int port, int *err) {
#if defined(_WIN32) || defined(__APPLE__)
    struct sockaddr_in any4 = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    struct sockaddr_in6 any6 = {.sin6_family = AF_INET6, .sin6_port = htons((uint16_t)port)};
    for (int six = 0; six < 2; six++) {
        sock s = sock_new(six ? AF_INET6 : AF_INET);
        if (s == BAD_SOCK) continue;        // no IPv6
        // Windows only sees the conflict between sockets of the same kind: IPv4, or IPv6 that also takes IPv4
        if (six) sock_option(s, IPPROTO_IPV6, IPV6_V6ONLY, 0);
#ifdef __APPLE__
        sock_option(s, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
        // only bound for a moment, it never listens
        bool failed = bind(s, six ? (struct sockaddr *)&any6 : (struct sockaddr *)&any4, six ? sizeof any6 : sizeof any4) != 0;
        *err = net_error();
        sock_close(s);
        if (failed && is_port_taken(*err)) return true;
    }
#endif
    return false;
}

// Two connected sockets. Closing wake[1] makes wake[0] readable for good, for every thread that waits on it.
static bool wake_open(sock wake[2], int *err) {
    struct sockaddr_in addr, mine, peer;
    socklen_t n = sizeof mine;
    sock l = listen_local(0, &addr, err);
    if (l == BAD_SOCK) return false;
    wake[1] = sock_new(AF_INET);
    if (wake[1] != BAD_SOCK && !connect(wake[1], (struct sockaddr *)&addr, sizeof addr) &&
        !getsockname(wake[1], (struct sockaddr *)&mine, &n)) {
        do {    // another program may have connected first
            if (wake[0] != BAD_SOCK) sock_close(wake[0]);
            n = sizeof peer;
            wake[0] = accept(l, (struct sockaddr *)&peer, &n);
        } while (wake[0] != BAD_SOCK && peer.sin_port != mine.sin_port);
    }
    *err = net_error();
    sock_close(l);
    if (wake[0] == BAD_SOCK) return false;
    sock_setup(wake[0]);
    return true;
}

// ---- connections ----------------------------------------------------------

struct hp_http {
    hp_http_cfg cfg;
    int         port;
    sock        listener;
    sock        wake[2];
    hp_atomic   stopping;
    hp_thread  *acceptor;
    hp_mutex    mu;             // guards the rest
    hp_cond     idle;           // no connection is left
    int         serving, refusing;
    hp_thread  *finished;       // the last connection thread that ended, see conn_main
};

typedef struct conn {
    hp_http   *s;
    sock       fd;
    hp_thread *thread;
    bool       refuse;          // over the limit: only say so
    bool       eof;             // the client will not send any more
    bool       gone;            // the connection is broken
    hp_buf     in;              // received and not used yet, at most MAX_HEAD
} conn;

static bool stopping(conn *c) { return hp_atomic_get(&c->s->stopping) != 0; }

// Returns when the socket may be ready, the deadline has passed or (if stoppable) the server stops.
static void wait_io(conn *c, short events, uint64_t deadline, bool stoppable) {
    struct pollfd p[2] = {{.fd = c->fd, .events = events}, {.fd = c->s->wake[0], .events = POLLIN}};
    uint64_t now = hp_now_ms();
    if (now < deadline) poll(p, stoppable ? 2 : 1, (int)(deadline - now));
}

enum { RECV_EOF = 0, RECV_FAILED = -1, RECV_TIMEOUT = -2, RECV_STOP = -3 };

// Waits for input. Returns the number of bytes or one of the above.
static int conn_recv(conn *c, char *p, size_t cap, uint64_t deadline) {
    for (;;) {
        if (stopping(c)) return RECV_STOP;
        if (hp_now_ms() >= deadline) return RECV_TIMEOUT;
        int n = (int)recv(c->fd, p, (int)(cap < IO_CHUNK ? cap : IO_CHUNK), 0);
        if (n == 0) c->eof = true;
        if (n >= 0) return n;
        if (!would_block()) {
            c->gone = true;
            return RECV_FAILED;
        }
        wait_io(c, POLLIN, deadline, true);
    }
}

static bool conn_send(conn *c, const char *p, size_t n) {
    uint64_t deadline = hp_now_ms() + SEND_MS;
    bool hurry = false;
    while (n && !c->gone) {
        int k = (int)send(c->fd, p, (int)(n < IO_CHUNK ? n : IO_CHUNK), MSG_NOSIGNAL);
        if (k > 0) {
            p += k;
            n -= (size_t)k;
            if (!hurry) deadline = hp_now_ms() + SEND_MS;
            continue;
        }
        if (!would_block() || hp_now_ms() >= deadline) {
            c->gone = true;
            break;
        }
        if (!hurry && stopping(c)) {
            hurry = true;
            deadline = hp_now_ms() + STOP_SEND_MS;
        }
        // Linux takes data long before it reports the socket as writable. Without this second look the room that was
        // there all the time would count as progress at the deadline, and a client that never reads would stay twice as long.
        uint64_t look = hp_now_ms() + SEND_RETRY_MS;
        wait_io(c, POLLOUT, look < deadline ? look : deadline, !hurry);
    }
    return !c->gone;
}

static void conn_consume(conn *c, size_t n) {
    if (!n) return;
    c->in.n -= n;
    memmove(c->in.p, c->in.p + n, c->in.n + 1);
}

static void conn_close(conn *c) {
    if (c->gone) {
        // nobody will read what is still queued: drop it instead of keeping it in the kernel
        struct linger l = {.l_onoff = 1, .l_linger = 0};
        setsockopt(c->fd, SOL_SOCKET, SO_LINGER, (const char *)&l, sizeof l);
    } else {
        // Closing while input is unread resets the connection, and the client could lose the response.
        char rest[4096];
        uint64_t deadline = hp_now_ms() + LINGER_MS;
        shutdown(c->fd, SHUT_WR);
        while (!c->eof && conn_recv(c, rest, sizeof rest, deadline) > 0) {}
    }
    sock_close(c->fd);
}

// ---- responses ------------------------------------------------------------

typedef struct {
    const char *name, *value;
} field;

struct hp_req {
    conn       *c;
    char       *head;           // the request line and headers, cut into strings
    const char *method;         // as sent, for messages
    const char *target;         // as sent, without the query
    const char *query;          // still encoded
    field       fields[MAX_FIELDS];
    int         n_fields;
    int         minor;          // HTTP/1.<minor>
    bool        keep;           // the connection can take another request
    bool        head_only;      // HEAD: like GET, without the body
    enum { REQ_NEW, REQ_STREAM, REQ_DONE } state;
    hp_buf      body;
    char       *path;
    hp_req_info info;
};

static const char *reason(int status) {
    switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 413: return "Content Too Large";
    case 415: return "Unsupported Media Type";
    case 417: return "Expectation Failed";
    case 422: return "Unprocessable Content";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    case 505: return "HTTP Version Not Supported";
    default: return "Other";
    }
}

static bool start_reply(hp_req *r) {
    if (r->state != REQ_NEW) {
        hp_log(HP_LOG_WARN, "http: a second response to %s %s was ignored", r->method, r->target);
        return false;
    }
    r->state = REQ_DONE;
    if (stopping(r->c)) r->keep = false;
    return true;
}

static void put_head(const hp_req *r, hp_buf *b, int status, const char *type) {
    hp_buf_fmt(b, "HTTP/1.1 %d %s\r\n", status, reason(status));
    if (type) hp_buf_fmt(b, "Content-Type: %s\r\n", type);
    hp_buf_str(b, "Cache-Control: no-store\r\n"
                  "Content-Security-Policy: default-src 'self'; img-src 'self' data: blob:; media-src blob:; frame-ancestors 'none'; "
                  "base-uri 'none'; form-action 'none'\r\n"
                  "Referrer-Policy: no-referrer\r\n"
                  "X-Content-Type-Options: nosniff\r\n");
    if (!r->keep) hp_buf_str(b, "Connection: close\r\n");
}

void hp_reply(hp_req *r, int status, const char *content_type, const void *data, size_t n) {
    if (!start_reply(r)) return;
    bool none = status == 204;      // may have neither a body nor a Content-Length
    hp_buf b = {0};
    put_head(r, &b, status, none ? NULL : content_type);
    if (!none) hp_buf_fmt(&b, "Content-Length: %zu\r\n", n);
    hp_buf_str(&b, "\r\n");
    if (none || r->head_only) n = 0;
    bool together = n <= IO_CHUNK;
    if (together) hp_buf_add(&b, data, n);
    if (conn_send(r->c, b.p, b.n) && !together) conn_send(r->c, data, n);
    hp_buf_free(&b);
}

void hp_reply_json(hp_req *r, int status, const hp_buf *json) {
    hp_reply(r, status, "application/json", hp_buf_cstr(json), json->n);
}

void hp_reply_error(hp_req *r, int status, const char *code, const char *fmt, ...) {
    hp_buf msg = {0}, out = {0};
    va_list ap;
    va_start(ap, fmt);
    hp_buf_vfmt(&msg, fmt, ap);
    va_end(ap);
    hp_jw w = hp_jw_to(&out);
    hp_jw_obj(&w);
    hp_jw_key(&w, "error");
    hp_jw_obj(&w);
    hp_jw_kstr(&w, "code", code);
    hp_jw_kstr(&w, "message", hp_buf_cstr(&msg));
    hp_jw_end(&w);
    hp_jw_end(&w);
    hp_reply_json(r, status, &out);
    hp_buf_free(&msg);
    hp_buf_free(&out);
}

// Answers a request that never reaches the handler. Its body is unread, so the connection has to close.
#define REJECT(r, ...) ((r)->keep = false, hp_reply_error((r), __VA_ARGS__), false)

bool hp_req_gone(hp_req *r) {
    conn *c = r->c;
    // The end of the connection only shows after the bytes before it. Those are the next request: they stay in c->in.
    for (int i = 0; i < 64; i++) {
        if (c->gone || c->eof || stopping(c)) return true;
        if (!r->keep) hp_buf_clear(&c->in);     // there is no next request
        size_t room = MAX_HEAD - c->in.n;
        if (!room) {
            struct pollfd p = {.fd = c->fd};
#ifdef POLLRDHUP
            p.events = POLLRDHUP;
#endif
            return poll(&p, 1, 0) > 0;          // only errors and the end are reported
        }
        hp_buf_reserve(&c->in, room);
        int n = (int)recv(c->fd, c->in.p + c->in.n, (int)room, 0);
        if (n < 0 && would_block()) return false;
        if (n < 0) c->gone = true;
        if (n == 0) c->eof = true;
        if (n > 0) {
            c->in.n += (size_t)n;
            c->in.p[c->in.n] = 0;
        }
    }
    return false;
}

bool hp_sse_begin(hp_req *r) {
    if (!start_reply(r)) return false;
    r->keep = false;
    if (hp_req_gone(r)) return false;
    hp_buf b = {0};
    put_head(r, &b, 200, "text/event-stream");
    hp_buf_str(&b, "\r\n");
    bool ok = conn_send(r->c, b.p, b.n) && !r->head_only;
    hp_buf_free(&b);
    if (ok) r->state = REQ_STREAM;
    return ok;
}

bool hp_sse_send(hp_req *r, const char *json, size_t n) {
    if (r->state != REQ_STREAM || hp_req_gone(r)) return false;
    hp_buf b = {0};
    hp_buf_reserve(&b, n + 8);
    hp_buf_str(&b, "data: ");
    hp_buf_add(&b, json, n);
    hp_buf_str(&b, "\n\n");
    bool ok = conn_send(r->c, b.p, b.n);
    hp_buf_free(&b);
    return ok;
}

bool hp_sse_comment(hp_req *r) {
    return r->state == REQ_STREAM && !hp_req_gone(r) && conn_send(r->c, ":\n\n", 3);
}

void hp_sse_end(hp_req *r) {
    if (r->state != REQ_STREAM) return;
    r->state = REQ_DONE;
    shutdown(r->c->fd, SHUT_WR);    // now, even if the handler still has work to do
}

// ---- requests -------------------------------------------------------------

static bool is_token(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        bool alnum = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        if (!alnum && (!c || !strchr("!#$%&'*+-.^_`|~", c))) return false;
    }
    return n > 0;
}

static int hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Visible ASCII, starts with '/', and every escape is valid and not %00.
static bool is_target(const char *s) {
    if (*s != '/') return false;
    for (; *s; s++) {
        if (*s <= ' ' || *s > '~' || *s == '#') return false;
        if (*s == '%' && (hex(s[1]) < 0 || hex(s[2]) < 0 || (s[1] == '0' && s[2] == '0'))) return false;
    }
    return true;
}

// The next byte of a string that passed is_target.
static char unescape(const char **s, bool plus_is_space) {
    char c = *(*s)++;
    if (c == '+' && plus_is_space) return ' ';
    if (c != '%') return c;
    c = (char)(hex((*s)[0]) << 4 | hex((*s)[1]));
    *s += 2;
    return c;
}

const char *hp_req_header(const hp_req *r, const char *name) {
    for (int i = 0; i < r->n_fields; i++) {
        if (hp_ieq(r->fields[i].name, name)) return r->fields[i].value;
    }
    return NULL;
}

bool hp_req_query(const hp_req *r, const char *key, char *out, size_t cap) {
    if (!cap) return false;
    out[0] = 0;
    for (const char *p = r->query, *end; *p; p = *end ? end + 1 : end) {
        end = p + strcspn(p, "&");
        const char *eq = p + strcspn(p, "=&"), *k = key;
        while (p < eq && *k && unescape(&p, true) == *k) k++;
        if (p < eq || *k) continue;
        size_t n = 0;
        for (p = eq < end ? eq + 1 : end; p < end;) {
            if (n + 1 >= cap) {
                out[0] = 0;
                return false;
            }
            out[n++] = unescape(&p, true);
        }
        out[n] = 0;
        return true;
    }
    return false;
}

// Is `word` in the comma-separated list of any header with this name?
static bool header_has(const hp_req *r, const char *name, const char *word) {
    for (int i = 0; i < r->n_fields; i++) {
        if (!hp_ieq(r->fields[i].name, name)) continue;
        for (const char *p = r->fields[i].value; *p;) {
            char item[32];
            p += strspn(p, ", \t");
            size_t n = strcspn(p, ", \t");
            hp_snprintf(item, sizeof item, "%.*s", (int)(n < sizeof item ? n : sizeof item), p);
            if (hp_ieq(item, word)) return true;
            p += n;
        }
    }
    return false;
}

// Receives everything up to the empty line into r->head. False: close the connection.
static bool read_head(hp_req *r) {
    conn *c = r->c;
    size_t i = 0, line = 0;     // the next byte to look at, the start of its line
    bool skipped = false;
    bool begun = c->in.n > 0;
    uint64_t deadline = hp_now_ms() + (begun ? HEAD_MS : IDLE_MS);
    for (;;) {
        for (; i < c->in.n; i++) {
            unsigned char b = (unsigned char)c->in.p[i];
            bool after_cr = i > line && c->in.p[i - 1] == '\r';
            // A line ends with CR LF and nothing else, or two programs could disagree about where a request ends.
            if (after_cr != (b == '\n') || b == 0x7F || (b < ' ' && b != '\t' && b != '\r' && b != '\n')) {
                return REJECT(r, 400, "bad_request", "This is not a valid HTTP request.");
            }
            if (b != '\n') continue;
            if (i == line + 1) {
                if (line || skipped) {
                    r->head = hp_strndup(c->in.p, i + 1);
                    conn_consume(c, i + 1);
                    return true;
                }
                // some clients send an empty line after a body
                conn_consume(c, 2);
                skipped = true;
                i = (size_t)-1;
                continue;
            }
            line = i + 1;
        }
        if (c->in.n >= MAX_HEAD) return REJECT(r, 431, "headers_too_large", "The request headers are larger than %d bytes.", MAX_HEAD);
        if (begun && !c->in.n) {
            begun = false;
            deadline = hp_now_ms() + IDLE_MS;
        }
        if (!begun) hp_buf_free(&c->in);        // an idle connection holds no buffer
        char chunk[4096];
        size_t room = MAX_HEAD - c->in.n;
        int n = conn_recv(c, chunk, room < sizeof chunk ? room : sizeof chunk, deadline);
        if (n == RECV_TIMEOUT && begun) return REJECT(r, 408, "timeout", "The request headers did not arrive in time.");
        if (n <= 0) return false;
        hp_buf_add(&c->in, chunk, (size_t)n);
        if (!begun) deadline = hp_now_ms() + HEAD_MS;
        begun = true;
    }
}

static bool parse_head(hp_req *r) {
    char *eol = strstr(r->head, "\r\n"), *method = r->head;
    *eol = 0;
    char *target = strchr(method, ' ');
    char *version = target ? strchr(target + 1, ' ') : NULL;
    if (!version || !is_token(method, (size_t)(target - method))) return REJECT(r, 400, "bad_request", "The request line is not valid.");
    *target++ = 0;
    *version++ = 0;
    if (strlen(version) != 8 || !hp_starts(version, "HTTP/") || version[5] < '0' || version[5] > '9' || version[6] != '.' ||
        version[7] < '0' || version[7] > '9') return REJECT(r, 400, "bad_request", "The request line is not valid.");
    if (version[5] != '1') return REJECT(r, 505, "bad_version", "This server speaks HTTP/1.1.");
    if (!is_target(target)) return REJECT(r, 400, "bad_request", "The address of the request is not valid.");
    r->minor = version[7] - '0';
    r->head_only = !strcmp(method, "HEAD");

    // Decoded once and otherwise left alone: "..", "//" and encoded slashes arrive as they are. That is safe only
    // because handlers compare the path with fixed names and never turn it into a file name.
    char *q = strchr(target, '?');
    if (q) *q++ = 0;
    char *d = r->path = hp_alloc(strlen(target) + 1);
    for (const char *s = target; *s;) *d++ = unescape(&s, false);
    r->method = method;
    r->target = target;
    r->query = q ? q : "";

    for (char *p = eol + 2; *p != '\r'; p = eol + 2) {
        eol = strstr(p, "\r\n");
        *eol = 0;
        char *colon = strchr(p, ':');
        // also refuses folded lines and a blank before the colon
        if (!colon || !is_token(p, (size_t)(colon - p))) return REJECT(r, 400, "bad_request", "A request header is not valid.");
        if (r->n_fields == MAX_FIELDS) return REJECT(r, 431, "headers_too_large", "The request has more than %d headers.", MAX_FIELDS);
        *colon = 0;
        char *v = colon + 1, *end = eol;
        v += strspn(v, " \t");
        while (end > v && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        r->fields[r->n_fields++] = (field){p, v};
    }
    r->keep = r->minor >= 1 && !header_has(r, "Connection", "close");
    return true;
}

static bool is_own_address(const char *s, int port) {
    static const char *const names[] = {"127.0.0.1", "localhost"};
    char want[32];
    for (size_t i = 0; i < HP_COUNT(names); i++) {
        hp_snprintf(want, sizeof want, "%s:%d", names[i], port);
        if (hp_ieq(s, want) || (port == 80 && hp_ieq(s, names[i]))) return true;    // clients leave out port 80
    }
    return false;
}

static bool is_json(const char *type) {
    size_t n = type ? strcspn(type, "; \t") : 0;
    char t[32];
    return n < sizeof t && hp_snprintf(t, sizeof t, "%.*s", (int)n, type ? type : "") && hp_ieq(t, "application/json");
}

// The rules in http.h, and how long the body is.
static bool check_head(hp_req *r, size_t *body_len) {
    static const char *const once[] = {"Host", "Origin", "Content-Length", "Content-Type", "Sec-Fetch-Site"};
    static const char *const methods[] = {"GET", "POST", "PUT", "DELETE"};
    const hp_http *s = r->c->s;
    for (size_t i = 0; i < HP_COUNT(once); i++) {
        int n = 0;
        for (int k = 0; k < r->n_fields; k++) n += hp_ieq(r->fields[k].name, once[i]);
        if (n > 1) return REJECT(r, 400, "bad_request", "The request has more than one %s header.", once[i]);
    }
    if (hp_req_header(r, "Transfer-Encoding")) {
        return REJECT(r, 501, "not_supported", "Transfer-Encoding is not supported. Send the body with a Content-Length.");
    }
    size_t len = 0;
    const char *length = hp_req_header(r, "Content-Length");
    if (length) {
        size_t digits = strspn(length, "0123456789");
        if (!digits || length[digits]) return REJECT(r, 400, "bad_request", "The Content-Length is not a number.");
        for (const char *p = length; *p && len <= s->cfg.max_body; p++) {
            size_t v = (size_t)(*p - '0');
            len = len > (SIZE_MAX - v) / 10 ? SIZE_MAX : len * 10 + v;
        }
    }

    const char *host = hp_req_header(r, "Host"), *origin = hp_req_header(r, "Origin"), *site = hp_req_header(r, "Sec-Fetch-Site");
    if (!host) return REJECT(r, 400, "bad_request", "The request has no Host header.");
    if (!is_own_address(host, s->port)) {
        return REJECT(r, 403, "bad_host", "This server only answers at http://127.0.0.1:%d and http://localhost:%d.", s->port, s->port);
    }
    if (origin && !(hp_starts(origin, "http://") && is_own_address(origin + 7, s->port))) {
        return REJECT(r, 403, "bad_origin", "Another website may not use this server.");
    }
    if (site && hp_ieq(site, "cross-site")) {
        // a link on another page may open the admin screen, nothing more
        const char *mode = hp_req_header(r, "Sec-Fetch-Mode"), *dest = hp_req_header(r, "Sec-Fetch-Dest");
        bool link = !strcmp(r->method, "GET") && !strcmp(r->path, "/") && mode && hp_ieq(mode, "navigate") && (!dest || hp_ieq(dest, "document"));
        if (!link) return REJECT(r, 403, "bad_origin", "Another website may not use this server.");
    }

    r->info.method = r->head_only ? "GET" : NULL;
    for (size_t i = 0; i < HP_COUNT(methods); i++) if (!strcmp(r->method, methods[i])) r->info.method = methods[i];
    if (!r->info.method) return REJECT(r, 501, "not_supported", "The method %s is not supported.", r->method);
    const char *expect = r->minor >= 1 ? hp_req_header(r, "Expect") : NULL;
    if (expect && !hp_ieq(expect, "100-continue")) return REJECT(r, 417, "not_supported", "The Expect header is not supported.");
    // Browsers cannot send this type to another site without asking first, and the answer to that is no.
    if (len && strcmp(r->info.method, "GET") != 0 && !is_json(hp_req_header(r, "Content-Type"))) {
        return REJECT(r, 415, "not_json", "The body must be sent as Content-Type: application/json.");
    }
    if (len > s->cfg.max_body) {
        return REJECT(r, 413, "too_large", "The request is larger than the limit of %zu bytes.", s->cfg.max_body);
    }
    *body_len = len;
    return true;
}

static bool read_body(hp_req *r, size_t len) {
    conn *c = r->c;
    hp_buf *b = &r->body;
    size_t have = c->in.n < len ? c->in.n : len;
    hp_buf_add(b, hp_buf_cstr(&c->in), have);
    conn_consume(c, have);
    if (b->n < len && r->minor >= 1 && hp_req_header(r, "Expect")) conn_send(c, "HTTP/1.1 100 Continue\r\n\r\n", 25);
    while (b->n < len) {
        // The buffer grows with what has arrived, not with what was announced.
        size_t want = len - b->n < IO_CHUNK ? len - b->n : IO_CHUNK;
        hp_buf_reserve(b, want);
        int n = conn_recv(c, b->p + b->n, want, hp_now_ms() + IDLE_MS);
        if (n == RECV_TIMEOUT) return REJECT(r, 408, "timeout", "The request body did not arrive in time.");
        if (n <= 0) {
            r->keep = false;
            return false;
        }
        b->n += (size_t)n;
        b->p[b->n] = 0;
    }
    return true;
}

// Handles one request. False: close the connection.
static bool serve(conn *c) {
    const hp_http_cfg *cfg = &c->s->cfg;
    hp_req r = {.c = c, .method = "", .target = "", .query = ""};
    size_t len = 0;
    if (read_head(&r) && parse_head(&r) && check_head(&r, &len) && read_body(&r, len)) {
        r.info.path = r.path;
        r.info.body = hp_buf_cstr(&r.body);
        r.info.body_len = r.body.n;
        cfg->handler(&r, &r.info, cfg->ud);
        if (r.state == REQ_NEW && !hp_req_gone(&r)) {
            hp_log(HP_LOG_ERROR, "http: no response to %s %s", r.method, r.target);
            hp_reply_error(&r, 500, "no_response", "The server has no response to this request. This is a bug.");
        }
    }
    free(r.head);
    free(r.path);
    hp_buf_free(&r.body);
    return r.keep && !c->gone;
}

// ---- server ---------------------------------------------------------------

static void refuse(conn *c) {
    hp_req r = {.c = c, .method = "", .target = ""};
    hp_reply_error(&r, 503, "too_many_connections", "The server already has %d connections. Try again in a moment.", c->s->cfg.max_conns);
}

static void conn_main(void *arg) {
    conn *c = arg;
    hp_http *s = c->s;
    if (c->refuse) refuse(c);
    else while (serve(c)) {}
    conn_close(c);
    hp_buf_free(&c->in);

    // Each thread joins the one that ended before it, so at most one waits to be joined and hp_http_stop
    // knows after joining the last one that no thread is left which could touch s.
    hp_lock(&s->mu);
    hp_thread *before = s->finished;
    s->finished = c->thread;
    if (c->refuse) s->refusing--;
    else s->serving--;
    if (!s->serving && !s->refusing) hp_cond_signal(&s->idle);
    hp_unlock(&s->mu);
    free(c);
    hp_thread_join(before);
}

// The client has sent something: gives the connection its thread.
static void conn_start(hp_http *s, sock fd) {
    conn *c = hp_alloc(sizeof *c);
    c->s = s;
    c->fd = fd;
    hp_lock(&s->mu);    // conn_main reads c->thread under this lock
    c->refuse = s->serving >= s->cfg.max_conns;
    if (c->refuse && !s->refusing) hp_log(HP_LOG_WARN, "http: more than %d connections, refusing new ones", s->cfg.max_conns);
    if (!c->refuse || s->refusing < MAX_REFUSING) c->thread = hp_thread_start(conn_main, c);
    bool started = c->thread != NULL;
    if (started && c->refuse) s->refusing++;
    if (started && !c->refuse) s->serving++;
    hp_unlock(&s->mu);
    if (started) return;
    if (!c->refuse) hp_log(HP_LOG_ERROR, "http: the system has no thread for a new connection, refusing it");
    // closing with unread input would take the answer away again
    char rest[4096];
    for (int i = 0; i < 4 && recv(fd, rest, sizeof rest, 0) > 0; i++) {}
    refuse(c);
    sock_close(fd);
    free(c);
}

// A connection waits here for its first byte. Browsers open some ahead of time, also for any website that asks them to,
// so silent ones cost no thread and never keep others out: the oldest makes room.
static void accept_main(void *arg) {
    hp_http *s = arg;
    int cap = s->cfg.max_conns, n = 0;
    struct pollfd *p = hp_alloc((size_t)(cap + 2) * sizeof *p);    // the listener, the wake socket, the silent connections
    uint64_t *until = hp_alloc((size_t)cap * sizeof *until);
    p[0] = (struct pollfd){.fd = s->listener, .events = POLLIN};
    p[1] = (struct pollfd){.fd = s->wake[0], .events = POLLIN};
    struct pollfd *silent = p + 2;
    for (;;) {
        uint64_t now = hp_now_ms();
        int ready = poll(p, (unsigned)(n + 2), !n ? -1 : until[0] > now ? (int)(until[0] - now) : 0);
        if (hp_atomic_get(&s->stopping)) break;
        if (ready < 0) {
            if (!would_block()) hp_sleep_ms(50);
            continue;
        }
        now = hp_now_ms();
        int kept = 0;
        for (int i = 0; i < n; i++) {
            if (silent[i].revents) conn_start(s, silent[i].fd);
            else if (until[i] <= now) sock_close(silent[i].fd);
            else {
                silent[kept] = silent[i];
                until[kept++] = until[i];
            }
        }
        n = kept;
        if (!p[0].revents) continue;
        sock fd = accept(s->listener, NULL, NULL);
        if (fd == BAD_SOCK) {
            // Without free handles the listener stays readable: wait a little instead of spinning.
            if (!would_block()) hp_sleep_ms(50);
            continue;
        }
        sock_setup(fd);
        if (n == cap) {
            sock_close(silent[0].fd);
            n--;
            memmove(silent, silent + 1, (size_t)n * sizeof *silent);
            memmove(until, until + 1, (size_t)n * sizeof *until);
        }
        silent[n] = (struct pollfd){.fd = fd, .events = POLLIN};
        until[n++] = now + IDLE_MS;
    }
    for (int i = 0; i < n; i++) sock_close(silent[i].fd);
    free(p);
    free(until);
    sock_close(s->listener);
    s->listener = BAD_SOCK;
}

static void http_free(hp_http *s) {
    if (s->listener != BAD_SOCK) sock_close(s->listener);
    if (s->wake[0] != BAD_SOCK) sock_close(s->wake[0]);
    if (s->wake[1] != BAD_SOCK) sock_close(s->wake[1]);
    hp_cond_free(&s->idle);
    hp_mutex_free(&s->mu);
    free(s);
    net_done();
}

hp_http *hp_http_start(const hp_http_cfg *cfg, hp_err *e) {
    if (cfg->port < 0 || cfg->port > 65535) {
        hp_fail(e, "bad_port", "%d is not a port number. Use 1 to 65535.", cfg->port);
        return NULL;
    }
    if (!net_init()) {
        hp_fail(e, "network", "Windows networking could not be started.");
        return NULL;
    }
    hp_http *s = hp_alloc(sizeof *s);
    struct sockaddr_in addr = {0};
    int err = 0;
    s->cfg = *cfg;
    if (s->cfg.max_conns < 1) s->cfg.max_conns = 1;
    s->listener = s->wake[0] = s->wake[1] = BAD_SOCK;
    hp_mutex_init(&s->mu);
    hp_cond_init(&s->idle);
    if (!cfg->port || !is_port_shared(cfg->port, &err)) s->listener = listen_local(cfg->port, &addr, &err);
    if (s->listener == BAD_SOCK) {
        if (is_port_taken(err)) hp_fail(e, "port_in_use", "Port %d is already used by another program or reserved by the system. Close that program or choose another port.", cfg->port);
        else hp_fail(e, "network", "Could not listen on 127.0.0.1:%d (error %d).", cfg->port, err);
        http_free(s);
        return NULL;
    }
    s->port = ntohs(addr.sin_port);
    sock_nonblock(s->listener);
    if (!wake_open(s->wake, &err)) hp_fail(e, "network", "Could not open a local connection (error %d).", err);
    else if (!(s->acceptor = hp_thread_start(accept_main, s))) hp_fail(e, "network", "Could not start a thread.");
    if (!s->acceptor) {
        http_free(s);
        return NULL;
    }
    return s;
}

int hp_http_port(const hp_http *s) {
    return s->port;
}

// Must not be called from a handler: it waits for all of them. From here on hp_req_gone is true and
// hp_sse_send fails, so a handler that looks at either ends soon. A finished answer is still sent.
void hp_http_stop(hp_http *s) {
    if (!s) return;
    hp_atomic_set(&s->stopping, 1);
    sock_close(s->wake[1]);
    s->wake[1] = BAD_SOCK;
    hp_thread_join(s->acceptor);
    hp_lock(&s->mu);
    while (s->serving || s->refusing) hp_cond_wait(&s->idle, &s->mu);
    hp_unlock(&s->mu);
    hp_thread_join(s->finished);
    http_free(s);
}
