/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* HTTP/1.1 client: see http.h. */
#include <string.h>
#include "http.h"

#define MAX_REDIRECTS_DEFAULT 5

struct url { int https; char host[HTTP_HOST_MAX]; uint16_t port; const char *path; size_t path_len; };

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
static int ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) if (lower(*a) != lower(*b)) return 0;
    return *a == *b;
}
static int istarts(const char *s, const char *prefix)
{
    for (; *prefix; s++, prefix++) if (lower(*s) != lower(*prefix)) return 0;
    return 1;
}
/* does the comma separated token list `v` contain `tok`? */
static int has_token(const char *v, const char *tok)
{
    size_t tl = strlen(tok);
    while (*v) {
        while (*v == ' ' || *v == ',' || *v == '\t') v++;
        size_t n = 0;
        while (v[n] && v[n] != ',' && v[n] != ' ' && v[n] != '\t') n++;
        if (n == tl) { size_t i = 0; while (i < n && lower(v[i]) == tok[i]) i++; if (i == n) return 1; }
        v += n;
    }
    return 0;
}

const char *http_hdr_get(const struct http_hdrs *h, const char *name)
{
    for (int i = 0; i < h->count; i++) if (ieq(h->h[i].name, name)) return h->h[i].value;
    return 0;
}

void http_init(struct http_client *c, const struct http_platform *plat)
{
    memset(c, 0, sizeof *c);
    c->plat = plat; c->h = -1;
}

const char *http_error(const struct http_client *c) { return c->err ? c->err : ""; }

/* ------------------------------------------------------------------ URL */
static int parse_url(const char *u, struct url *o)
{
    memset(o, 0, sizeof *o);
    if (istarts(u, "https://")) { o->https = 1; u += 8; o->port = 443; }
    else if (istarts(u, "http://")) { u += 7; o->port = 80; }
    else return HTTP_E_URL;
    size_t n = 0;
    while (u[n] && u[n] != '/' && u[n] != '?' && u[n] != '#' && u[n] != ':') n++;
    if (n == 0 || n >= sizeof o->host) return HTTP_E_URL;
    for (size_t i = 0; i < n; i++) { if (u[i] == '@' || u[i] == '[' || u[i] <= ' ') return HTTP_E_URL; o->host[i] = lower(u[i]); }
    o->host[n] = 0; u += n;
    if (*u == ':') {
        unsigned p = 0; u++;
        if (*u < '0' || *u > '9') return HTTP_E_URL;
        while (*u >= '0' && *u <= '9') { p = p * 10 + (unsigned)(*u++ - '0'); if (p > 65535) return HTTP_E_URL; }
        if (p == 0) return HTTP_E_URL;
        o->port = (uint16_t)p;
    }
    if (*u && *u != '/' && *u != '?' && *u != '#') return HTTP_E_URL;
    if (*u == '#') u += strlen(u);
    o->path = *u ? u : "/";
    size_t l = strlen(o->path);
    for (size_t i = 0; i < l; i++) {
        if (o->path[i] == '#') { l = i; break; }
    }
    if (o->path[0] == '?') return HTTP_E_URL;
    o->path_len = l;
    return 0;
}

/* ------------------------------------------------------------------ connection I/O */
static long raw_read(struct http_client *c, void *buf, size_t n)
{
    if (c->use_tls) return tls_read(&c->tls, buf, n);
    return c->plat->recv(c->plat->ctx, c->h, buf, n);
}
static int raw_write(struct http_client *c, const void *buf, size_t n)
{
    if (c->use_tls) return tls_write(&c->tls, buf, n) < 0 ? -1 : 0;
    const char *p = buf;
    while (n) {
        long r = c->plat->send(c->plat->ctx, c->h, p, n);
        if (r <= 0) return -1;
        p += r; n -= (size_t)r;
    }
    return 0;
}

static int tp_recv(void *x, void *buf, size_t n) { struct http_client *c = x; long r = c->plat->recv(c->plat->ctx, c->h, buf, n); return r > 2000000000 ? 2000000000 : (int)r; }
static int tp_send(void *x, const void *buf, size_t n) { struct http_client *c = x; long r = c->plat->send(c->plat->ctx, c->h, buf, n); return (int)r; }
static uint64_t tp_time(void *x) { struct http_client *c = x; return c->plat->unix_time ? c->plat->unix_time(c->plat->ctx) : 0; }
static int tp_random(void *x, void *buf, size_t n) { struct http_client *c = x; return c->plat->random ? c->plat->random(c->plat->ctx, buf, n) : -1; }

