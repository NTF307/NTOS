/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* browser: OS glue. A worker thread (256 KiB stack) runs fetch, parse, style and layout (browser/page.c) over the HTTP
 * client; the main thread owns the window, painting and events. They talk through one mailbox: the newest job wins
 * (a new navigation abandons the load in flight) and finished layouts come back through a small result queue.
 *
 *   browser [url]
 */
#include <ntos.h>
#include <ntos_net.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "browser.h"
#include "../../browser/url.h"
#include "../../browser/form.h"
#include "../../browser/mem.h"
#include "../../browser/pdf.h"
#include "http.h"
#include "../../gui/app/ntos_app.h"

#define WORKER_STACK (256 * 1024)
#define RECV_TIMEOUT_MS 30000
#define QMAX 8

enum { J_NONE = 0, J_NAV, J_RELAYOUT, J_DOWNLOAD, J_TOGGLE };

#define POST_MAX (B_FORM_UPLOAD_MAX + 262144)             /* a form with files: 16 MB of them plus the other fields */
struct job { int kind; char url[B_URL_MAX]; int w, h; uint32_t gen, node; int post; size_t blen; char ctype[128]; char *body; };    /* body: malloc'd; the worker frees it */

static ntos_mutex mx;
static struct job pending;                              /* newest request, guarded by mx */
static volatile uint32_t wake;                          /* futex word: bumped for every new job */
static volatile int cancel_flag;                        /* abandon the load in flight */
static struct br_event q[QMAX];                         /* results for the UI, guarded by mx */
static int qn;
static int worker_started;

static struct http_client client;                       /* ~65 KB, static (not on a stack) */
static struct http_platform plat;

static void *m_alloc(void *c, size_t n) { (void)c; return malloc(n); }
static void m_free(void *c, void *p) { (void)c; free(p); }
static const struct b_mem MEM = { 0, m_alloc, m_free };

void br_qpush(const struct br_event *ev);
static void qpush(struct br_event *ev) { br_qpush(ev); }
void br_qpush(const struct br_event *ev)
{
    ntos_mutex_lock(&mx);
    if (qn == QMAX) {                                   /* UI is behind: drop the oldest result */
        if (q[0].lay) { b_layout_free(q[0].lay); free(q[0].lay); }
        if (q[0].pg) b_page_unref(q[0].pg);
        free(q[0].blob);
        memmove(&q[0], &q[1], sizeof q[0] * (QMAX - 1));
        qn--;
    }
    q[qn++] = *ev;
    ntos_mutex_unlock(&mx);
}

/* ---- worker side ------------------------------------------------------------------------------------------------ */
static int should_cancel(void)
{
    if (cancel_flag) return 1;
    int c;
    ntos_mutex_lock(&mx);
    c = pending.kind == J_NAV;
    ntos_mutex_unlock(&mx);
    return c;
}

static long w_recv(void *ctx, int h, void *buf, size_t len)
{
    (void)ctx;
    uint64_t t0 = sys_time_ms();
    for (;;) {
        if (should_cancel()) return -NTOS_EIO;
        struct ntos_pollfd p = { h, NTOS_POLLIN, 0 };
        int r = sys_poll(&p, 1, 50);
        if (r < 0) return r;
        if (r > 0) return sys_recv(h, buf, len, 0);
        if (sys_time_ms() - t0 >= RECV_TIMEOUT_MS) return -NTOS_ETIMEDOUT;
    }
}

struct gctx { struct b_resp *r; size_t max, cap; int big; };
static volatile unsigned long dl_got, dl_total;         /* progress of the download in flight (worker writes, UI reads) */
static volatile int dl_active;

/* A download is streamed to /disk/NAME.part while it arrives (no RAM buffer, so any size that fits on the disk) and renamed to NAME at the end.
 * A failed or cancelled one leaves the .part file and is remembered (<part>.url): fetching the same URL again resumes it with a Range request
 * (If-Range: the ETag seen the first time, so a changed file starts over). */
struct dlstate {
    int on, fd, discard, werr, resumed;
    unsigned long offset;                               /* bytes already in the .part file (the Range start asked for) */
    char url[B_URL_MAX];                                /* the request in flight (after redirects) */
    char orig[B_URL_MAX];                               /* what the user asked for (the key of the .part.url file) */
    char dir[8], fin[96], part[104], etag[96];
};
static struct dlstate dls;
static uint8_t dlbuf[32768];                            /* writes go out in big pieces: a floppy or USB stick is slow per call */
static size_t dlfill;

