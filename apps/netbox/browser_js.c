/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* The browser's side of the JavaScript add-on (docs/design/js-addon.md): starts the script process (/addons/javascript/bin/qjs, only
 * if the add-on is installed), feeds it the page's DOM and scripts over a pipe, applies the changes it reports to the document and
 * lays the page out again. Runs on the worker thread, except js_click which the UI thread queues. Without the add-on nothing here
 * does anything. The process gets nothing but its stdin and stdout; if it stops answering it is killed. */
#include <ntos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "browser.h"
#include "../../browser/jsbridge.h"
#include "../../browser/cookie.h"

#define QJS        "/addons/javascript/bin/qjs"
#define MAX_SCRIPT 24
#define REPLY_MS   5000                                  /* an answer to a script or click is due within this */

extern void br_log(const char *m);
extern void br_qpush(const struct br_event *ev);

static int pid = -1, fdw = -1, fdr = -1;
static int waiting;                                      /* replies ("." lines) still due for what was sent */
static int dirty;                                        /* the document changed since the last layout */
static int answering;                                    /* 'c' (click) or 's' (submit) was sent and the UI waits for its answer */
static int hmask;                                        /* what the script listens for (BRE_JS): 1 click, 2 input/change, 4 keys, 8 submit */
static uint64_t sent_at;
static unsigned rep[16];                                 /* elements whose new children (innerHTML) are still to be sent back */
static int nrep;
static char rb[1 << 18];                                  /* one line from the process: up to a 64 KB value or request body, escaped (x3) */
static size_t rn;
static struct b_load *cld;                               /* the page being served (valid while a pump runs) */
static struct b_page *cpg;

/* fetch()/XMLHttpRequest of the script: queued by apply() (which must not write to the pipe), done one per js_service call */
#define MAX_FQ    16
#define MAX_FBODY (256u << 10)                           /* response bytes handed to the script (more is cut) */
#define MAX_REQBODY (64u << 10)
#define MAX_VALUE (64u << 10)                            /* a control's value set by a script */
struct jfetch { unsigned id; char method[8]; char url[B_URL_MAX]; char ctype[96]; char *body; size_t blen; int refuse; };
static struct jfetch fq[MAX_FQ];
static int nfq;

static ntos_mutex cmx;
#define MAX_WATCH 64
static struct { uint32_t id; char t[48]; } sn[MAX_WATCH];    /* boxes of watched elements the UI has for the script process (latest per element), guarded by cmx */
static int nsn;
static char vt[64];                                           /* the view, "w h sx sy dw dh" (latest), guarded by cmx */
static int vset;
static int cookies_dirty;                                     /* the jar changed (a script wrote a cookie, a fetch got Set-Cookie): tell the script process */
#define MAX_EQ 16
struct jev { int kind; uint32_t id; char *text; };           /* UI thread to script process: c click, i input, g change, K/k key, s submit */
static struct jev cq[MAX_EQ];
static int ncq;

static void event(int kind, int final)
{
    struct br_event ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = kind; ev.final = final;
    br_qpush(&ev);
}

int js_active(void) { return pid > 0; }

void js_stop(void)
{
    if (pid <= 0) return;
    sys_kill(pid);
    int st;
    sys_wait_ex(pid, &st, 500);
    if (fdw >= 0) sys_close(fdw);
    if (fdr >= 0) sys_close(fdr);
    pid = fdw = fdr = -1; rn = 0; waiting = dirty = nrep = 0;
    cookies_dirty = 0;
    for (int i = 0; i < nfq; i++) free(fq[i].body);
    nfq = 0;
    if (answering) { int k = answering == 's' ? BRE_SUBMIT : BRE_CLICK; answering = 0; event(k, 0); }
    hmask = 0;
    ntos_mutex_lock(&cmx);
    for (int i = 0; i < ncq; i++) free(cq[i].text);
    ncq = 0; nsn = 0; vset = 0;
    ntos_mutex_unlock(&cmx);
    event(BRE_JS, 0);
    br_log("NTOS: js stopped");
}