void http_close(struct http_client *c)
{
    if (c->h >= 0) {
        if (c->use_tls) tls_close(&c->tls);
        c->plat->close(c->plat->ctx, c->h);
    }
    c->h = -1; c->reusable = 0; c->use_tls = 0; c->pos = c->len = 0;
}

static int open_conn(struct http_client *c, const struct url *u)
{
    http_close(c);
    c->h = c->plat->connect(c->plat->ctx, u->host, u->port);
    if (c->h < 0) { c->err = "connect failed"; return HTTP_E_CONNECT; }
    c->nconnects++;
    size_t hl = strlen(u->host);
    memcpy(c->host, u->host, hl + 1); c->port = u->port;
    if (u->https) {
        c->tp.ctx = c; c->tp.recv = tp_recv; c->tp.send = tp_send; c->tp.unix_time = tp_time; c->tp.random = tp_random;
        if (tls_connect(&c->tls, &c->tp, u->host) != 0) {
            c->err = tls_error(&c->tls);
            c->plat->close(c->plat->ctx, c->h); c->h = -1;
            return HTTP_E_TLS;
        }
        c->use_tls = 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ request */
static int append(char *dst, size_t *o, size_t cap, const char *s, size_t n)
{
    if (*o + n > cap) return -1;
    memcpy(dst + *o, s, n); *o += n; return 0;
}
#define APPS(s) append(c->req, &o, sizeof c->req, (s), strlen(s))

/* The request target: bytes that would end or split the line (<= 0x20, 0x7F) are percent-encoded, as browsers do. */
static int append_path(char *dst, size_t *o, size_t cap, const char *s, size_t n)
{
    static const char hx[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch <= 0x20 || ch == 0x7F) {
            char e[3] = { '%', hx[ch >> 4], hx[ch & 15] };
            if (append(dst, o, cap, e, 3)) return -1;
        } else if (append(dst, o, cap, s + i, 1)) return -1;
    }
    return 0;
}

/* A request line or header must not carry bytes that end the line (header injection, request smuggling): no control byte below 0x20
 * except TAB in a value, no 0x7F; a header name is also a token (no space, no colon). */
static int bad_text(const char *s, size_t n, int value)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == 0x7F || (ch < 0x20 && !(value && ch == '\t'))) return 1;
        if (!value && (ch == ' ' || ch == ':')) return 1;
    }
    return 0;
}

static int dropped_on_cross_origin(const char *name)
{
    return ieq(name, "authorization") || ieq(name, "cookie") || ieq(name, "x-api-key") || ieq(name, "proxy-authorization");
}

