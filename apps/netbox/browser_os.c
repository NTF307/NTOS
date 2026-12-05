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
#include "../../browser/mem.h"
#include "http.h"
#include "../../gui/app/ntos_app.h"

#define WORKER_STACK (256 * 1024)
#define RECV_TIMEOUT_MS 30000
#define QMAX 8

enum { J_NONE = 0, J_NAV, J_RELAYOUT, J_DOWNLOAD, J_TOGGLE };

#define POST_MAX 16384
struct job { int kind; char url[B_URL_MAX]; int w, h; uint32_t gen, node; int post; size_t blen; char ctype[128]; char body[POST_MAX]; };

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

static int g_headers(void *u, const struct http_hdrs *h)
{
    struct gctx *g = u;
    const char *v;
    g->r->status = h->status;
    for (int i = 0; i < h->count && g->r->nset < 6; i++)
        if (b_streq_ci(h->h[i].name, "set-cookie")) snprintf(g->r->set_cookie[g->r->nset++], sizeof g->r->set_cookie[0], "%s", h->h[i].value);
    if ((v = http_hdr_get(h, "content-type"))) snprintf(g->r->ctype, sizeof g->r->ctype, "%s", v);
    if ((v = http_hdr_get(h, "content-encoding"))) snprintf(g->r->encoding, sizeof g->r->encoding, "%s", v);
    if ((v = http_hdr_get(h, "location"))) snprintf(g->r->location, sizeof g->r->location, "%s", v);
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
        { "png", "image/png" }, { "jpg", "image/jpeg" }, { "jpeg", "image/jpeg" }, { "bmp", "image/bmp" }, { "gif", "image/gif" },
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
    struct http_header hdr[6] = {
        { "accept", "text/html,application/xhtml+xml,image/png,image/jpeg,image/gif,image/bmp,*/*;q=0.5" },
        { "accept-encoding", "gzip, deflate" },
        { "accept-language", "en" },
        { "user-agent", "NTOS-Browser/1.0" },
    };
    int nh = 4, is_post = r->req_post;
    if (is_post) { hdr[nh].name = "content-type"; hdr[nh].value = r->req_ctype ? r->req_ctype : "application/x-www-form-urlencoded"; nh++; }
    if (r->req_cookie[0]) { hdr[nh].name = "cookie"; hdr[nh].value = r->req_cookie; nh++; }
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
        snprintf(r->err, sizeof r->err, "%s", http_error(&client) ? http_error(&client) : "connection failed");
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

/* ---- downloads: fetch the address as a file into /disk, name taken from the URL ------------------- */
#define DL_MAX (16u << 20)

static void dl_name(const char *url, char *out, size_t cap)
{
    const char *e = url;
    while (*e && *e != '?' && *e != '#') e++;
    const char *s = e;
    while (s > url && s[-1] != '/') s--;
    size_t n = 0;
    for (; s < e && n + 1 < cap && n < 40; s++) out[n++] = ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '.' || *s == '-' || *s == '_') ? *s : '_';
    out[n] = 0;
    if (!n || out[0] == '.') snprintf(out, cap, "download.bin");
}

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
    struct b_resp r;
    memset(&r, 0, sizeof r);
    cancel_flag = 0;
    if (w_get(0, url, DL_MAX, &r) < 0) { dl_report("Not saved: %s", cancel_flag ? "cancelled" : r.err[0] ? r.err : "download failed", 0); return; }
    if (r.status < 200 || r.status >= 300) { free(r.data); dl_report("Not saved: the server answered %s %lu", "", (unsigned long)r.status); return; }
    char name[48], path[96];
    dl_name(url, name, sizeof name);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    for (int i = 1; i < 100 && sys_stat(path, &st) == 0; i++) snprintf(path, sizeof path, "%s/%d-%s", dir, i, name);
    int fd = sys_open(path, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
    size_t put = 0;
    if (fd >= 0) {
        while (put < r.len) {
            long n = sys_write(fd, r.data + put, r.len - put);
            if (n <= 0) break;
            put += (size_t)n;
        }
        sys_close(fd);
    }
    size_t total = r.len;
    free(r.data);
    if (fd < 0 || put != total) { dl_report("Not saved: cannot write %s%s", path, 0); return; }
    char shown[96];
    snprintf(shown, sizeof shown, "%s", path);
    dl_report("Saved %s (%lu bytes)", shown, (unsigned long)total);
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
        ld.mem = &MEM; ld.fetch = &FETCH; ld.viewport_w = j.w; ld.viewport_h = j.h; ld.publish = w_publish; ld.jar = &jar;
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
        if (post_req->len) memcpy(j.body, post_req->body, post_req->len);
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

static void store_path(char *out, size_t cap, const char *name) { snprintf(out, cap, "/config/%s.txt", name); }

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

static const struct br_backend BE = { 0, &MEM, be_navigate, be_relayout, be_cancel, be_poll, be_log, be_load, be_save, be_download, be_toggle, be_click, be_dl_progress, be_event };

int browser_main(int argc, char **argv)
{
    br_backend = &BE;
    char *av[2] = { argv[0], argc > 1 ? argv[1] : 0 };
    return ntos_app_main(&app_browser, argc > 1 ? 2 : 1, av);
}