static void apply(char *line)
{
    struct b_js_msg m;
    memset(&m, 0, sizeof m);
    int r = b_js_line(cpg->doc, line, &m);
    switch (r) {
    case B_JS_CHANGED:
        dirty = 1;
        if (m.reply && nrep < 16) rep[nrep++] = m.reply;     /* answered from js_service: writing here could re-enter the pump */
        break;
    case B_JS_LOG: case B_JS_ERROR: {
        char t[300];
        for (char *q = m.text; *q; q++) if ((unsigned char)*q < 32 || *q == 127) *q = 32;     /* one serial line per message, no control bytes in the log */
        snprintf(t, sizeof t, "NTOS: js %s", m.text);
        br_log(t);
        break;
    }
    case B_JS_FETCH:
        if (nfq < MAX_FQ) {
            struct jfetch *q = &fq[nfq];
            memset(q, 0, sizeof *q);
            q->id = (unsigned)strtoul(m.fetch[0], 0, 10);
            snprintf(q->method, sizeof q->method, "%s", m.fetch[1]);
            snprintf(q->url, sizeof q->url, "%s", m.fetch[2]);
            snprintf(q->ctype, sizeof q->ctype, "%s", m.fetch[3]);
            q->blen = strlen(m.fetch[4]);
            if (!b_js_ctype_ok(m.fetch[3])) { q->refuse = 2; q->ctype[0] = 0; }          /* CR LF and the like: no header injection from scripts */
            else if (q->blen > MAX_REQBODY) q->refuse = 1;
            else if (q->blen && (q->body = malloc(q->blen)) != 0) memcpy(q->body, m.fetch[4], q->blen);
            else if (q->blen) q->refuse = 1;
            nfq++;
        }
        break;
    case B_JS_VALUE: {
        struct br_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = BRE_VALUE; ev.gen = (uint32_t)m.flags; ev.final = atoi(m.fetch[0]);
        size_t vl = strlen(m.fetch[1]);
        if (vl > MAX_VALUE) vl = MAX_VALUE;
        if (vl >= sizeof ev.err && (ev.blob = malloc(vl + 1)) != 0) { memcpy(ev.blob, m.fetch[1], vl); ev.blob[vl] = 0; }
        else snprintf(ev.err, sizeof ev.err, "%s", m.fetch[1]);
        br_qpush(&ev);
        break;
    }
    case B_JS_NAV: case B_JS_PUSH: {
        if (r == B_JS_PUSH && cpg) b_page_set_base(cpg, m.fetch[0]);          /* images, styles and fetches added from now on resolve against it */
        struct br_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = r == B_JS_NAV ? BRE_NAV : BRE_PUSH; ev.final = m.flags;
        if (r == B_JS_PUSH) ev.gen = (uint32_t)strtoul(m.fetch[1], 0, 10);
        snprintf(ev.err, sizeof ev.err, "%s", m.fetch[0]);
        br_qpush(&ev);
        break;
    }
    case B_JS_WATCH: {
        struct br_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = BRE_WATCH; ev.final = atoi(m.fetch[0]);
        br_qpush(&ev);
        break;
    }
    case B_JS_KEYA: {
        struct br_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = BRE_KEYA; ev.final = m.flags & 1;
        br_qpush(&ev);
        break;
    }
    case B_JS_COOKIE:
        if (cld && cld->jar && cpg) b_jar_script_set(cld->jar, cpg->url, m.fetch[0], cld->fetch->now_s ? cld->fetch->now_s(cld->fetch->ctx) : 0);
        cookies_dirty = 1;                                   /* the answer replaces the script's own copy, also when the jar refused the cookie */
        break;
    case B_JS_FORM: {
        struct br_event ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = BRE_FORM; ev.final = atoi(m.fetch[0]);
        br_qpush(&ev);
        break;
    }
    case B_JS_HANDLER: hmask |= m.flags ? m.flags : 1; event(BRE_JS, hmask); break;
    case B_JS_FLUSH:
        if (waiting > 0) waiting--;
        if (dirty && waiting == 0) { dirty = 0; b_page_restyle(cld, cpg); }
        if (answering && waiting == 0) { int k = answering == 's' ? BRE_SUBMIT : BRE_CLICK; answering = 0; event(k, m.flags & 1); }
        break;
    }
}

