/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS HTTP/1.1 client: GET/POST (any method), custom headers, Content-Length and chunked
 * responses, limited redirects, keep-alive, streaming body callbacks, over plain TCP or
 * TLS 1.2 (tls/tls.h). Plus a Server-Sent Events parser (struct sse_parser).
 *
 * Userspace library, freestanding: no malloc, only memcpy/memmove/memset/memcmp/strlen.
 * The caller owns struct http_client (~65 KB with TLS: static or mmap'd).
 * Blocking API; the platform's socket calls decide timeouts. One request at a time per client.
 *
 * Platform: struct http_platform maps to SYS_DNS_RESOLVE/SYS_SOCKET/SYS_CONNECT/SYS_SEND/
 * SYS_RECV/SYS_CLOSE in NTOS apps and to Winsock in the hosted build (host/http_winsock.c).
 */
#ifndef NTOS_HTTP_H
#define NTOS_HTTP_H

#include <stddef.h>
#include <stdint.h>
#include "tls.h"

#define HTTP_BUF       8192      /* I/O + response-header buffer; headers larger than this fail */
#define HTTP_REQ_MAX   4096      /* request head (request line + headers) */
#define HTTP_HOST_MAX  128
#define HTTP_LOC_MAX   1024
#define HTTP_MAX_HDRS  48

enum {
    HTTP_OK = 0,
    HTTP_E_URL = -1,          /* unsupported or malformed URL */
    HTTP_E_CONNECT = -2,      /* DNS / TCP connect failed */
    HTTP_E_TLS = -3,          /* handshake or certificate failure: see http_error() */
    HTTP_E_IO = -4,           /* transport error or connection lost */
    HTTP_E_PROTO = -5,        /* malformed response */
    HTTP_E_TOOBIG = -6,       /* request or response head too large */
    HTTP_E_REDIRECT = -7,     /* too many redirects, bad Location, or https->http downgrade */
    HTTP_E_ABORT = -8,        /* a callback asked to stop */
    HTTP_E_ARG = -9,
    HTTP_E_HDR = -10,         /* a header name or value (or the method, path) holds a control byte: refused, nothing was sent */
};

struct http_platform {
    void *ctx;
    /* Resolve + connect. Returns a connection handle >= 0, or < 0. */
    int  (*connect)(void *ctx, const char *host, uint16_t port);
    /* Blocking receive: >0 bytes, 0 = EOF, <0 error. */
    long (*recv)(void *ctx, int h, void *buf, size_t len);
    /* Blocking send of >0 bytes (may be partial), <=0 error. */
    long (*send)(void *ctx, int h, const void *buf, size_t len);
    void (*close)(void *ctx, int h);
    /* TLS needs these (see struct tls_platform). May be NULL if only http:// is used. */
    uint64_t (*unix_time)(void *ctx);
    int      (*random)(void *ctx, void *buf, size_t len);
};

struct http_header { const char *name; const char *value; };

struct http_hdrs {                      /* parsed response headers; valid only inside on_headers */
    int status;
    int count;
    struct http_header h[HTTP_MAX_HDRS];
};
/* Case-insensitive lookup; NULL if absent. */
const char *http_hdr_get(const struct http_hdrs *h, const char *name);

struct http_request {
    const char *method;                 /* "GET" if NULL */
    const char *url;                    /* http://host[:port]/path?query or https://... */
    const struct http_header *headers;  /* extra headers (Host, Content-Length, Connection are managed) */
    int         nheaders;
    const void *body;                   /* optional */
    size_t      body_len;
    int         max_redirects;          /* 0 = default (5); negative = do not follow */
};

struct http_callbacks {
    void *user;
    /* Called once for the final response (after redirects). Return nonzero to abort. */
    int (*on_headers)(void *user, const struct http_hdrs *hdrs);
    /* Called with each piece of the (de-chunked) body as it arrives. Return nonzero to abort. */
    int (*on_body)(void *user, const void *data, size_t len);
};

struct http_client {
    const struct http_platform *plat;
    struct tls_platform tp;
    int      h;                         /* current connection or -1 */
    int      use_tls;
    char     host[HTTP_HOST_MAX];
    uint16_t port;
    int      reusable;
    int      status;                    /* status of the last final response */
    int      nconnects;                 /* diagnostics: connections opened */
    const char *err;
    size_t   pos, len;
    unsigned char buf[HTTP_BUF];
    char     loc[HTTP_LOC_MAX];
    char     req[HTTP_REQ_MAX];
    struct http_hdrs hdrs;
    struct tls_conn tls;
};

void http_init(struct http_client *c, const struct http_platform *plat);
/* Performs the request. Returns HTTP_OK (c->status holds the HTTP status, including 4xx/5xx)
 * or a negative HTTP_E_*. */
int  http_request(struct http_client *c, const struct http_request *rq, const struct http_callbacks *cb);
/* Close the kept-alive connection (if any). */
void http_close(struct http_client *c);
const char *http_error(const struct http_client *c);

/* ---- Server-Sent Events ---- */
struct sse_event {
    const char *event;                  /* "message" when the stream gave none */
    const char *data;                   /* NUL terminated, lines joined with '\n' */
    size_t      data_len;
    const char *id;                     /* may be "" */
};
struct sse_parser {
    char  *buf;                         /* caller storage: accumulates the data of one event */
    size_t cap;
    size_t data_len;
    int    overflow;                    /* the event being read exceeded cap and will be dropped */
    int    seen_cr, bom_state, state, field;
    unsigned fname_len;
    char   fname[16];
    unsigned ev_len, id_len;
    char   ev_name[48];
    char   ev_id[48];
    int  (*on_event)(void *user, const struct sse_event *ev);
    void  *user;
    unsigned long dropped;              /* events dropped for being too large */
};
/* buf must be at least ~512 bytes; events (data) bigger than cap-line_len are dropped. */
void sse_init(struct sse_parser *p, char *buf, size_t cap, int (*on_event)(void *, const struct sse_event *), void *user);
/* Feed stream bytes in any fragmentation. Returns nonzero if on_event asked to stop. */
int  sse_feed(struct sse_parser *p, const void *data, size_t len);

#endif