static int send_request(struct http_client *c, const char *method, const struct url *u, const struct http_request *rq,
                        int send_body, int strip_sensitive)
{
    size_t o = 0;
    char num[24];
    if (bad_text(method, strlen(method), 0) || bad_text(u->host, strlen(u->host), 0)) return HTTP_E_HDR;
    for (int i = 0; i < rq->nheaders; i++)
        if (!rq->headers[i].name || !rq->headers[i].value || !rq->headers[i].name[0] || bad_text(rq->headers[i].name, strlen(rq->headers[i].name), 0)
            || bad_text(rq->headers[i].value, strlen(rq->headers[i].value), 1)) return HTTP_E_HDR;
    if (APPS(method) || APPS(" ") || append_path(c->req, &o, sizeof c->req, u->path, u->path_len) || APPS(" HTTP/1.1\r\nHost: ")
        || APPS(u->host)) return HTTP_E_TOOBIG;
    if (u->port != (u->https ? 443 : 80)) {
        int t = 0; unsigned v = u->port; char tmp[8];
        do { tmp[t++] = (char)('0' + v % 10); v /= 10; } while (v);
        if (APPS(":")) return HTTP_E_TOOBIG;
        while (t) { char ch = tmp[--t]; if (append(c->req, &o, sizeof c->req, &ch, 1)) return HTTP_E_TOOBIG; }
    }
    int have_ua = 0, have_accept = 0;
    for (int i = 0; i < rq->nheaders; i++) {
        const char *n = rq->headers[i].name;
        if (ieq(n, "host") || ieq(n, "content-length") || ieq(n, "connection") || ieq(n, "transfer-encoding")) continue;
        if (strip_sensitive && dropped_on_cross_origin(n)) continue;
        if (ieq(n, "user-agent")) have_ua = 1;
        if (ieq(n, "accept")) have_accept = 1;
        if (APPS("\r\n") || APPS(n) || APPS(": ") || APPS(rq->headers[i].value)) return HTTP_E_TOOBIG;
    }
    if (!have_ua && APPS("\r\nUser-Agent: NTOS-http/1.0")) return HTTP_E_TOOBIG;
    if (!have_accept && APPS("\r\nAccept: */*")) return HTTP_E_TOOBIG;
    if (APPS("\r\nConnection: keep-alive")) return HTTP_E_TOOBIG;
    if (send_body && (rq->body_len || ieq(method, "POST") || ieq(method, "PUT"))) {
        int t = 0; size_t v = rq->body_len; char tmp[24];
        do { tmp[t++] = (char)('0' + v % 10); v /= 10; } while (v);
        int k = 0; while (t) num[k++] = tmp[--t];
        num[k] = 0;
        if (APPS("\r\nContent-Length: ") || APPS(num)) return HTTP_E_TOOBIG;
    }
    if (APPS("\r\n\r\n")) return HTTP_E_TOOBIG;
    if (raw_write(c, c->req, o)) return HTTP_E_IO;
    if (send_body && rq->body_len && raw_write(c, rq->body, rq->body_len)) return HTTP_E_IO;
    return 0;
}

/* ------------------------------------------------------------------ response head */
struct body_info { int chunked, until_close, close_conn, http10; unsigned long long clen; int has_clen; };

/* Read until a complete head is in buf[0..hend). Returns 0, 1 = EOF before any byte, or <0 error. */
static int read_head(struct http_client *c, size_t *hend)
{
    size_t have = c->len - c->pos;
    if (c->pos) memmove(c->buf, c->buf + c->pos, have);
    c->pos = 0; c->len = have;
    size_t scan = 0;
    for (;;) {
        for (; scan + 3 < c->len; scan++)
            if (c->buf[scan] == '\r' && c->buf[scan + 1] == '\n' && c->buf[scan + 2] == '\r' && c->buf[scan + 3] == '\n') {
                *hend = scan + 4; return 0;
            }
        if (c->len == sizeof c->buf) { c->err = "response headers too large"; return HTTP_E_TOOBIG; }
        long r = raw_read(c, c->buf + c->len, sizeof c->buf - c->len);
        if (r < 0) { c->err = c->use_tls ? tls_error(&c->tls) : "receive failed"; return HTTP_E_IO; }
        if (r == 0) { if (c->len == 0) return 1; c->err = "connection closed inside response head"; return HTTP_E_IO; }
        c->len += (size_t)r;
    }
}

