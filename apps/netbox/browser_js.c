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

#define QJS        "/addons/javascript/bin/qjs"
#define MAX_SCRIPT 24
#define REPLY_MS   5000                                  /* an answer to a script or click is due within this */

extern void br_log(const char *m);
extern void br_qpush(const struct br_event *ev);

static int pid = -1, fdw = -1, fdr = -1;
static int waiting;                                      /* replies ("." lines) still due for what was sent */
static int dirty;                                        /* the document changed since the last layout */
static int clicking;                                     /* a click was sent and the UI waits for its answer */
static uint64_t sent_at;
static char rb[8192];
static size_t rn;
static struct b_load *cld;                               /* the page being served (valid while a pump runs) */
static struct b_page *cpg;

static ntos_mutex cmx;
static uint32_t cq[8];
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
    pid = fdw = fdr = -1; rn = 0; waiting = dirty = 0;
    if (clicking) { clicking = 0; event(BRE_CLICK, 0); }
    event(BRE_JS, 0);
    br_log("NTOS: js stopped");
}

static void apply(char *line)
{
    struct b_js_msg m;
    memset(&m, 0, sizeof m);
    switch (b_js_line(cpg->doc, line, &m)) {
    case B_JS_CHANGED: dirty = 1; break;
    case B_JS_LOG: case B_JS_ERROR: {
        char t[300];
        for (char *q = m.text; *q; q++) if (*q == 10 || *q == 13) *q = 32;     /* one serial line per message */
        snprintf(t, sizeof t, "NTOS: js %s", m.text);
        br_log(t);
        break;
    }
    case B_JS_HANDLER: event(BRE_JS, 1); break;
    case B_JS_FLUSH:
        if (waiting > 0) waiting--;
        if (dirty && waiting == 0) { dirty = 0; b_page_restyle(cld, cpg); }
        if (clicking && waiting == 0) { clicking = 0; event(BRE_CLICK, m.flags & 1); }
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

void js_page_loaded(struct b_load *ld, struct b_page *pg)
{
    js_stop();
    struct ntos_stat st;
    const struct b_node *sc[MAX_SCRIPT];
    int n = pg->doc ? b_js_scripts(pg->doc, sc, MAX_SCRIPT) : 0;
    if (!n || sys_stat(QJS, &st) != 0) return;
    int in[2], out[2];
    if (sys_pipe(in) < 0) return;
    if (sys_pipe(out) < 0) { sys_close(in[0]); sys_close(in[1]); return; }
    const char *argv[2] = { QJS, 0 };
    int fds[3] = { in[0], out[1], out[1] };
    pid = sys_spawn_ex(QJS, argv, fds);
    sys_close(in[0]); sys_close(out[1]);
    if (pid <= 0) { sys_close(in[1]); sys_close(out[0]); pid = -1; return; }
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
    if (!got_ready) { js_stop(); return; }
    sent_at = sys_time_ms();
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
    uint32_t c[8];
    int k;
    ntos_mutex_lock(&cmx);
    k = ncq; memcpy(c, cq, sizeof c); ncq = 0;
    ntos_mutex_unlock(&cmx);
    for (int i = 0; i < k && pid > 0; i++) {
        char line[24];
        int len = snprintf(line, sizeof line, "c %u\n", (unsigned)c[i]);
        sent_at = sys_time_ms(); waiting++; clicking = 1;
        jwrite(0, line, (size_t)len);
    }
    if (pid > 0 && waiting > 0 && sys_time_ms() - sent_at > REPLY_MS) { br_log("NTOS: js unresponsive, killed"); js_stop(); }
}

void js_click(uint32_t node)                             /* UI thread */
{
    ntos_mutex_lock(&cmx);
    if (ncq < 8) cq[ncq++] = node;
    ntos_mutex_unlock(&cmx);
}