static int dl_flush(void)
{
    size_t put = 0;
    while (put < dlfill && dls.fd >= 0) {
        long w = sys_write(dls.fd, dlbuf + put, dlfill - put);
        if (w <= 0) { dls.werr = w < 0 ? (int)w : -NTOS_ENOSPC; dlfill = 0; return 1; }
        put += (size_t)w;
    }
    dlfill = 0;
    return 0;
}
/* Next to NAME.part sits NAME.part.url: the URL, the final path and the ETag (3 lines). It is what makes a half file resumable, also after a reboot:
 * a download of the same URL finds it by scanning /disk. Both files go away when the download is saved or dropped. */
static void dl_state_write(void)
{
    static char buf[B_URL_MAX + 256];
    char p[120];
    snprintf(p, sizeof p, "%s.url", dls.part);
    int fd = sys_open(p, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
    if (fd < 0) return;
    int n = snprintf(buf, sizeof buf, "%s\n%s\n%s\n", dls.orig, dls.fin, dls.etag);
    if (n > 0 && (size_t)n < sizeof buf) sys_write(fd, buf, (size_t)n);
    sys_close(fd);
}

static void dl_drop(const char *part)                   /* the half file and its state */
{
    char p[120];
    snprintf(p, sizeof p, "%s.url", part);
    sys_unlink(part);
    sys_unlink(p);
}

/* the half file of this URL left by an earlier try (this boot or an earlier one): fills dls.fin / etag / offset */
static int dl_state_find(const char *url)
{
    static char buf[B_URL_MAX + 256];
    struct ntos_stat st;
    int dfd = sys_open(dls.dir, NTOS_O_READ);
    if (dfd < 0) return 0;
    struct ntos_dirent de[8];
    int found = 0, k;
    while (!found && (k = sys_readdir(dfd, de, 8)) > 0) {
        for (int i = 0; i < k && !found; i++) {
            size_t nl = strlen(de[i].name);
            if (nl < 10 || strcmp(de[i].name + nl - 9, ".part.url")) continue;
            char sp[120], pp[120];
            snprintf(sp, sizeof sp, "%s/%s", dls.dir, de[i].name);
            int fd = sys_open(sp, NTOS_O_READ);
            if (fd < 0) continue;
            long n = sys_read(fd, buf, sizeof buf - 1);
            sys_close(fd);
            if (n <= 0) continue;
            buf[n] = 0;
            char *l2 = strchr(buf, 10), *l3 = l2 ? strchr(l2 + 1, 10) : 0;
            if (!l2 || !l3) continue;
            *l2 = 0; *l3 = 0;
            if (strcmp(buf, url)) continue;
            snprintf(pp, sizeof pp, "%s", sp);
            pp[strlen(pp) - 4] = 0;                                         /* NAME.part */
            if (sys_stat(pp, &st) != 0 || st.size == 0) continue;
            snprintf(dls.fin, sizeof dls.fin, "%s", pp);                                      /* the final path comes from the file name, never from the (untrusted) content */
            dls.fin[strlen(dls.fin) - 5] = 0;                                    /* NAME */
            snprintf(dls.etag, sizeof dls.etag, "%s", l3 + 1);
            for (char *e = dls.etag; *e; e++) if (*e == 10) *e = 0;
            dls.offset = (unsigned long)st.size;
            found = 1;
        }
    }
    sys_close(dfd);
    return found;
}

static int dl_open(struct b_resp *r, const struct http_hdrs *h)
{
    struct ntos_stat st;
    const char *v;
    int partial = 0;
    unsigned long clen = 0, total = 0;
    if ((v = http_hdr_get(h, "content-length"))) for (; *v >= '0' && *v <= '9'; v++) clen = clen * 10 + (unsigned long)(*v - '0');
    total = clen;
    if (h->status == 206 && dls.offset && (v = http_hdr_get(h, "content-range"))) {          /* "bytes S-E/T" */
        unsigned long s0 = 0, t = 0;
        if (!strncmp(v, "bytes ", 6)) v += 6;
        for (; *v >= '0' && *v <= '9'; v++) s0 = s0 * 10 + (unsigned long)(*v - '0');
        while (*v && *v != '/') v++;
        if (*v == '/') for (v++; *v >= '0' && *v <= '9'; v++) t = t * 10 + (unsigned long)(*v - '0');
        if (s0 == dls.offset) { partial = 1; total = t ? t : dls.offset + clen; }
    }
    if (!partial) dls.offset = 0;                                       /* a full answer: start the file over */
    if ((v = http_hdr_get(h, "etag"))) snprintf(dls.etag, sizeof dls.etag, "%s", v); else if (!partial) dls.etag[0] = 0;
    if (!dls.fin[0]) {                                                  /* name: Content-Disposition, else the URL; never overwrite a file */
        char name[48];
        b_download_name(r->disp, dls.url, name, sizeof name);
        snprintf(dls.fin, sizeof dls.fin, "%s/%s", dls.dir, name);
        for (int i = 1; i < 100; i++) {
            snprintf(dls.part, sizeof dls.part, "%s.part", dls.fin);
            if (sys_stat(dls.fin, &st) != 0 && sys_stat(dls.part, &st) != 0) break;
            snprintf(dls.fin, sizeof dls.fin, "%s/%d-%s", dls.dir, i, name);
        }
    }
    snprintf(dls.part, sizeof dls.part, "%s.part", dls.fin);
    dls.fd = sys_open(dls.part, NTOS_O_WRITE | NTOS_O_CREATE | (partial ? NTOS_O_APPEND : NTOS_O_TRUNC));
    if (dls.fd < 0) { dls.werr = dls.fd; return 1; }
    dls.resumed = partial;
    dl_got = dls.offset;
    dl_total = total;
    dl_state_write();
    return 0;
}

static int g_headers(void *u, const struct http_hdrs *h)
{
    struct gctx *g = u;
    const char *v;
    g->r->status = h->status;
    for (int i = 0; i < h->count && g->r->nset < 6; i++)
        if (b_streq_ci(h->h[i].name, "set-cookie")) snprintf(g->r->set_cookie[g->r->nset++], sizeof g->r->set_cookie[0], "%s", h->h[i].value);
    if ((v = http_hdr_get(h, "content-type"))) snprintf(g->r->ctype, sizeof g->r->ctype, "%s", v);
    if ((v = http_hdr_get(h, "content-disposition"))) snprintf(g->r->disp, sizeof g->r->disp, "%s", v);
    if ((v = http_hdr_get(h, "content-encoding"))) snprintf(g->r->encoding, sizeof g->r->encoding, "%s", v);
    if ((v = http_hdr_get(h, "location"))) snprintf(g->r->location, sizeof g->r->location, "%s", v);
    if (dls.on) {
        if (h->status >= 200 && h->status < 300) return dl_open(g->r, h);
        dls.discard = 1;                                                /* redirects and errors: the body is not saved */
        return 0;
    }
    if (dl_active && (v = http_hdr_get(h, "content-length"))) {
        unsigned long t = 0;
        for (; *v >= '0' && *v <= '9'; v++) t = t * 10 + (unsigned long)(*v - '0');
        dl_total = t;
    }
    return 0;
}

static int g_body(void *u, const void *d, size_t n)
{
    struct gctx *g = u;
    struct b_resp *r = g->r;
    if (dls.on) {
        if (dls.discard || dls.fd < 0) return 0;
        const uint8_t *p = d;
        for (size_t left = n; left;) {
            size_t c = sizeof dlbuf - dlfill < left ? sizeof dlbuf - dlfill : left;
            memcpy(dlbuf + dlfill, p, c);
            dlfill += c; p += c; left -= c;
            if (dlfill == sizeof dlbuf && dl_flush()) return 1;
        }
        dl_got += (unsigned long)n;
        return 0;
    }
    if (r->len + n > g->max) { g->big = 1; return 1; }
    if (r->len + n + 1 > g->cap) {
        size_t nc = g->cap ? g->cap * 2 : 16384;
        while (nc < r->len + n + 1) nc *= 2;
        uint8_t *nb = malloc(nc);
        if (!nb) { g->big = 1; return 1; }
        if (r->len) memcpy(nb, r->data, r->len);
        free(r->data);
        r->data = nb; g->cap = nc;
    }
    memcpy(r->data + r->len, d, n);
    r->len += n;
    r->data[r->len] = 0;
    if (dl_active) dl_got = (unsigned long)r->len;
    return 0;
}

/* file: URLs are read through the VFS; the content type comes from the extension */
static const char *ctype_for(const char *path)
{
    static const struct { const char *ext, *type; } T[] = {
        { "html", "text/html" }, { "htm", "text/html" }, { "xhtml", "text/html" }, { "css", "text/css" },
        { "png", "image/png" }, { "jpg", "image/jpeg" }, { "jpeg", "image/jpeg" }, { "bmp", "image/bmp" }, { "gif", "image/gif" }, { "webp", "image/webp" },
        { "txt", "text/plain" }, { "md", "text/plain" }, { "c", "text/plain" }, { "h", "text/plain" }, { "py", "text/plain" },
        { "log", "text/plain" }, { "ini", "text/plain" }, { "cfg", "text/plain" }, { "json", "text/plain" }, { "csv", "text/plain" },
    };
    const char *dot = strrchr(path, '.'), *sl = strrchr(path, '/');
    if (!dot || (sl && dot < sl)) return "text/plain";
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        const char *a = dot + 1, *b = T[i].ext;
        while (*a && *b && (*a | 0x20) == *b) { a++; b++; }
        if (!*a && !*b) return T[i].type;
    }
    return "application/octet-stream";
}