static int parse_head(struct http_client *c, size_t hend, struct body_info *bi, int *redirect_loc)
{
    char *p = (char *)c->buf, *end = p + hend - 2;       /* end: the CRLF terminating the last header line */
    memset(bi, 0, sizeof *bi);
    c->hdrs.count = 0; c->hdrs.status = 0; *redirect_loc = 0;
    if (hend < 12 || !istarts(p, "HTTP/1.") || (p[7] != '0' && p[7] != '1') || p[8] != ' ') { c->err = "bad status line"; return HTTP_E_PROTO; }
    bi->http10 = p[7] == '0';
    if (p[9] < '0' || p[9] > '9' || p[10] < '0' || p[10] > '9' || p[11] < '0' || p[11] > '9') { c->err = "bad status code"; return HTTP_E_PROTO; }
    c->hdrs.status = (p[9] - '0') * 100 + (p[10] - '0') * 10 + (p[11] - '0');
    while (p < end && !(p[0] == '\r' && p[1] == '\n')) p++;
    if (p >= end + 0 && p[0] != '\r') return HTTP_E_PROTO;
    p += 2;
    int conn_keep = 0;
    while (p < end) {
        char *le = p; while (le < end && !(le[0] == '\r' && le[1] == '\n')) le++;
        char *colon = p; while (colon < le && *colon != ':') colon++;
        if (colon == le || colon == p || *p == ' ' || *p == '\t') { c->err = "bad header line"; return HTTP_E_PROTO; }
        char *nm = p, *v = colon + 1;
        *colon = 0;
        while (v < le && (*v == ' ' || *v == '\t')) v++;
        char *ve = le; while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
        *ve = 0; if (le < end + 2) *le = 0;
        if (c->hdrs.count < HTTP_MAX_HDRS) { c->hdrs.h[c->hdrs.count].name = nm; c->hdrs.h[c->hdrs.count].value = v; c->hdrs.count++; }
        if (ieq(nm, "content-length")) {
            unsigned long long n = 0; const char *d = v;
            if (!*d) { c->err = "bad Content-Length"; return HTTP_E_PROTO; }
            for (; *d; d++) {
                if (*d < '0' || *d > '9' || n > (~0ull - 9) / 10) { c->err = "bad Content-Length"; return HTTP_E_PROTO; }
                n = n * 10 + (unsigned)(*d - '0');
            }
            if (bi->has_clen && bi->clen != n) { c->err = "conflicting Content-Length"; return HTTP_E_PROTO; }
            bi->has_clen = 1; bi->clen = n;
        } else if (ieq(nm, "transfer-encoding")) {
            if (has_token(v, "chunked")) bi->chunked = 1;
            else if (!ieq(v, "identity")) { c->err = "unsupported Transfer-Encoding"; return HTTP_E_PROTO; }
        } else if (ieq(nm, "connection")) {
            if (has_token(v, "close")) bi->close_conn = 1;
            if (has_token(v, "keep-alive")) conn_keep = 1;
        } else if (ieq(nm, "location")) {
            size_t l = strlen(v);
            if (l >= sizeof c->loc) { c->err = "Location too long"; return HTTP_E_TOOBIG; }
            memcpy(c->loc, v, l + 1); *redirect_loc = 1;
        }
        p = le + 2;
    }
    if (bi->http10 && !conn_keep) bi->close_conn = 1;
    return 0;
}

/* ------------------------------------------------------------------ body */
/* Ensure at least one buffered byte. 1 ok, 0 EOF, <0 error. */
static int fill(struct http_client *c)
{
    if (c->pos < c->len) return 1;
    c->pos = c->len = 0;
    long r = raw_read(c, c->buf, sizeof c->buf);
    if (r < 0) { c->err = c->use_tls ? tls_error(&c->tls) : "receive failed"; return -1; }
    if (r == 0) return 0;
    c->len = (size_t)r;
    return 1;
}

static int deliver(struct http_client *c __attribute__((unused)), const struct http_callbacks *cb, const void *p, size_t n)
{
    if (n && cb && cb->on_body && cb->on_body(cb->user, p, n)) return HTTP_E_ABORT;
    return 0;
}

static int hexval(int ch) { return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1; }