static int pump_read(void)                               /* read what is there and handle whole lines; -1 when the process is gone */
{
    struct ntos_pollfd p = { fdr, NTOS_POLLIN, 0 };
    while (sys_poll(&p, 1, 0) > 0) {
        long k = sys_read(fdr, rb + rn, sizeof rb - rn);
        if (k <= 0) return -1;
        rn += (size_t)k;
        size_t s = 0;
        for (size_t i = 0; i < rn; i++) {
            if (rb[i] != '\n') continue;
            rb[i] = 0;
            apply(rb + s);
            s = i + 1;
        }
        memmove(rb, rb + s, rn - s);
        rn -= s;
        if (rn == sizeof rb) rn = 0;                     /* a line too long for us: dropped */
    }
    return 0;
}

static void jwrite(void *u, const char *s, size_t n)    /* writes to the process while reading what it says, so neither pipe fills up */
{
    (void)u;
    uint64_t t0 = sys_time_ms();
    while (n && pid > 0) {
        struct ntos_pollfd p[2] = { { fdw, NTOS_POLLOUT, 0 }, { fdr, NTOS_POLLIN, 0 } };
        if (sys_poll(p, 2, 100) < 0 || pump_read() < 0 || sys_time_ms() - t0 > REPLY_MS) { js_stop(); return; }
        if (p[0].revents & NTOS_POLLOUT) {
            long k = sys_write(fdw, s, n);
            if (k <= 0) { js_stop(); return; }
            s += k; n -= (size_t)k; t0 = sys_time_ms();
        }
    }
}

/* /config/browser.conf: "js=0" turns scripts off (anything else, no file or no key: on). The hidden key "js_budget_ms=N" sets how long
 * the script process lets one script run (the kill-path test makes it longer than REPLY_MS). Other lines are ignored. */
static int read_conf(long *budget)
{
    char b[1024];
    int on = 1;
    *budget = 0;
    int fd = sys_open("/config/browser.conf", NTOS_O_READ);
    if (fd < 0) return 1;
    long n = sys_read(fd, b, sizeof b - 1);
    sys_close(fd);
    if (n <= 0) return 1;
    b[n] = 0;
    for (char *l = b; *l; ) {
        char *e = l;
        while (*e && *e != '\n') e++;
        char save = *e;
        *e = 0;
        if (l[0] == 'j' && l[1] == 's' && l[2] == '=') on = !(l[3] == '0');
        else if (!strncmp(l, "js_budget_ms=", 13)) *budget = atol(l + 13);
        *e = save;
        l = save ? e + 1 : e;
    }
    return on;
}

/* /config/addons.conf lists the JavaScript add-on (it is being installed by the desktop's start-up) */
static int conf_lists_js(void)
{
    char b[512];
    int fd = sys_open("/config/addons.conf", NTOS_O_READ);
    if (fd < 0) return 0;
    long n = sys_read(fd, b, sizeof b - 1);
    sys_close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    return strstr(b, "javascript=") != 0;
}

/* "o ...": what document.cookie reads on this page (the jar without HttpOnly cookies) */
static void send_cookies(void)
{
    static char ck[3072];
    ck[0] = 0;
    if (cld && cld->jar && cpg) b_jar_script_header(cld->jar, cpg->url, cld->fetch->now_s ? cld->fetch->now_s(cld->fetch->ctx) : 0, ck, sizeof ck);
    b_js_send_cookies(ck, jwrite, 0);
}

