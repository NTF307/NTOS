/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Hosted tests for http/: a scripted in-memory server behind struct http_platform, replayed
 * with the response delivered in 1, 2, 7 byte pieces, random pieces, and in one piece. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../http.h"

static int g_checks, g_failed, g_tests, g_tests_failed;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); g_checks++; \
    if (_a != _b) { g_failed++; printf("    FAIL %s:%d: %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)
#define CHECK_STR(a, b) do { g_checks++; if (strcmp((a), (b))) { g_failed++; printf("    FAIL %s:%d: %s == \"%s\" (got \"%s\")\n", __FILE__, __LINE__, #a, (b), (a)); } } while (0)

/* ------------------------------------------------------------ mock server */
#define MAX_CONN 8
struct mconn {
    int open, eof_queued;
    char req[16384]; size_t req_len;
    char out[65536]; size_t out_len, out_pos;
    int served;                     /* requests answered on this connection */
    int stale;                      /* server already closed it: next request sees EOF */
    int close_after;                /* close once `out` drains */
    int stale_after;                /* becomes stale once the client has read the response */
};
struct mock {
    struct mconn c[MAX_CONN];
    int connects, frag;             /* frag: 0 whole, >0 fixed size, -1 random */
    char last_req[16384];           /* the last complete request seen */
    char hosts[MAX_CONN * 8][64]; int nhosts;
    char all_reqs[8][4096]; int nreqs;
    int make_stale;                 /* mark connections stale after one response */
};
static struct mock M;
static unsigned rng_state = 12345;
static unsigned rr(void) { rng_state = rng_state * 1664525u + 1013904223u; return rng_state >> 8; }

static void put(struct mconn *c, const char *s) { size_t n = strlen(s); memcpy(c->out + c->out_len, s, n); c->out_len += n; }
static void putf(struct mconn *c, const char *fmt, const char *a) { char tmp[2048]; snprintf(tmp, sizeof tmp, fmt, a); put(c, tmp); }

static const char *LEN_BODY = "hello world";
static const char *SSE_STREAM =
    ": comment\r\n\r\n"
    "event: message_start\r\ndata: {\"type\":\"message_start\"}\r\n\r\n"
    "data: line one\ndata: line two\n\n"
    "event: ping\r\ndata: {}\r\nid: 42\r\n\r\n"
    "data:no space\r\rdata: lone CR above\n\n"
    "event: content_block_delta\ndata: {\"delta\":{\"text\":\"Hi\"}}\n\n";

static const char *header_of(const char *req, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name);
    for (const char *p = strstr(req, "\r\n"); p; p = strstr(p + 2, "\r\n")) {
        if (!strncmp(p + 2, name, nl) && p[2 + nl] == ':') {
            const char *v = p + 3 + nl; while (*v == ' ') v++;
            size_t n = strcspn(v, "\r"); if (n >= cap) n = cap - 1;
            memcpy(out, v, n); out[n] = 0; return out;
        }
    }
    return 0;
}

/* A complete request is in c->req: produce the response. */
static void serve(struct mconn *c, const char *req)
{
    char method[16], path[256], host[64] = "?", clen[16];
    sscanf(req, "%15s %255s", method, path);
    header_of(req, "Host", host, sizeof host);
    strcpy(M.last_req, req);
    if (M.nreqs < 8) strcpy(M.all_reqs[M.nreqs++], req);
    const char *body = strstr(req, "\r\n\r\n") + 4;
    size_t blen = header_of(req, "Content-Length", clen, sizeof clen) ? (size_t)atoi(clen) : 0;
    char tmp[512];
    c->served++;
    if (!strcmp(path, "/len")) { snprintf(tmp, sizeof tmp, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n\r\n%s", (int)strlen(LEN_BODY), !strcmp(method, "HEAD") ? "" : LEN_BODY); put(c, tmp); }
    else if (!strcmp(path, "/chunked")) put(c, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nWiki\r\n5;ext=1\r\npedia\r\nE\r\n in\r\n\r\nchunks.\r\n0\r\nTrailer: x\r\n\r\n");
    else if (!strcmp(path, "/close")) { put(c, "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nuntil close"); c->close_after = 1; }
    else if (!strcmp(path, "/r301")) put(c, "HTTP/1.1 301 Moved\r\nLocation: /len\r\nContent-Length: 5\r\n\r\nmoved");
    else if (!strcmp(path, "/rrel")) put(c, "HTTP/1.1 302 Found\r\nLocation: len\r\nContent-Length: 0\r\n\r\n");
    else if (!strcmp(path, "/dir/rrel")) put(c, "HTTP/1.1 302 Found\r\nLocation: sibling\r\nContent-Length: 0\r\n\r\n");
    else if (!strcmp(path, "/dir/sibling")) put(c, "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nsib");
    else if (!strcmp(path, "/rabs")) put(c, "HTTP/1.1 302 Found\r\nLocation: http://other.test:8080/len\r\nContent-Length: 0\r\n\r\n");
    else if (!strcmp(path, "/loop")) put(c, "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n");
    else if (!strcmp(path, "/r307")) put(c, "HTTP/1.1 307 Temporary\r\nLocation: /echo\r\nContent-Length: 0\r\n\r\n");
    else if (!strcmp(path, "/r303")) put(c, "HTTP/1.1 303 See Other\r\nLocation: /echo\r\nContent-Length: 0\r\n\r\n");
    else if (!strcmp(path, "/echo")) { snprintf(tmp, sizeof tmp, "HTTP/1.1 200 OK\r\nX-Method: %s\r\nContent-Length: %d\r\n\r\n", method, (int)blen); put(c, tmp); memcpy(c->out + c->out_len, body, blen); c->out_len += blen; }
    else if (!strcmp(path, "/204")) put(c, "HTTP/1.1 204 No Content\r\n\r\n");
    else if (!strcmp(path, "/100")) put(c, "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
    else if (!strcmp(path, "/404")) put(c, "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\n\r\nnot found");
    else if (!strcmp(path, "/sse")) { put(c, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n"); size_t n = strlen(SSE_STREAM), o = 0; while (o < n) { size_t k = 1 + rr() % 40; if (k > n - o) k = n - o; snprintf(tmp, sizeof tmp, "%zx\r\n", k); put(c, tmp); memcpy(c->out + c->out_len, SSE_STREAM + o, k); c->out_len += k; put(c, "\r\n"); o += k; } put(c, "0\r\n\r\n"); }
    else if (!strcmp(path, "/bighead")) { put(c, "HTTP/1.1 200 OK\r\n"); for (int i = 0; i < 300; i++) put(c, "X-Padding: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n"); put(c, "Content-Length: 0\r\n\r\n"); }
    else if (!strcmp(path, "/badstatus")) put(c, "FTP/9 what\r\n\r\n");
    else if (!strcmp(path, "/short")) { put(c, "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n0123456789"); c->close_after = 1; }
    else if (!strcmp(path, "/badchunk")) put(c, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nZZ\r\nxx\r\n");
    else if (!strcmp(path, "/dupcl")) put(c, "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nContent-Length: 4\r\n\r\nabcd");
    else if (!strcmp(path, "/connclose")) { put(c, "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\nhi"); c->close_after = 1; }
    else if (!strcmp(path, "/large")) { size_t n = 50000; snprintf(tmp, sizeof tmp, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", n); put(c, tmp); for (size_t i = 0; i < n; i++) c->out[c->out_len++] = (char)('a' + i % 26); }
    else put(c, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
    (void)host;
    if (M.make_stale) c->stale_after = 1;
}

static void check_request(struct mconn *c)
{
    char *end = strstr(c->req, "\r\n\r\n");
    if (!end) return;
    char clen[16]; size_t head = (size_t)(end - c->req) + 4;
    size_t blen = header_of(c->req, "Content-Length", clen, sizeof clen) ? (size_t)atoi(clen) : 0;
    if (c->req_len < head + blen) return;
    c->req[head + blen] = 0;
    serve(c, c->req);
    c->req_len = 0; c->req[0] = 0;
}

static int m_connect(void *ctx, const char *host, uint16_t port)
{
    (void)ctx;
    for (int i = 0; i < MAX_CONN; i++) if (!M.c[i].open) {
        memset(&M.c[i], 0, sizeof M.c[i]); M.c[i].open = 1; M.connects++;
        snprintf(M.hosts[M.nhosts++ % (MAX_CONN * 8)], 64, "%s:%u", host, port);
        return i;
    }
    return -1;
}
static long m_send(void *ctx, int h, const void *buf, size_t len)
{
    (void)ctx; struct mconn *c = &M.c[h];
    if (!c->open) return -1;
    if (c->stale_after && c->out_pos == c->out_len) c->stale = 1;
    if (c->stale) return (long)len;                       /* accepted into the void; reads will see EOF */
    size_t n = len; if (M.frag > 0 && n > (size_t)M.frag * 3) n = (size_t)M.frag * 3;   /* partial writes too */
    memcpy(c->req + c->req_len, buf, n); c->req_len += n; c->req[c->req_len] = 0;
    check_request(c);
    return (long)n;
}
static long m_recv(void *ctx, int h, void *buf, size_t len)
{
    (void)ctx; struct mconn *c = &M.c[h];
    if (!c->open) return -1;
    if (c->stale) return 0;
    size_t avail = c->out_len - c->out_pos;
    if (avail == 0) return c->close_after ? 0 : -1;       /* nothing to read on a live connection = test bug */
    size_t n = avail < len ? avail : len;
    if (M.frag > 0 && n > (size_t)M.frag) n = (size_t)M.frag;
    else if (M.frag < 0) n = 1 + rr() % n;
    memcpy(buf, c->out + c->out_pos, n); c->out_pos += n;
    return (long)n;
}
static void m_close(void *ctx, int h) { (void)ctx; M.c[h].open = 0; }

static const struct http_platform MOCK = { 0, m_connect, m_recv, m_send, m_close, 0, 0 };

/* ------------------------------------------------------------ helpers */
static struct http_client C;
struct cap { char body[70000]; size_t n; int status; char ctype[64]; char xmethod[16]; int hdr_calls; int abort_after; };
static int cap_hdrs(void *u, const struct http_hdrs *h)
{
    struct cap *c = u; c->status = h->status; c->hdr_calls++;
    const char *t = http_hdr_get(h, "content-type"); snprintf(c->ctype, sizeof c->ctype, "%s", t ? t : "");
    t = http_hdr_get(h, "X-METHOD"); snprintf(c->xmethod, sizeof c->xmethod, "%s", t ? t : "");
    return 0;
}
static int cap_body(void *u, const void *d, size_t n)
{
    struct cap *c = u;
    if (c->n + n < sizeof c->body - 1) { memcpy(c->body + c->n, d, n); c->n += n; c->body[c->n] = 0; }
    if (c->abort_after && (int)c->n >= c->abort_after) return 1;
    return 0;
}
static int get(const char *url, struct cap *cp, const char *method, const char *body, int maxr)
{
    memset(cp, 0, sizeof *cp);
    struct http_request rq = { method, url, 0, 0, body, body ? strlen(body) : 0, maxr };
    struct http_callbacks cb = { cp, cap_hdrs, cap_body };
    return http_request(&C, &rq, &cb);
}
static void fresh(int frag) { memset(&M, 0, sizeof M); M.frag = frag; rng_state = 777; http_init(&C, &MOCK); }

/* ------------------------------------------------------------ tests */
static void t_basic(void)
{
    struct cap c;
    CHECK_EQ(get("http://a.test/len", &c, 0, 0, 0), 0); CHECK_EQ(c.status, 200); CHECK_STR(c.body, "hello world"); CHECK_STR(c.ctype, "text/plain");
    CHECK(strstr(M.last_req, "GET /len HTTP/1.1\r\nHost: a.test\r\n") == M.last_req);
    CHECK(strstr(M.last_req, "Connection: keep-alive")); CHECK(strstr(M.last_req, "User-Agent: NTOS-http"));
    CHECK_EQ(get("http://a.test/chunked", &c, 0, 0, 0), 0); CHECK_STR(c.body, "Wikipedia in\r\n\r\nchunks.");
    CHECK_EQ(get("http://a.test/close", &c, 0, 0, 0), 0); CHECK_STR(c.body, "until close");
    CHECK_EQ(get("http://a.test/204", &c, 0, 0, 0), 0); CHECK_EQ(c.status, 204); CHECK_EQ(c.n, 0);
    CHECK_EQ(get("http://a.test/100", &c, 0, 0, 0), 0); CHECK_EQ(c.status, 200); CHECK_STR(c.body, "ok");
    CHECK_EQ(get("http://a.test/404", &c, 0, 0, 0), 0); CHECK_EQ(c.status, 404); CHECK_STR(c.body, "not found");
    CHECK_EQ(get("http://a.test/len", &c, "HEAD", 0, 0), 0); CHECK_EQ(c.n, 0); CHECK_EQ(c.status, 200);
    CHECK_EQ(get("http://a.test/large", &c, 0, 0, 0), 0); CHECK_EQ(c.n, 50000); CHECK(c.body[26] == 'a' && c.body[49999] == (char)('a' + 49999 % 26));
    CHECK_EQ(get("http://a.test:8080/len?x=1#frag", &c, 0, 0, 0), 0);
    CHECK(strstr(M.last_req, "GET /len?x=1 HTTP/1.1\r\nHost: a.test:8080\r\n") == M.last_req);
    http_close(&C);
}

static void t_post_headers(void)
{
    struct cap c;
    struct http_header hs[] = { { "x-api-key", "secret" }, { "Content-Type", "application/json" }, { "Accept", "text/event-stream" }, { "Content-Length", "999" }, { "Host", "evil" } };
    struct http_request rq = { "POST", "http://a.test/echo", hs, 5, "{\"a\":1}", 7, 0 };
    struct http_callbacks cb = { &c, cap_hdrs, cap_body };
    memset(&c, 0, sizeof c);
    CHECK_EQ(http_request(&C, &rq, &cb), 0);
    CHECK_STR(c.body, "{\"a\":1}"); CHECK_STR(c.xmethod, "POST");
    CHECK(strstr(M.last_req, "POST /echo HTTP/1.1\r\nHost: a.test\r\n") == M.last_req);
    CHECK(strstr(M.last_req, "x-api-key: secret")); CHECK(strstr(M.last_req, "Content-Type: application/json"));
    CHECK(strstr(M.last_req, "Accept: text/event-stream")); CHECK(!strstr(M.last_req, "Accept: */*"));
    CHECK(strstr(M.last_req, "Content-Length: 7\r\n")); CHECK(!strstr(M.last_req, "999")); CHECK(!strstr(M.last_req, "evil"));
    http_close(&C);
}

static void t_header_injection(void)
{
    struct cap c;
    struct http_callbacks cb = { &c, cap_hdrs, cap_body };
    const char *bad_values[] = { "text/plain\r\nCookie: x=1", "text/plain\nX: y", "a\rb", "a\x01" "b", "a\x7f" "b" };
    for (int i = 0; i < 5; i++) {
        struct http_header hs[] = { { "Content-Type", bad_values[i] } };
        struct http_request rq = { "POST", "http://a.test/echo", hs, 1, "x", 1, 0 };
        memset(&c, 0, sizeof c);
        M.last_req[0] = 0;
        CHECK_EQ(http_request(&C, &rq, &cb), HTTP_E_HDR);
        CHECK(M.last_req[0] == 0);                                   /* nothing reached the wire */
    }
    struct http_header names[][1] = { { { "X-A\r\nB", "v" } }, { { "X A", "v" } }, { { "X:A", "v" } }, { { "", "v" } } };
    for (int i = 0; i < 4; i++) {
        struct http_request rq = { "GET", "http://a.test/len", names[i], 1, 0, 0, 0 };
        memset(&c, 0, sizeof c);
        M.last_req[0] = 0;
        CHECK_EQ(http_request(&C, &rq, &cb), HTTP_E_HDR);
        CHECK(M.last_req[0] == 0);
    }
    struct http_header tab[] = { { "X-T", "a\tb" } };                /* TAB is fine in a value */
    struct http_request ok = { "GET", "http://a.test/len", tab, 1, 0, 0, 0 };
    memset(&c, 0, sizeof c);
    CHECK_EQ(http_request(&C, &ok, &cb), 0);
    CHECK(strstr(M.last_req, "X-T: a\tb\r\n"));
    struct http_request badm = { "GET /x HTTP/1.1\r\nX: y\r\n\r\nGET", "http://a.test/len", 0, 0, 0, 0, 0 };
    memset(&c, 0, sizeof c);
    CHECK(http_request(&C, &badm, &cb) < 0);                          /* a method with line breaks never goes out */
    /* the path: line breaks and spaces are percent-encoded, the request line stays one line */
    struct http_request rp = { "GET", "http://a.test/len?q=a b", 0, 0, 0, 0, 0 };
    memset(&c, 0, sizeof c);
    http_request(&C, &rp, &cb);
    CHECK(strstr(M.last_req, "GET /len?q=a%20b HTTP/1.1\r\nHost: a.test\r\n") == M.last_req);
    struct http_request rc = { "GET", "http://a.test/len\r\nX-Evil: 1", 0, 0, 0, 0, 0 };
    memset(&c, 0, sizeof c);
    http_request(&C, &rc, &cb);
    CHECK(strstr(M.last_req, "GET /len%0D%0AX-Evil:%201 HTTP/1.1\r\nHost: a.test\r\n") == M.last_req);
    CHECK(!strstr(M.last_req, "\r\nX-Evil"));
    http_close(&C);
}

static void t_redirects(void)
{
    struct cap c;
    CHECK_EQ(get("http://a.test/r301", &c, 0, 0, 0), 0); CHECK_EQ(c.status, 200); CHECK_STR(c.body, "hello world"); CHECK_EQ(M.connects, 1);   /* kept alive across the hop */
    CHECK_EQ(get("http://a.test/rrel", &c, 0, 0, 0), 0); CHECK_STR(c.body, "hello world");
    CHECK_EQ(get("http://a.test/dir/rrel", &c, 0, 0, 0), 0); CHECK_STR(c.body, "sib");
    int before = M.connects;
    CHECK_EQ(get("http://a.test/rabs", &c, 0, 0, 0), 0); CHECK_STR(c.body, "hello world"); CHECK_EQ(M.connects, before + 1);
    CHECK_STR(M.hosts[M.nhosts - 1], "other.test:8080");
    CHECK_EQ(c.hdr_calls, 1);                                 /* on_headers only for the final response */
    CHECK_EQ(get("http://a.test/loop", &c, 0, 0, 0), HTTP_E_REDIRECT);
    CHECK_EQ(get("http://a.test/loop", &c, 0, 0, 2), HTTP_E_REDIRECT);
    CHECK_EQ(get("http://a.test/r301", &c, 0, 0, -1), 0); CHECK_EQ(c.status, 301); CHECK_STR(c.body, "moved");     /* not followed */
    /* 307 keeps method and body; 303 turns POST into GET without body */
    CHECK_EQ(get("http://a.test/r307", &c, "POST", "payload", 0), 0); CHECK_STR(c.xmethod, "POST"); CHECK_STR(c.body, "payload");
    CHECK_EQ(get("http://a.test/r303", &c, "POST", "payload", 0), 0); CHECK_STR(c.xmethod, "GET"); CHECK_STR(c.body, "");
    CHECK(!strstr(M.last_req, "Content-Length"));
    /* credentials are not forwarded to another origin */
    struct http_header hs[] = { { "Authorization", "Bearer x" }, { "X-Api-Key", "k" }, { "X-Keep", "yes" } };
    struct http_request rq = { "GET", "http://a.test/rabs", hs, 3, 0, 0, 0 };
    struct http_callbacks cb = { &c, cap_hdrs, cap_body };
    memset(&c, 0, sizeof c); M.nreqs = 0;
    CHECK_EQ(http_request(&C, &rq, &cb), 0);
    CHECK(!strstr(M.last_req, "Authorization")); CHECK(!strstr(M.last_req, "X-Api-Key")); CHECK(strstr(M.last_req, "X-Keep: yes"));
    CHECK(strstr(M.all_reqs[0], "Authorization: Bearer x"));  /* but sent to the original host */
    http_close(&C);
}

static void t_keepalive(void)
{
    struct cap c;
    for (int i = 0; i < 4; i++) { CHECK_EQ(get("http://a.test/len", &c, 0, 0, 0), 0); CHECK_STR(c.body, "hello world"); }
    CHECK_EQ(M.connects, 1);
    CHECK_EQ(get("http://a.test/chunked", &c, 0, 0, 0), 0); CHECK_EQ(M.connects, 1);
    CHECK_EQ(get("http://b.test/len", &c, 0, 0, 0), 0); CHECK_EQ(M.connects, 2);              /* other host: new connection */
    CHECK_EQ(get("http://b.test/connclose", &c, 0, 0, 0), 0); CHECK_EQ(get("http://b.test/len", &c, 0, 0, 0), 0); CHECK_EQ(M.connects, 3);
    CHECK_EQ(get("http://b.test/close", &c, 0, 0, 0), 0); CHECK_EQ(get("http://b.test/len", &c, 0, 0, 0), 0); CHECK_EQ(M.connects, 4);
    /* stale kept-alive connection: the server closed it; the client reconnects once and succeeds */
    http_close(&C); M.make_stale = 1; M.connects = 0;
    CHECK_EQ(get("http://a.test/len", &c, 0, 0, 0), 0); CHECK_EQ(M.connects, 1);
    CHECK_EQ(get("http://a.test/len", &c, 0, 0, 0), 0); CHECK_STR(c.body, "hello world"); CHECK_EQ(M.connects, 2);
    http_close(&C);
}

static void t_errors(void)
{
    struct cap c;
    CHECK_EQ(get("ftp://a.test/", &c, 0, 0, 0), HTTP_E_URL);
    CHECK_EQ(get("http:///x", &c, 0, 0, 0), HTTP_E_URL);
    CHECK_EQ(get("http://a.test:99999/", &c, 0, 0, 0), HTTP_E_URL);
    CHECK_EQ(get("http://user@a.test/", &c, 0, 0, 0), HTTP_E_URL);
    CHECK_EQ(get("https://a.test/", &c, 0, 0, 0), HTTP_E_ARG);                                  /* no clock/random in this platform */
    CHECK_EQ(get("http://a.test/bighead", &c, 0, 0, 0), HTTP_E_TOOBIG);
    CHECK_EQ(get("http://a.test/badstatus", &c, 0, 0, 0), HTTP_E_PROTO);
    CHECK_EQ(get("http://a.test/short", &c, 0, 0, 0), HTTP_E_IO); CHECK_EQ(c.n, 10);
    CHECK_EQ(get("http://a.test/badchunk", &c, 0, 0, 0), HTTP_E_PROTO);
    CHECK_EQ(get("http://a.test/dupcl", &c, 0, 0, 0), HTTP_E_PROTO);
    CHECK(strlen(http_error(&C)) > 0);
    /* callback abort */
    memset(&c, 0, sizeof c); c.abort_after = 5;
    struct http_request rq = { "GET", "http://a.test/large", 0, 0, 0, 0, 0 };
    struct http_callbacks cb = { &c, cap_hdrs, cap_body };
    CHECK_EQ(http_request(&C, &rq, &cb), HTTP_E_ABORT);
    /* the client is usable afterwards */
    CHECK_EQ(get("http://a.test/len", &c, 0, 0, 0), 0); CHECK_STR(c.body, "hello world");
    http_close(&C);
}

/* ---- SSE ---- */
struct evlog { char text[4096]; int n; int stop_after; };
static int on_ev(void *u, const struct sse_event *e)
{
    struct evlog *l = u; size_t o = strlen(l->text);
    snprintf(l->text + o, sizeof l->text - o, "[%s|%s|%s]", e->event, e->data, e->id);
    return ++l->n == l->stop_after;
}
static void sse_run(const char *stream, size_t n, size_t piece, struct evlog *l, char *store, size_t cap)
{
    struct sse_parser p; memset(l, 0, sizeof *l);
    sse_init(&p, store, cap, on_ev, l);
    for (size_t o = 0; o < n; ) { size_t k = piece ? piece : n; if (!piece) k = n; if (k > n - o) k = n - o; if (sse_feed(&p, stream + o, k)) break; o += k; }
}
static struct sse_parser *g_sse;
static int sse_body_cb(void *u, const void *d, size_t len) { (void)u; return sse_feed(g_sse, d, len); }

static void t_sse(void)
{
    static char store[1024]; struct evlog l;
    const char *s = SSE_STREAM; size_t n = strlen(s);
    /* the last event id persists across events (spec) */
    for (size_t piece = 0; piece <= 9; piece++) {
        sse_run(s, n, piece, &l, store, sizeof store);
        CHECK_STR(l.text,
            "[message_start|{\"type\":\"message_start\"}|]"
            "[message|line one\nline two|]"
            "[ping|{}|42]"
            "[message|no space|42]"
            "[message|lone CR above|42]"
            "[content_block_delta|{\"delta\":{\"text\":\"Hi\"}}|42]");
    }
    /* BOM, CRLF, empty data, unknown fields, retry, comment-only, trailing incomplete event is not dispatched */
    const char *s2 = "\xEF\xBB\xBF" "retry: 100\r\nfoo: bar\r\n\r\ndata:\r\n\r\ndata: a\r\ndata\r\n\r\ndata: partial";
    sse_run(s2, strlen(s2), 1, &l, store, sizeof store);
    CHECK_STR(l.text, "[message||][message|a\n|]");
    /* oversized events are dropped, the next one still arrives */
    static char tiny[64]; char big[300]; memset(big, 'x', sizeof big); big[299] = 0;
    char stream[512]; snprintf(stream, sizeof stream, "data: %s\n\ndata: ok\n\n", big);
    struct sse_parser p; memset(&l, 0, sizeof l); sse_init(&p, tiny, sizeof tiny, on_ev, &l);
    sse_feed(&p, stream, strlen(stream));
    CHECK_STR(l.text, "[message|ok|]"); CHECK_EQ(p.dropped, 1);
    /* stop request */
    memset(&l, 0, sizeof l); l.stop_after = 2; sse_init(&p, store, sizeof store, on_ev, &l);
    CHECK_EQ(sse_feed(&p, s, n), 1); CHECK_EQ(l.n, 2);
    /* over HTTP: chunked stream cut at arbitrary points, parsed while it arrives */
    struct cap c; (void)c;
    struct evlog hl; memset(&hl, 0, sizeof hl);
    struct sse_parser hp; sse_init(&hp, store, sizeof store, on_ev, &hl);
    g_sse = &hp;
    struct http_request rq = { "GET", "http://a.test/sse", 0, 0, 0, 0, 0 };
    struct http_callbacks cb = { 0, 0, sse_body_cb };
    CHECK_EQ(http_request(&C, &rq, &cb), 0);
    CHECK_STR(hl.text,
        "[message_start|{\"type\":\"message_start\"}|]"
        "[message|line one\nline two|]"
        "[ping|{}|42]"
        "[message|no space|42]"
        "[message|lone CR above|42]"
        "[content_block_delta|{\"delta\":{\"text\":\"Hi\"}}|42]");
    http_close(&C);
}

/* ---- robustness: random garbage responses never crash or hang ---- */
static void t_garbage(void)
{
    struct cap c; int outcomes[2] = {0, 0};
    for (int iter = 0; iter < 3000; iter++) {
        fresh(iter % 5 == 0 ? -1 : iter % 5);
        rng_state = 777u + (unsigned)iter * 7919u;
        /* serve a mutated valid response through the "/len" route by pre-loading the server output */
        struct mconn *mc; (void)mc;
        const char *base[] = {
            "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
            "HTTP/1.1 302 Found\r\nLocation: /len\r\nContent-Length: 0\r\n\r\n",
            "HTTP/1.0 200 OK\r\n\r\nbody",
        };
        char r[256]; strcpy(r, base[rr() % 4]); size_t n = strlen(r);
        for (int k = 0, m = 1 + (int)(rr() % 4); k < m; k++) {
            switch (rr() % 4) { case 0: r[rr() % n] = (char)rr(); break; case 1: n = 1 + rr() % n; break; case 2: r[rr() % n] ^= (char)(1 << (rr() % 8)); break; default: { size_t o = rr() % n; memmove(r + o + 1, r + o, n - o < 200 ? n - o : 0); if (n < 250) n++; r[o] = (char)rr(); } }
        }
        int h = m_connect(0, "g.test", 80); M.c[h].open = 1;
        memcpy(M.c[h].out, r, n); M.c[h].out_len = n; M.c[h].close_after = 1; M.c[h].served = 1;
        /* adopt this connection as the client's kept-alive one so the request goes to it unchanged */
        C.h = h; C.reusable = 1; C.use_tls = 0; C.port = 80; strcpy(C.host, "g.test"); M.c[h].stale = 0;
        M.c[h].req_len = 0;
        struct http_request rq = { "GET", "http://g.test/zzz", 0, 0, 0, 0, 3 };
        struct http_callbacks cb = { &c, cap_hdrs, cap_body }; memset(&c, 0, sizeof c);
        /* the mock would answer with its own 404: prevent that by marking the request as already handled */
        M.c[h].served = 100;
        int rc = http_request(&C, &rq, &cb);
        outcomes[rc == 0]++; if (iter < 3) printf("    garbage dbg rc=%d err=%s\n", rc, http_error(&C));
        http_close(&C);
    }
    printf("    garbage responses: %d accepted, %d rejected, no crash/hang\n", outcomes[1], outcomes[0]);
    CHECK(outcomes[0] > 100);
}

typedef void (*test_fn)(void);
int main(void)
{
    static const struct { const char *name; test_fn fn; } T[] = {
        { "basic", t_basic }, { "post_headers", t_post_headers }, { "header_injection", t_header_injection }, { "redirects", t_redirects },
        { "keepalive", t_keepalive }, { "errors", t_errors }, { "sse", t_sse },
    };
    static const int fr[] = { 0, 1, 2, 7, -1 };
    setvbuf(stdout, 0, _IONBF, 0);
    for (size_t f = 0; f < sizeof fr / sizeof fr[0]; f++) {
        for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
            int f0 = g_failed; fresh(fr[f]);
            g_tests++; T[i].fn();
            if (g_failed != f0) { g_tests_failed++; printf("[ FAIL ] %s (frag=%d)\n", T[i].name, fr[f]); }
        }
        printf("[  OK  ] pass with response fragmentation %s\n", fr[f] == 0 ? "none" : fr[f] < 0 ? "random" : (fr[f] == 1 ? "1 byte" : fr[f] == 2 ? "2 bytes" : "7 bytes"));
    }
    int f0 = g_failed; g_tests++; t_garbage(); if (g_failed != f0) { g_tests_failed++; printf("[ FAIL ] garbage\n"); }
    printf("\nhttp tests: %d passed, %d failed (%d tests), %d checks, %d check failures\n",
           g_tests - g_tests_failed, g_tests_failed, g_tests, g_checks, g_failed);
    return g_failed ? 1 : 0;
}