/* Reads (and delivers when cb != NULL) the whole body. Sets *clean when the connection may be reused. */
static int read_body(struct http_client *c, const struct body_info *bi, int no_body, const struct http_callbacks *cb, int *clean)
{
    *clean = 0;
    if (no_body) { *clean = 1; return 0; }
    if (bi->chunked) {
        for (;;) {
            unsigned long long size = 0; int digits = 0, ext = 0;
            for (;;) {                                  /* chunk-size line */
                int r = fill(c);
                if (r <= 0) { c->err = "connection lost in chunked body"; return HTTP_E_IO; }
                int ch = c->buf[c->pos++];
                if (ch == '\n') break;
                if (ch == '\r') continue;
                if (ext) continue;
                int hv = hexval(ch);
                if (hv < 0) { if (ch == ';' || ch == ' ' || ch == '\t') { ext = 1; continue; } c->err = "bad chunk size"; return HTTP_E_PROTO; }
                if (++digits > 15) { c->err = "chunk too large"; return HTTP_E_PROTO; }
                size = size * 16 + (unsigned)hv;
            }
            if (!digits) { c->err = "bad chunk size"; return HTTP_E_PROTO; }
            if (size == 0) {                            /* trailers until empty line */
                int linelen = 0;
                for (;;) {
                    int r = fill(c);
                    if (r <= 0) { c->err = "connection lost in trailers"; return HTTP_E_IO; }
                    int ch = c->buf[c->pos++];
                    if (ch == '\n') { if (linelen == 0) break; linelen = 0; }
                    else if (ch != '\r') linelen++;
                }
                *clean = 1; return 0;
            }
            while (size) {
                int r = fill(c);
                if (r <= 0) { c->err = "connection lost in chunked body"; return HTTP_E_IO; }
                size_t take = c->len - c->pos; if (take > size) take = (size_t)size;
                int e = deliver(c, cb, c->buf + c->pos, take);
                c->pos += take; size -= take;
                if (e) return e;
            }
            for (int i = 0; i < 2; ) {                  /* CRLF after the chunk data */
                int r = fill(c);
                if (r <= 0) { c->err = "connection lost in chunked body"; return HTTP_E_IO; }
                int ch = c->buf[c->pos++];
                if (ch == '\r' && i == 0) i = 1; else if (ch == '\n') i = 2; else { c->err = "bad chunk terminator"; return HTTP_E_PROTO; }
            }
        }
    }
    if (bi->has_clen) {
        unsigned long long left = bi->clen;
        while (left) {
            int r = fill(c);
            if (r <= 0) { c->err = "connection lost: body shorter than Content-Length"; return HTTP_E_IO; }
            size_t take = c->len - c->pos; if (take > left) take = (size_t)left;
            int e = deliver(c, cb, c->buf + c->pos, take);
            c->pos += take; left -= take;
            if (e) return e;
        }
        *clean = 1; return 0;
    }
    for (;;) {                                           /* until close */
        int r = fill(c);
        if (r < 0) return HTTP_E_IO;
        if (r == 0) return 0;
        int e = deliver(c, cb, c->buf + c->pos, c->len - c->pos);
        c->pos = c->len;
        if (e) return e;
    }
}

/* ------------------------------------------------------------------ redirects */
static int is_redirect(int s) { return s == 301 || s == 302 || s == 303 || s == 307 || s == 308; }