void js_page_loaded(struct b_load *ld, struct b_page *pg)
{
    js_stop();
    long budget;
    int on = read_conf(&budget);
    struct ntos_stat st;
    const struct b_node *sc[MAX_SCRIPT];
    int n = pg->doc ? b_js_scripts(pg->doc, sc, MAX_SCRIPT) : 0;
    if (!n) return;
    if (!on) { event(BRE_NOJS, 1); return; }             /* scripts are switched off: nothing starts, the page is shown as loaded (with a hint) */
    if (sys_stat(QJS, &st) != 0 && sys_time_ms() < 90000 && conf_lists_js()) {      /* add-ons are installed at boot, in parallel with a first page */
        for (uint64_t t = sys_time_ms(); sys_time_ms() - t < 8000 && sys_stat(QJS, &st) != 0; ) sys_sleep_ms(100);
    }
    if (sys_stat(QJS, &st) != 0) { event(BRE_NOJS, 2); return; }
    int in[2], out[2];
    if (sys_pipe(in) < 0) return;
    if (sys_pipe(out) < 0) { sys_close(in[0]); sys_close(in[1]); return; }
    char barg[32];
    const char *argv[4] = { QJS, "/addons/javascript/dom.js", 0, 0 };
    if (budget > 0) { snprintf(barg, sizeof barg, "--budget=%ld", budget); argv[2] = barg; }
    int fds[3] = { in[0], out[1], out[1] };
    pid = sys_spawn_ex(QJS, argv, fds);
    sys_close(in[0]); sys_close(out[1]);
    if (pid <= 0) { sys_close(in[1]); sys_close(out[0]); pid = -1; event(BRE_NOJS, 2); return; }
    fdw = in[1]; fdr = out[0];
    cld = ld; cpg = pg;
    br_log("NTOS: js start");
    uint64_t t0 = sys_time_ms();
    char got_ready = 0;
    while (!got_ready && sys_time_ms() - t0 < 3000) {    /* the process says "R" when dom.js is loaded */
        struct ntos_pollfd p = { fdr, NTOS_POLLIN, 0 };
        if (sys_poll(&p, 1, 100) > 0) {
            long k = sys_read(fdr, rb, 1);
            if (k <= 0) break;
            got_ready = rb[0] == 'R';
        }
    }
    char nl;
    if (got_ready && sys_read(fdr, &nl, 1) < 0) got_ready = 0;           /* the newline after R */
    if (!got_ready) { js_stop(); event(BRE_NOJS, 2); return; }
    sent_at = sys_time_ms();
    b_js_hide_noscript(pg->doc);                         /* scripts run: what is inside <noscript> is not shown */
    dirty = 1;
    b_js_send_url(pg->url, jwrite, 0);
    send_cookies();
    if (ld->viewport_w > 0 && pid > 0) {                 /* innerWidth and friends are right from the first script on; the UI sends the scroll and document size */
        b_js_send_view(ld->viewport_w, ld->viewport_h, 0, 0, 0, 0, jwrite, 0);
        waiting++;
    }
    b_js_send_dom(pg->doc, jwrite, 0);
    for (int i = 0; i < n && pid > 0; i++) {
        size_t len = 0;
        char *code = b_page_script_source(ld, pg, sc[i], &len);
        if (!code) continue;
        b_js_send_script(sc[i], code, len, jwrite, 0);
        ld->mem->free(ld->mem->ctx, code);
        waiting++;
    }
    if (pid > 0) { waiting++; jwrite(0, "L\n", 2); }
}