static int file_get(const char *url, size_t max, struct b_resp *r)
{
    char path[512];
    struct ntos_stat st;
    static const char NOTFOUND[] = "<p>File not found";
    if (b_url_file_path(url, path, sizeof path) != 0) { snprintf(r->err, sizeof r->err, "bad file address"); return -1; }
    int fd = -1;
    if (sys_stat(path, &st) == 0 && (st.mode & NTOS_S_FILE)) fd = sys_open(path, NTOS_O_READ);
    if (fd < 0) {
        r->status = 404;
        snprintf(r->ctype, sizeof r->ctype, "text/html");
        r->data = malloc(sizeof NOTFOUND);
        if (!r->data) { snprintf(r->err, sizeof r->err, "out of memory"); return -1; }
        memcpy(r->data, NOTFOUND, sizeof NOTFOUND);
        r->len = sizeof NOTFOUND - 1;
        return 0;
    }
    if (st.size > max) { sys_close(fd); snprintf(r->err, sizeof r->err, "file too large"); return -1; }
    r->data = malloc((size_t)st.size + 1);
    if (!r->data) { sys_close(fd); snprintf(r->err, sizeof r->err, "out of memory"); return -1; }
    size_t got = 0;
    while (got < st.size) {
        long n = sys_read(fd, r->data + got, (size_t)st.size - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    sys_close(fd);
    r->data[got] = 0;
    r->len = got;
    r->status = 200;
    snprintf(r->ctype, sizeof r->ctype, "%s", ctype_for(path));
    return 0;
}

static int w_get(void *ctx, const char *url, size_t max, struct b_resp *r)
{
    (void)ctx;
    if (b_url_is_file(url)) return file_get(url, max, r);
    struct gctx g = { r, max, 0, 0 };
    struct http_header hdr[9] = {
        { "accept", "text/html,application/xhtml+xml,image/png,image/jpeg,image/gif,image/webp,image/bmp,*/*;q=0.5" },
        { "accept-encoding", "gzip, deflate" },
        { "accept-language", "en" },
        { "user-agent", "NTOS-Browser/1.0" },
    };
    int nh = 4, is_post = r->req_post;
    if (is_post) { hdr[nh].name = "content-type"; hdr[nh].value = r->req_ctype ? r->req_ctype : "application/x-www-form-urlencoded"; nh++; }
    if (r->req_cookie[0]) { hdr[nh].name = "cookie"; hdr[nh].value = r->req_cookie; nh++; }
    char rng[40];
    if (dls.on) {
        hdr[1].value = "identity";                                      /* a file is saved as sent, and ranges count its bytes */
        if (dls.offset) {
            snprintf(rng, sizeof rng, "bytes=%lu-", dls.offset);
            hdr[nh].name = "range"; hdr[nh].value = rng; nh++;
            if (dls.etag[0]) { hdr[nh].name = "if-range"; hdr[nh].value = dls.etag; nh++; }
        }
    }
    struct http_request rq = { is_post ? "POST" : "GET", url, hdr, nh, is_post ? r->req_body : 0, is_post ? r->req_len : 0, -1 };
    struct http_callbacks cb = { &g, g_headers, g_body };
    int rc = http_request(&client, &rq, &cb);
    if (g.big || rc == HTTP_E_ABORT) {
        http_close(&client);
        if (r->data) { free(r->data); r->data = 0; r->len = 0; }
        snprintf(r->err, sizeof r->err, g.big ? "response too large" : "cancelled");
        return -1;
    }
    if (rc != HTTP_OK) {
        http_close(&client);
        if (r->data) { free(r->data); r->data = 0; r->len = 0; }
        snprintf(r->err, sizeof r->err, "%s%s", rc == HTTP_E_TLS ? "TLS: " : "", http_error(&client) ? http_error(&client) : "connection failed");       /* "TLS: " marks a failed secure handshake: the page shows the connection-not-private screen */
        return -1;
    }
    if (!r->data) { r->data = malloc(1); if (r->data) r->data[0] = 0; }
    return 0;
}

static int w_cancelled(void *ctx) { (void)ctx; return should_cancel(); }
static uint64_t w_now(void *ctx) { (void)ctx; return sys_time_ms(); }
static uint64_t w_now_s(void *ctx) { (void)ctx; return sys_rtc_time(); }
static const struct b_fetcher FETCH = { 0, w_get, w_cancelled, w_now, w_now_s };
static struct b_jar jar;                                /* session cookies: in memory, gone when the browser closes */
static struct b_favcache favc;                          /* hosts without a /favicon.ico (not asked again this session) */

static uint32_t run_gen;                                /* worker only: the navigation being served */
static struct b_page *cur_page;                         /* worker only: page of the last successful load */

static void w_publish(void *user, struct b_page *pg, struct b_layout *lay, int final)
{
    (void)user;
    struct br_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = BRE_PAGE; ev.gen = run_gen; ev.pg = pg; ev.lay = lay; ev.final = final;
    b_page_ref(pg);
    qpush(&ev);
}

/* ---- downloads: fetch the address as a file into /disk, named by Content-Disposition or the URL ---- */

static void dl_report(const char *fmt, const char *a1, unsigned long n)
{
    struct br_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = BRE_DOWNLOAD;
    snprintf(ev.err, sizeof ev.err, fmt, a1, n);
    qpush(&ev);
}

static void do_download2(const char *url);
static void do_download(const char *url)
{
    dl_got = dl_total = 0;
    dl_active = 1;
    do_download2(url);
    dl_active = 0;
}

static void do_download2(const char *url)
{
    struct ntos_stat st;
    const char *dir = sys_stat("/disk", &st) == 0 ? "/disk" : 0;      /* never /config: a page could plant a file the system reads at boot */
    if (!dir) { dl_report("Not saved: no /disk to save to%s", "", 0); return; }
    memset(&dls, 0, sizeof dls);
    dls.fd = -1;
    snprintf(dls.dir, sizeof dls.dir, "%s", dir);
    snprintf(dls.orig, sizeof dls.orig, "%s", url);
    dl_state_find(url);                                                 /* a half file of this URL: resume it */
    char cur[B_URL_MAX];
    snprintf(cur, sizeof cur, "%s", url);
    struct b_resp r;
    int rc = -1, hops = 0, restarted = 0;
    cancel_flag = 0;
    for (;;) {
        memset(&r, 0, sizeof r);
        snprintf(dls.url, sizeof dls.url, "%s", cur);
        dls.on = 1; dls.fd = -1; dls.discard = 0; dls.werr = 0; dls.resumed = 0;
        dl_got = dls.offset;
        rc = w_get(0, cur, (size_t)-1, &r);
        if (dls.fd >= 0) { dl_flush(); sys_close(dls.fd); dls.fd = -1; }
        dlfill = 0;
        free(r.data); r.data = 0;
        if (rc == 0 && r.status >= 300 && r.status < 400 && r.location[0] && hops++ < 5) {       /* follow redirects like page loads do */
            char nx[B_URL_MAX];
            if (b_url_resolve(cur, r.location, nx, sizeof nx) != 0 || !b_url_is_http(nx)) break;
            snprintf(cur, sizeof cur, "%s", nx);
            continue;
        }
        if (rc == 0 && r.status == 416 && dls.offset && !restarted) {                         /* the half file does not fit the server's file: start over */
            if (dls.part[0]) dl_drop(dls.part); else if (dls.fin[0]) { char pp[120]; snprintf(pp, sizeof pp, "%s.part", dls.fin); dl_drop(pp); }
            dls.offset = 0; dls.fin[0] = 0; dls.etag[0] = 0; restarted = 1;
            continue;
        }
        break;
    }
    dls.on = 0;
    unsigned long got = dl_got;
    int have_part = dls.part[0] && sys_stat(dls.part, &st) == 0;
    if (have_part) got = (unsigned long)st.size;                         /* what is really in the file */
    int remember = have_part && st.size > 0;
    char m[160];
    if (dls.werr) {
        if (dls.werr == -NTOS_ENOSPC) snprintf(m, sizeof m, "Not saved: the disk is full (%lu KB written; free some space, then Retry)", got >> 10);
        else snprintf(m, sizeof m, "Not saved: cannot write the file (%lu KB written)", got >> 10);
        dl_report("%s", m, 0);
    } else if (rc < 0) {
        const char *why = cancel_flag ? "cancelled" : r.err[0] ? r.err : "download failed";
        if (remember) snprintf(m, sizeof m, "Not saved: %s - Retry continues at %lu KB", why, got >> 10);
        else snprintf(m, sizeof m, "Not saved: %s", why);
        dl_report("%s", m, 0);
    } else if (r.status < 200 || r.status >= 300) {
        snprintf(m, sizeof m, "Not saved: the server answered %d", r.status);
        dl_report("%s", m, 0);
        remember = 0;
    } else if (dl_total && got < dl_total) {                          /* the connection closed early */
        snprintf(m, sizeof m, "Not saved: the connection closed early - Retry continues at %lu KB", got >> 10);
        dl_report("%s", m, 0);
        remember = 1;
    } else if (!dls.part[0]) {
        dl_report("%s", "Not saved: no data", 0);
        remember = 0;
    } else {
        if (sys_rename(dls.part, dls.fin) != 0) {
            snprintf(m, sizeof m, "Not saved: cannot rename %s", dls.part);
            dl_report("%s", m, 0);
            remember = 1;
        } else {
            { char u[sizeof dls.part + 8]; snprintf(u, sizeof u, "%s.url", dls.part); sys_unlink(u); }
            snprintf(m, sizeof m, "Saved %s (%lu bytes)", dls.fin, got);
            dl_report("%s", m, 0);
            remember = 0;
        }
    }
    if (!remember && have_part && dls.part[0] && sys_stat(dls.part, &st) == 0 && (rc < 0 || dls.werr || r.status < 200 || r.status >= 300)) dl_drop(dls.part);
}

extern int js_active(void);
extern void js_stop(void);
extern void js_page_loaded(struct b_load *ld, struct b_page *pg);
extern void js_service(struct b_load *ld, struct b_page *pg);
extern void js_click(uint32_t node);
extern void js_event(int kind, uint32_t node, const char *text);
static struct b_load jld;                                 /* viewport of the last job, for the script process */

static void worker(void *arg)
{
    (void)arg;
    plat = *ntos_http_platform();
    plat.recv = w_recv;
    http_init(&client, &plat);
    uint32_t seen = wake;
    for (;;) {
        struct job j;
        ntos_mutex_lock(&mx);
        j = pending;
        pending.kind = J_NONE;
        pending.body = 0;                                       /* the worker owns it now */
        ntos_mutex_unlock(&mx);
        if (j.kind == J_NONE) {
            if (js_active() && cur_page) {                       /* a script process is running: look at its pipe every 20 ms */
                jld.mem = &MEM; jld.fetch = &FETCH; jld.publish = w_publish; jld.jar = &jar;
                js_service(&jld, cur_page);
                sys_futex_wait(&wake, seen, 20);
            } else sys_futex_wait(&wake, seen, 0);
            seen = wake;
            continue;
        }
        seen = wake;
        struct b_load ld;
        memset(&ld, 0, sizeof ld);
        ld.mem = &MEM; ld.fetch = &FETCH; ld.viewport_w = j.w; ld.viewport_h = j.h; ld.publish = w_publish; ld.jar = &jar; ld.fav = &favc;
        if (j.w) { jld.viewport_w = j.w; jld.viewport_h = j.h; }
        if (j.kind == J_NAV) js_stop();                         /* a new page: its scripts start when it has loaded */
        if (j.kind == J_RELAYOUT) {
            if (cur_page) b_page_relayout(&ld, cur_page);
            continue;
        }
        if (j.kind == J_TOGGLE) {
            if (cur_page && b_page_toggle_details(&ld, cur_page, j.node) <= 0) b_page_relayout(&ld, cur_page);
            continue;
        }
        if (j.kind == J_DOWNLOAD) { do_download(j.url); continue; }
        cancel_flag = 0;
        run_gen = j.gen;
        if (cur_page) { b_page_unref(cur_page); cur_page = 0; }
        int up = 0;
        if (b_url_is_file(j.url)) up = 1;
        for (int i = 0; i < 200 && !up; i++) {                  /* wait for the network to come up (20 s) */
            struct ntos_net_info ni;
            if (sys_net_info(&ni) == 0 && ni.configured) up = 1;
            else if (should_cancel()) break;
            else sys_sleep_ms(100);
        }
        struct b_page *pg = 0;
        struct b_req rq = { 1, j.body, j.blen, j.ctype };
        if (up) pg = b_page_load_req(&ld, j.url, j.post ? &rq : 0);
        else snprintf(ld.err, sizeof ld.err, "%s", should_cancel() ? "cancelled" : "the network is not configured");
        free(j.body); j.body = 0;
        if (pg) { cur_page = pg; jld.viewport_w = ld.viewport_w; jld.viewport_h = ld.viewport_h; jld.mem = &MEM; jld.fetch = &FETCH; jld.publish = w_publish; jld.jar = &jar; js_page_loaded(&jld, pg); continue; }
        if (!strcmp(ld.err, "cancelled")) continue;             /* superseded: the UI already moved on */
        struct br_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = BRE_ERROR; ev.gen = j.gen;
        snprintf(ev.err, sizeof ev.err, "%s", ld.err[0] ? ld.err : "unknown error");
        qpush(&ev);
    }
}

/* ---- UI side ---------------------------------------------------------------------------------------------------- */
static void post(const struct job *j)
{
    if (!worker_started) {
        worker_started = 1;
        if (thread_start(worker, 0, WORKER_STACK) < 0) worker_started = 0;
    }
    ntos_mutex_lock(&mx);
    free(pending.body);                                 /* a request the worker never took */
    pending = *j;
    ntos_mutex_unlock(&mx);
    __atomic_add_fetch(&wake, 1, __ATOMIC_SEQ_CST);
    sys_futex_wake(&wake, 1);
}

static void be_navigate(void *ctx, const char *url, const struct b_req *post_req, int w, int h, uint32_t gen)
{
    (void)ctx;
    static struct job j;                                /* UI thread only: too big for the stack */
    memset(&j, 0, sizeof j);
    j.kind = J_NAV; j.w = w; j.h = h; j.gen = gen;
    if (post_req && post_req->post && post_req->len <= POST_MAX) {
        j.post = 1; j.blen = post_req->len;
        if (post_req->len && !(j.body = malloc(post_req->len))) j.post = 0;
        if (j.body) memcpy(j.body, post_req->body, post_req->len);
        snprintf(j.ctype, sizeof j.ctype, "%s", post_req->ctype ? post_req->ctype : "application/x-www-form-urlencoded");
    }
    snprintf(j.url, sizeof j.url, "%s", url);
    cancel_flag = 0;
    post(&j);
}

static void be_relayout(void *ctx, int w, int h)
{
    (void)ctx;
    struct job j;
    memset(&j, 0, sizeof j);
    j.kind = J_RELAYOUT; j.w = w; j.h = h;
    post(&j);
}

static void be_toggle(void *ctx, uint32_t node, int w, int h)
{
    (void)ctx;
    struct job j;
    memset(&j, 0, sizeof j);
    j.kind = J_TOGGLE; j.w = w; j.h = h; j.node = node;
    post(&j);
}

static int be_clean_parts(void *ctx)
{
    (void)ctx;
    if (dl_active) return -1;
    struct ntos_stat st;
    int dfd = sys_open("/disk", NTOS_O_READ), gone = 0;
    if (dfd < 0) return 0;
    static char names[16][64];                                          /* collect first: do not unlink while reading the directory */
    int nn = 0, k;
    struct ntos_dirent de[8];
    while ((k = sys_readdir(dfd, de, 8)) > 0)
        for (int i = 0; i < k; i++) {
            size_t nl = strlen(de[i].name);
            if (nl >= 6 && !strcmp(de[i].name + nl - 5, ".part") && nl < sizeof names[0] - 5 && nn < 16) snprintf(names[nn++], sizeof names[0], "%s", de[i].name);
        }
    sys_close(dfd);
    for (int i = 0; i < nn; i++) {
        char p[96];
        snprintf(p, sizeof p, "/disk/%s.url", names[i]);
        if (sys_stat(p, &st) == 0) continue;                           /* resumable */
        snprintf(p, sizeof p, "/disk/%s", names[i]);
        if (sys_unlink(p) == 0) gone++;
    }
    return gone;
}

static int be_bm_export(void *ctx, const char *buf, size_t len)
{
    (void)ctx;
    int fd = sys_open("/disk/bookmarks.html", NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        long w = sys_write(fd, buf + off, len - off);
        if (w <= 0) { sys_close(fd); return -1; }
        off += (size_t)w;
    }
    sys_close(fd);
    return 0;
}

static int fs_exists(void *c, const char *p) { (void)c; struct ntos_stat st; return sys_stat(p, &st) == 0; }
static int fs_open_new(void *c, const char *p) { (void)c; return sys_open(p, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC); }
static long fs_write(void *c, int fd, const void *b, size_t n) { (void)c; return sys_write(fd, b, n); }
static int fs_close(void *c, int fd) { (void)c; return sys_close(fd); }
static void fs_remove(void *c, const char *p) { (void)c; sys_unlink(p); }
static uint64_t fs_free(void *c) { (void)c; struct ntos_statfs sf; return sys_statfs("/disk", &sf) == 0 ? sf.free : ~(uint64_t)0; }

static int be_save_pdf(void *ctx, const char *title, const char *url, const void *buf, size_t len, char *name, size_t cap)
{
    (void)ctx;
    static const struct b_fsops FS = { 0, fs_exists, fs_open_new, fs_write, fs_close, fs_remove, fs_free };
    return b_pdf_store(&FS, title, url, buf, len, name, cap);
}

static long be_file_read(void *ctx, const char *path, char *buf, size_t cap)
{
    (void)ctx;
    struct ntos_stat st;
    if (!path || path[0] != '/' || sys_stat(path, &st) != 0 || !(st.mode & NTOS_S_FILE)) return -1;
    int fd = sys_open(path, NTOS_O_READ);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < cap) {
        long r = sys_read(fd, buf + off, cap - off);
        if (r <= 0) break;
        off += (size_t)r;
    }
    sys_close(fd);
    return (long)off;
}

static long be_file_size(void *ctx, const char *path)
{
    (void)ctx;
    struct ntos_stat st;
    if (!path || path[0] != '/' || sys_stat(path, &st) != 0 || !(st.mode & NTOS_S_FILE)) return -1;
    return (long)st.size;
}

static int be_dl_progress(void *ctx, unsigned long *got, unsigned long *total)
{
    (void)ctx;
    *got = dl_got; *total = dl_total;
    return dl_active;
}

static void be_click(void *ctx, uint32_t node)
{
    (void)ctx;
    js_click(node);
    __atomic_add_fetch(&wake, 1, __ATOMIC_SEQ_CST);
    sys_futex_wake(&wake, 1);
}

static void be_event(void *ctx, int kind, uint32_t node, const char *text)
{
    (void)ctx;
    js_event(kind, node, text);
    __atomic_add_fetch(&wake, 1, __ATOMIC_SEQ_CST);
    sys_futex_wake(&wake, 1);
}

static void be_cancel(void *ctx)
{
    (void)ctx;
    cancel_flag = 1;
    ntos_mutex_lock(&mx);
    pending.kind = J_NONE;
    ntos_mutex_unlock(&mx);
}

static int be_poll(void *ctx, struct br_event *ev)
{
    (void)ctx;
    int got = 0;
    ntos_mutex_lock(&mx);
    if (qn) { *ev = q[0]; memmove(&q[0], &q[1], sizeof q[0] * (size_t)(qn - 1)); qn--; got = 1; }
    ntos_mutex_unlock(&mx);
    return got;
}

static void be_log(void *ctx, const char *m) { (void)ctx; sys_debug_log(m); }

static void store_path(char *out, size_t cap, const char *name) { snprintf(out, cap, strchr(name, 46) ? "/config/%s" : "/config/%s.txt", name); }      /* "bookmarks" -> bookmarks.txt; a name with a dot is used as is */

static long be_load(void *ctx, const char *name, char *buf, size_t cap)
{
    (void)ctx;
    char path[64];
    store_path(path, sizeof path, name);
    int fd = sys_open(path, NTOS_O_READ);
    if (fd < 0) return -1;
    size_t got = 0;
    for (;;) {
        long n = sys_read(fd, buf + got, cap - got);
        if (n <= 0) break;
        got += (size_t)n;
        if (got >= cap) break;
    }
    sys_close(fd);
    return (long)got;
}

static int be_save(void *ctx, const char *name, const char *buf, size_t len)
{
    (void)ctx;
    char path[64];
    store_path(path, sizeof path, name);
    int fd = sys_open(path, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
    if (fd < 0) return -1;
    size_t put = 0;
    while (put < len) {
        long n = sys_write(fd, buf + put, len - put);
        if (n <= 0) break;
        put += (size_t)n;
    }
    sys_close(fd);
    return put == len ? 0 : -1;
}

static void be_download(void *ctx, const char *url)
{
    (void)ctx;
    static struct job j;
    memset(&j, 0, sizeof j);
    j.kind = J_DOWNLOAD;
    snprintf(j.url, sizeof j.url, "%s", url);
    post(&j);
}

static const struct br_backend BE = { 0, &MEM, be_navigate, be_relayout, be_cancel, be_poll, be_log, be_load, be_save, be_download, be_toggle, be_click, be_dl_progress, be_event, be_clean_parts, be_bm_export, be_file_read, be_save_pdf, be_file_size };

int browser_main(int argc, char **argv)
{
    br_backend = &BE;
    char *av[2] = { argv[0], argc > 1 ? argv[1] : 0 };
    return ntos_app_main(&app_browser, argc > 1 ? 2 : 1, av);
}