/* Resolve `loc` against `base` into `out` (HTTP_LOC_MAX). */
static int resolve(const struct url *base, const char *loc, char *out, size_t cap)
{
    size_t o = 0, l = strlen(loc);
    if (istarts(loc, "http://") || istarts(loc, "https://")) { if (l >= cap) return -1; memcpy(out, loc, l + 1); return 0; }
    const char *scheme = base->https ? "https://" : "http://";
    size_t sl = strlen(scheme), hl = strlen(base->host);
    if (loc[0] == '/' && loc[1] == '/') {              /* scheme-relative */
        if (sl + l - 2 + 1 > cap) return -1;
        memcpy(out, scheme, sl); memcpy(out + sl, loc + 2, l - 1); return 0;
    }
    if (sl + hl + 8 > cap) return -1;
    memcpy(out, scheme, sl); o = sl; memcpy(out + o, base->host, hl); o += hl;
    if (base->port != (base->https ? 443 : 80)) {
        out[o++] = ':'; char tmp[8]; int t = 0; unsigned v = base->port;
        do { tmp[t++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (t) out[o++] = tmp[--t];
    }
    if (loc[0] == '/') { if (o + l + 1 > cap) return -1; memcpy(out + o, loc, l + 1); return 0; }
    /* relative path: replace the last segment of the base path */
    size_t dir = 0;
    for (size_t i = 0; i < base->path_len && base->path[i] != '?'; i++) if (base->path[i] == '/') dir = i + 1;
    if (o + dir + l + 2 > cap) return -1;
    if (dir == 0) out[o++] = '/'; else { memcpy(out + o, base->path, dir); o += dir; }
    memcpy(out + o, loc, l + 1);
    return 0;
}

/* ------------------------------------------------------------------ public */
int http_request(struct http_client *c, const struct http_request *rq, const struct http_callbacks *cb)
{
    if (!rq || !rq->url) return HTTP_E_ARG;
    char cur_url[HTTP_LOC_MAX];
    size_t ul = strlen(rq->url);
    if (ul >= sizeof cur_url) return HTTP_E_URL;
    memcpy(cur_url, rq->url, ul + 1);
    char method[16];
    const char *m = rq->method ? rq->method : "GET";
    if (strlen(m) >= sizeof method) return HTTP_E_ARG;
    memcpy(method, m, strlen(m) + 1);
    int send_body = 1, strip = 0;
    int max_redir = rq->max_redirects == 0 ? MAX_REDIRECTS_DEFAULT : rq->max_redirects < 0 ? 0 : rq->max_redirects;
    int first_https = -1;
    c->err = 0;

    for (int hop = 0;; hop++) {
        struct url u;
        int e = parse_url(cur_url, &u);
        if (e) { c->err = "unsupported or malformed URL"; return e; }
        if (first_https < 0) first_https = u.https;
        else if (first_https && !u.https) { c->err = "refusing https to http redirect"; return HTTP_E_REDIRECT; }
        if (u.https && !c->plat->unix_time) { c->err = "https needs a clock and random source"; return HTTP_E_ARG; }

        int reuse = c->h >= 0 && c->reusable && c->use_tls == u.https && c->port == u.port && ieq(c->host, u.host);
        int attempt = 0;
        struct body_info bi; int has_loc = 0;
        size_t hend = 0;
        for (;;) {                                       /* at most one retry on a stale kept-alive connection */
            if (!reuse) { e = open_conn(c, &u); if (e) return e; }
            e = send_request(c, method, &u, rq, send_body, strip);
            int rh = 0;
            if (!e) {
                for (;;) {                               /* skip 1xx interim responses */
                    rh = read_head(c, &hend);
                    if (rh) break;
                    e = parse_head(c, hend, &bi, &has_loc);
                    if (e) { http_close(c); return e; }
                    if (c->hdrs.status >= 100 && c->hdrs.status < 200 && c->hdrs.status != 101) { c->pos = hend; continue; }
                    break;
                }
            }
            if (e || rh) {
                int stale = reuse && attempt == 0 && (e == HTTP_E_IO || rh == 1 || rh == HTTP_E_IO);
                http_close(c);
                if (stale) { attempt = 1; reuse = 0; c->err = 0; continue; }
                if (rh == 1) { c->err = "connection closed before response"; return HTTP_E_IO; }
                return e ? e : rh;
            }
            c->pos = hend;
            break;
        }
        c->hdrs.count = c->hdrs.count;                    /* parsed in place; headers live in buf[0..hend) */
        c->status = c->hdrs.status;
        int no_body = ieq(method, "HEAD") || c->status == 204 || c->status == 304;
        int redirecting = is_redirect(c->status) && has_loc && max_redir > 0 && hop < max_redir;
        if (is_redirect(c->status) && has_loc && !redirecting && max_redir > 0) { http_close(c); c->err = "too many redirects"; return HTTP_E_REDIRECT; }
        if (!bi.chunked && !bi.has_clen && !no_body) bi.until_close = 1;

        int clean = 0;
        if (redirecting) {
            /* read the body of the redirect response without delivering it (bounded) */
            struct http_callbacks none = {0, 0, 0};
            e = read_body(c, &bi, no_body, &none, &clean);
            if (e || !clean || bi.close_conn) { http_close(c); if (e) return e; } else c->reusable = 1;
            char next[HTTP_LOC_MAX];
            if (resolve(&u, c->loc, next, sizeof next)) { c->err = "bad Location"; return HTTP_E_REDIRECT; }
            struct url nu;
            if (parse_url(next, &nu)) { c->err = "bad Location"; return HTTP_E_REDIRECT; }
            if (c->status == 303 || ((c->status == 301 || c->status == 302) && !ieq(method, "GET") && !ieq(method, "HEAD"))) {
                if (!ieq(method, "HEAD")) { memcpy(method, "GET", 4); }
                send_body = 0;
            }
            if (nu.port != u.port || !ieq(nu.host, u.host) || nu.https != u.https) strip = 1;
            memcpy(cur_url, next, strlen(next) + 1);
            continue;
        }

        if (cb && cb->on_headers) {
            if (cb->on_headers(cb->user, &c->hdrs)) { http_close(c); return HTTP_E_ABORT; }
        }
        e = read_body(c, &bi, no_body, cb, &clean);
        if (e) { http_close(c); return e; }
        if (clean && !bi.close_conn) c->reusable = 1; else http_close(c);
        return HTTP_OK;
    }
}

/* ------------------------------------------------------------------ Server-Sent Events */
enum { SSE_NAME, SSE_VALUE_START, SSE_VALUE };
enum { F_IGNORE, F_DATA, F_EVENT, F_ID };

void sse_init(struct sse_parser *p, char *buf, size_t cap, int (*on_event)(void *, const struct sse_event *), void *user)
{
    memset(p, 0, sizeof *p);
    p->buf = buf; p->cap = cap; p->on_event = on_event; p->user = user;
}

static int sse_dispatch(struct sse_parser *p)
{
    int stop = 0;
    if (p->data_len > 0 && !p->overflow) {
        size_t n = p->data_len - 1;                      /* drop the trailing '\n' */
        p->buf[n] = 0;
        p->ev_name[p->ev_len] = 0; p->ev_id[p->id_len] = 0;
        struct sse_event ev = { p->ev_len ? p->ev_name : "message", p->buf, n, p->ev_id };
        stop = p->on_event(p->user, &ev);
    } else if (p->overflow) p->dropped++;
    p->data_len = 0; p->ev_len = 0; p->overflow = 0;
    return stop;
}

static void sse_field_start(struct sse_parser *p)
{
    static const char *names[] = { "data", "event", "id" };
    static const int ids[] = { F_DATA, F_EVENT, F_ID };
    p->field = F_IGNORE;
    for (int i = 0; i < 3; i++) {
        size_t l = strlen(names[i]);
        if (p->fname_len == l && memcmp(p->fname, names[i], l) == 0) p->field = ids[i];
    }
    if (p->field == F_EVENT) p->ev_len = 0;
    if (p->field == F_ID) p->id_len = 0;
}

static void sse_end_line(struct sse_parser *p, int *stop)
{
    if (p->state == SSE_NAME && p->fname_len > 0 && p->fname_len <= sizeof p->fname) sse_field_start(p);   /* bare field name: empty value */
    if (p->state == SSE_NAME && p->fname_len == 0) { if (sse_dispatch(p)) *stop = 1; }
    else if (p->field == F_DATA && !p->overflow) {
        if (p->data_len + 1 + 1 > p->cap) p->overflow = 1; else p->buf[p->data_len++] = '\n';
    }
    p->state = SSE_NAME; p->fname_len = 0; p->field = F_IGNORE;
}

int sse_feed(struct sse_parser *p, const void *data, size_t len)
{
    const unsigned char *s = data;
    int stop = 0;
    for (size_t i = 0; i < len && !stop; i++) {
        unsigned char ch = s[i];
        if (p->bom_state < 3) {                           /* skip a UTF-8 BOM at stream start */
            static const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };
            if (ch == bom[p->bom_state]) { p->bom_state++; continue; }
            if (p->bom_state) { p->bom_state = 3; } else p->bom_state = 3;
        }
        if (p->seen_cr) { p->seen_cr = 0; if (ch == '\n') continue; }
        if (ch == '\r' || ch == '\n') { if (ch == '\r') p->seen_cr = 1; sse_end_line(p, &stop); continue; }
        switch (p->state) {
        case SSE_NAME:
            if (ch == ':') {
                if (p->fname_len == 0) { p->field = F_IGNORE; p->state = SSE_VALUE; p->fname_len = 1; /* comment line */ p->fname[0] = ':'; break; }
                sse_field_start(p); p->state = SSE_VALUE_START;
            } else if (p->fname_len < sizeof p->fname) p->fname[p->fname_len++] = (char)ch;
            else p->fname_len = sizeof p->fname + 1;      /* too long: unknown field */
            break;
        case SSE_VALUE_START:
            p->state = SSE_VALUE;
            if (ch == ' ') break;
            /* fall through */
        case SSE_VALUE:
            if (p->field == F_DATA) { if (!p->overflow) { if (p->data_len + 2 >= p->cap) p->overflow = 1; else p->buf[p->data_len++] = (char)ch; } }
            else if (p->field == F_EVENT) { if (p->ev_len < sizeof p->ev_name - 1) p->ev_name[p->ev_len++] = (char)ch; }
            else if (p->field == F_ID) { if (p->id_len < sizeof p->ev_id - 1) p->ev_id[p->id_len++] = (char)ch; }
            break;
        }
    }
    return stop;
}