/* Worker loop tick: handle what the process said, enforce the reply deadline, pass on queued clicks. */
void js_service(struct b_load *ld, struct b_page *pg)
{
    if (pid <= 0 || !pg) return;
    cld = ld; cpg = pg;
    if (pump_read() < 0) { js_stop(); return; }
    while (nrep > 0 && pid > 0) {
        unsigned id = rep[--nrep];
        b_js_send_children(cpg->doc, id, jwrite, 0);
    }
    if (nfq > 0 && pid > 0) {                            /* one request per tick: the network blocks this thread */
        struct jfetch q = fq[0];
        memmove(&fq[0], &fq[1], (size_t)(nfq - 1) * sizeof fq[0]);
        nfq--;
        struct b_resp r;
        char err[96] = "";
        memset(&r, 0, sizeof r);
        int rc = q.refuse ? (snprintf(err, sizeof err, q.refuse == 2 ? "bad content type" : "request too large"), -1)
                          : b_page_fetch(ld, pg, q.method, q.url, q.body, q.blen, q.ctype, MAX_FBODY, &r, err, sizeof err);
        free(q.body);
        cookies_dirty = 1;                               /* the response may have set cookies */
        sent_at = sys_time_ms(); waiting++;
        if (rc < 0) b_js_send_fetch(q.id, 0, "", err, strlen(err), jwrite, 0);
        else {
            size_t n = r.len > MAX_FBODY ? MAX_FBODY : r.len;
            b_js_send_fetch(q.id, r.status, r.ctype, r.data ? (const char *)r.data : "", n, jwrite, 0);
            b_page_resp_free(ld, &r);
        }
    }
    if (cookies_dirty && pid > 0) { cookies_dirty = 0; send_cookies(); }
    {
        static struct { uint32_t id; char t[48]; } bx[MAX_WATCH];
        char v[sizeof vt];
        int nb, hv;
        ntos_mutex_lock(&cmx);
        nb = nsn; memcpy(bx, sn, (size_t)nsn * sizeof sn[0]); nsn = 0;
        hv = vset; memcpy(v, vt, sizeof v); vset = 0;
        ntos_mutex_unlock(&cmx);
        for (int i = 0; i < nb && pid > 0; i++) {
            int r[4] = { 0, 0, 0, 0 };
            char *p = bx[i].t;
            for (int j = 0; j < 4; j++) r[j] = (int)strtol(p, &p, 10);
            b_js_send_box(bx[i].id, r[0], r[1], r[2], r[3], jwrite, 0);
        }
        if (hv && pid > 0) {
            int w[6] = { 0, 0, 0, 0, 0, 0 };
            char *p = v;
            for (int j = 0; j < 6; j++) w[j] = (int)strtol(p, &p, 10);
            sent_at = sys_time_ms(); waiting++;
            b_js_send_view(w[0], w[1], w[2], w[3], w[4], w[5], jwrite, 0);
        }
    }
    struct jev c[MAX_EQ];
    int k;
    ntos_mutex_lock(&cmx);
    k = ncq; memcpy(c, cq, sizeof c); ncq = 0;
    ntos_mutex_unlock(&cmx);
    for (int i = 0; i < k; i++) {
        if (pid > 0) {
            sent_at = sys_time_ms(); waiting++;
            if (c[i].kind == 'p' && cpg) b_page_set_base(cpg, c[i].text);        /* back/forward within the document: its address changed */
            if (c[i].kind == 'c' || c[i].kind == 's') answering = c[i].kind;
            if (c[i].kind == 'c') {
                char line[24];
                int len = snprintf(line, sizeof line, "c %u\n", (unsigned)c[i].id);
                jwrite(0, line, (size_t)len);
            } else if ((c[i].kind == 'K' || c[i].kind == 'k') && c[i].text && c[i].text[0] && c[i].text[1]) {
                unsigned md = (unsigned)(c[i].text[0] <= '9' ? c[i].text[0] - '0' : (c[i].text[0] | 32) - 'a' + 10);
                b_js_send_key(c[i].kind, c[i].id, c[i].text + 1, md, jwrite, 0);
            } else b_js_send_event(c[i].kind, c[i].id, c[i].text, jwrite, 0);
        }
        free(c[i].text);
    }
    if (pid > 0 && waiting > 0 && sys_time_ms() - sent_at > REPLY_MS) { br_log("NTOS: js unresponsive, killed"); js_stop(); }
}

void js_event(int kind, uint32_t id, const char *text)      /* UI thread */
{
    if (kind == 'b' || kind == 'v') {                    /* layout snapshots: the latest per element / view is kept, none is queued behind the others */
        ntos_mutex_lock(&cmx);
        if (kind == 'v') { snprintf(vt, sizeof vt, "%s", text ? text : ""); vset = 1; }
        else {
            int i;
            for (i = 0; i < nsn && sn[i].id != id; i++) {}
            if (i < MAX_WATCH) { sn[i].id = id; snprintf(sn[i].t, sizeof sn[i].t, "%s", text ? text : ""); if (i == nsn) nsn++; }
        }
        ntos_mutex_unlock(&cmx);
        return;
    }
    char *t = 0;
    if (text) { size_t n = strlen(text); t = malloc(n + 1); if (t) memcpy(t, text, n + 1); }
    ntos_mutex_lock(&cmx);
    if (ncq && (kind == 'i' || kind == 'g') && cq[ncq - 1].kind == kind && cq[ncq - 1].id == id) {      /* typing faster than we send: keep the latest */
        free(cq[ncq - 1].text);
        cq[ncq - 1].text = t;
    } else if (ncq < MAX_EQ) {
        cq[ncq].kind = kind; cq[ncq].id = id; cq[ncq].text = t; ncq++;
    } else free(t);
    ntos_mutex_unlock(&cmx);
}

void js_click(uint32_t node) { js_event('c', node, 0); }                 /* UI thread */
