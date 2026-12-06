/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* The Downloads panel (Ctrl+J): this session's downloads, newest first, with Open (the viewer Files would use), Show (in Files) and Retry
 * (resumes a failed one). The worker reports each outcome as one BRE_DOWNLOAD line; the records are kept here from those lines. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "browser.h"
#include "browser_priv.h"
#include "../../gui/app/apps.h"

#define DL_MAX 8
#define DL_ROW 42
#define DL_W 580
#define DL_BTN_W 58
#define DL_HDR 34
#define DL_HB_W 118
enum { DS_RUNNING, DS_DONE, DS_FAILED };

struct dlrec { char url[URL_MAX], path[96], name[48], msg[96]; unsigned long size; int state; };
struct dlp { int n, open, sel; struct dlrec r[DL_MAX]; };       /* r[0] oldest */

static struct dlp *get(struct app *a, int create)
{
    struct br *b = B(a);
    if (!b->dlp && create) {
        b->dlp = app_realloc(a, 0, sizeof *b->dlp);
        if (!b->dlp) return 0;
        memset(b->dlp, 0, sizeof *b->dlp);
    }
    return b->dlp;
}

void dl_free(struct app *a)
{
    struct br *b = B(a);
    if (b->dlp) { app_free(a, b->dlp); b->dlp = 0; }
}

static int any_running(const struct dlp *p)
{
    for (int i = 0; i < p->n; i++) if (p->r[i].state == DS_RUNNING) return 1;
    return 0;
}

/* a download was handed to the worker: a new record (a retried one moves to the top) */
void dl_started(struct app *a, const char *url)
{
    struct dlp *p = get(a, 1);
    if (!p) return;
    struct dlrec keep;
    memset(&keep, 0, sizeof keep);
    for (int i = 0; i < p->n; i++)
        if (p->r[i].state == DS_FAILED && !strcmp(p->r[i].url, url)) {                 /* the same file again: keep its name */
            keep = p->r[i];
            memmove(&p->r[i], &p->r[i + 1], sizeof p->r[0] * (size_t)(p->n - i - 1));
            p->n--;
            break;
        }
    if (p->n == DL_MAX) { memmove(&p->r[0], &p->r[1], sizeof p->r[0] * (DL_MAX - 1)); p->n--; }
    struct dlrec *r = &p->r[p->n++];
    *r = keep;
    snprintf(r->url, sizeof r->url, "%s", url);
    r->state = DS_RUNNING;
    r->msg[0] = 0;
    p->sel = 0;
    if (!r->name[0]) {                                                                  /* until the file has a name: the URL's last segment */
        const char *e = url + strlen(url), *s = e;
        for (const char *q = url; *q; q++) if (*q == '?' || *q == '#') { e = q; break; }
        s = e;
        while (s > url && s[-1] != '/') s--;
        snprintf(r->name, sizeof r->name, "%.*s", (int)(e - s) < 47 ? (int)(e - s) : 47, s);
        if (!r->name[0]) snprintf(r->name, sizeof r->name, "download");
    }
    app_invalidate(a);
}

/* the worker's outcome line: "Saved <path> (<n> bytes)" or "Not saved: <why>" */
void dl_finished(struct app *a, const char *msg)
{
    struct dlp *p = get(a, 0);
    if (!p) return;
    struct dlrec *r = 0;
    for (int i = p->n - 1; i >= 0; i--) if (p->r[i].state == DS_RUNNING) { r = &p->r[i]; break; }
    if (!r) return;
    if (!strncmp(msg, "Saved ", 6)) {
        const char *par = strrchr(msg, '(');
        size_t pl = par ? (size_t)(par - (msg + 6)) : strlen(msg + 6);
        if (pl && par) pl--;                                                            /* the space before the "(" */
        snprintf(r->path, sizeof r->path, "%.*s", (int)(pl < sizeof r->path - 1 ? pl : sizeof r->path - 1), msg + 6);
        const char *sl = strrchr(r->path, '/');
        snprintf(r->name, sizeof r->name, "%s", sl ? sl + 1 : r->path);
        r->size = par ? strtoul(par + 1, 0, 10) : 0;
        r->state = DS_DONE;
    } else {
        r->state = DS_FAILED;
        snprintf(r->msg, sizeof r->msg, "%s", !strncmp(msg, "Not saved: ", 11) ? msg + 11 : msg);
    }
    app_invalidate(a);
}

void dl_toggle(struct app *a)
{
    struct dlp *p = get(a, 1);
    if (!p) return;
    p->open = !p->open;
    p->sel = 0;
    if (p->open) { char m[64]; snprintf(m, sizeof m, "NTOS: browser downloads panel %d", p->n); br_log(m); }
    app_invalidate(a);
}

int dl_open(struct app *a) { struct dlp *p = get(a, 0); return p && p->open; }

static struct ntos_rect panel(struct app *a, const struct dlp *p)
{
    int w = DL_W < a->content.w - 2 * PAD ? DL_W : a->content.w - 2 * PAD, rows = p->n ? p->n : 1;
    return ntos_rect_make(a->content.w - PAD - w, TB_H - 2, w, DL_HDR + rows * DL_ROW + 2);
}
static struct ntos_rect row_rect(const struct ntos_rect *pr, int i) { return ntos_rect_make(pr->x + 1, pr->y + DL_HDR + i * DL_ROW, pr->w - 2, DL_ROW); }
static struct ntos_rect btn_rect(const struct ntos_rect *rr, int k) { return ntos_rect_make(rr->x + rr->w - 8 - (k + 1) * DL_BTN_W - k * 6, rr->y + (rr->h - 28) / 2, DL_BTN_W, 28); }

static struct ntos_rect hb_rect(const struct ntos_rect *pr, int k) { return ntos_rect_make(pr->x + pr->w - 8 - (k + 1) * DL_HB_W - k * 6, pr->y + 3, DL_HB_W, 28); }

/* drop the finished and failed records (a running one stays) */
static void clear_finished(struct app *a, struct dlp *p)
{
    int w = 0;
    for (int i = 0; i < p->n; i++) if (p->r[i].state == DS_RUNNING) p->r[w++] = p->r[i];
    p->n = w;
    p->sel = 0;
    br_log("NTOS: browser downloads cleared");
    app_invalidate(a);
}

/* delete the .part files nothing can resume (no .part.url) */
static void clean_orphans(struct app *a)
{
    char m[96];
    int n = br_backend->clean_parts ? br_backend->clean_parts(br_backend->ctx) : 0;
    if (n < 0) { br_say(a, "A download is running; try again when it is done"); return; }
    snprintf(m, sizeof m, "NTOS: browser downloads orphans %d", n);
    br_log(m);
    snprintf(m, sizeof m, n ? "Deleted %d leftover partial download(s)" : "No leftover partial downloads", n);
    br_say(a, m);
}

static void fmt_size(char *out, size_t cap, unsigned long n)
{
    if (n < 1024) snprintf(out, cap, "%lu bytes", n);
    else if (n < 1024ul * 1024) snprintf(out, cap, "%lu KB", n >> 10);
    else snprintf(out, cap, "%lu.%lu MB", n >> 20, (n & 0xFFFFF) * 10 >> 20);
}

void dl_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct dlp *p = get(a, 0);
    if (!p || !p->open) return;
    struct br *b = B(a);
    const struct ntos_font *fui = ntos_font_get(NTOS_FONT_UI), *fsm = ntos_font_get(NTOS_FONT_UI_SMALL);
    struct ntos_rect pr = panel(a, p);
    ntos_fill_rect(gc, &pr, th->menu_bg);
    ntos_rect_outline(gc, &pr, th->menu_border);
    ntos_font_draw(gc, fui, pr.x + 10, pr.y + 5, "Downloads", -1, th->text);
    { struct ntos_rect c = hb_rect(&pr, 1), d = hb_rect(&pr, 0);
      app_button(a, gc, th, &c, "Clear finished", 0);
      app_button(a, gc, th, &d, "Delete orphans", 0); }
    if (!p->n) { ntos_font_draw(gc, fui, pr.x + 10, pr.y + DL_HDR + 10, "Nothing downloaded in this session.", -1, th->text_dim); return; }
    for (int i = 0; i < p->n; i++) {
        const struct dlrec *r = &p->r[p->n - 1 - i];
        struct ntos_rect rr = row_rect(&pr, i);
        if (i == p->sel) ntos_fill_rect(gc, &rr, th->surface_alt);
        struct ntos_rect sep = ntos_rect_make(rr.x, rr.y, rr.w, 1);
        ntos_fill_rect(gc, &sep, th->track);
        int nb = r->state == DS_DONE ? 2 : r->state == DS_FAILED ? 1 : 0;
        struct ntos_rect clip = ntos_rect_make(rr.x, rr.y, rr.w - 8 - nb * (DL_BTN_W + 6), rr.h), old = ntos_gc_push_clip(gc, &clip);
        char st[160], sz[24];
        ntos_color col = th->text_dim;
        if (r->state == DS_RUNNING) {
            int pct = b->dl_total ? (int)(b->dl_got >= b->dl_total ? 100 : b->dl_got * 100 / b->dl_total) : -1;
            if (pct >= 0) snprintf(st, sizeof st, "Downloading %d%% (%lu KB)", pct, b->dl_got >> 10);
            else snprintf(st, sizeof st, "Downloading %lu KB", b->dl_got >> 10);
            col = th->accent;
        } else if (r->state == DS_DONE) { fmt_size(sz, sizeof sz, r->size); snprintf(st, sizeof st, "Saved, %s - %s", sz, r->path); }
        else { snprintf(st, sizeof st, "Not saved: %s", r->msg); col = th->danger; }
        ntos_font_draw(gc, fui, rr.x + 10, rr.y + 4, r->name, -1, th->text);
        ntos_font_draw(gc, fsm, rr.x + 10, rr.y + 4 + fui->ascent + fui->descent + 2, st, -1, col);
        ntos_gc_restore_clip(gc, old);
        if (r->state == DS_DONE) {
            struct ntos_rect o = btn_rect(&rr, 1), s = btn_rect(&rr, 0);
            app_button(a, gc, th, &o, "Open", i == p->sel ? NTOS_UI_DEFAULT : 0);
            app_button(a, gc, th, &s, "Show", 0);
        } else if (r->state == DS_FAILED) {
            struct ntos_rect t = btn_rect(&rr, 0);
            app_button(a, gc, th, &t, "Retry", (i == p->sel ? NTOS_UI_DEFAULT : 0) | (any_running(p) ? NTOS_UI_DISABLED : 0));
        }
    }
}

static void do_open(struct app *a, const struct dlrec *r, int show)
{
    char m[160];
    const char *app = show ? "files" : app_for_file(r->name);
    if (!app) { br_say(a, "No application is available for this type of file"); return; }
    snprintf(m, sizeof m, "NTOS: browser downloads %s %s %s", show ? "show" : "open", app, r->path);
    br_log(m);
    if (a->env->launch) a->env->launch(a->env->ctx, app, r->path);
}

static void do_retry(struct app *a, struct dlp *p, const struct dlrec *r)
{
    if (any_running(p)) { br_say(a, "A download is already running"); return; }
    char url[URL_MAX];
    snprintf(url, sizeof url, "%s", r->url);
    br_retry_url(a, url);                                                               /* moves the record to the top */
}

/* the primary action of row i (Open for a saved file, Retry for a failed one) */
static void primary(struct app *a, struct dlp *p, int i)
{
    if (i < 0 || i >= p->n) return;
    struct dlrec r = p->r[p->n - 1 - i];
    if (r.state == DS_DONE) do_open(a, &r, 0);
    else if (r.state == DS_FAILED) do_retry(a, p, &r);
}

int dl_mouse(struct app *a, const struct ntos_event *e)
{
    struct dlp *p = get(a, 0);
    if (!p || !p->open) return 0;
    struct ntos_rect pr = panel(a, p);
    int in = ntos_rect_contains(&pr, e->x, e->y);
    if (e->type == NTOS_EV_MOUSE_MOVE || e->type == NTOS_EV_MOUSE_UP || e->type == NTOS_EV_MOUSE_WHEEL) return in;
    if (e->type != NTOS_EV_MOUSE_DOWN) return 0;
    if (!in) { p->open = 0; app_invalidate(a); return 0; }
    if (e->button != NTOS_BTN_LEFT) return 1;
    { struct ntos_rect c = hb_rect(&pr, 1), d = hb_rect(&pr, 0);
      if (ntos_rect_contains(&c, e->x, e->y)) { clear_finished(a, p); return 1; }
      if (ntos_rect_contains(&d, e->x, e->y)) { clean_orphans(a); return 1; } }
    for (int i = 0; i < p->n; i++) {
        struct ntos_rect rr = row_rect(&pr, i);
        if (!ntos_rect_contains(&rr, e->x, e->y)) continue;
        struct dlrec r = p->r[p->n - 1 - i];
        p->sel = i;
        if (r.state == DS_DONE) {
            struct ntos_rect o = btn_rect(&rr, 1), s = btn_rect(&rr, 0);
            if (ntos_rect_contains(&o, e->x, e->y)) do_open(a, &r, 0);
            else if (ntos_rect_contains(&s, e->x, e->y)) do_open(a, &r, 1);
        } else if (r.state == DS_FAILED) {
            struct ntos_rect t = btn_rect(&rr, 0);
            if (ntos_rect_contains(&t, e->x, e->y)) do_retry(a, p, &r);
        }
        app_invalidate(a);
        break;
    }
    return 1;
}

int dl_key(struct app *a, const struct ntos_event *e)
{
    struct dlp *p = get(a, 0);
    if (!p || !p->open) return 0;
    if (e->key == KEY_ESC) { p->open = 0; app_invalidate(a); return 1; }
    if (e->key == KEY_DOWN) { if (p->sel < p->n - 1) p->sel++; app_invalidate(a); return 1; }
    if (e->key == KEY_UP) { if (p->sel > 0) p->sel--; app_invalidate(a); return 1; }
    if (e->key == KEY_ENTER) { primary(a, p, p->sel); app_invalidate(a); return 1; }
    if (!(e->mods & (NTOS_MOD_CTRL | NTOS_MOD_ALT))) {
        if (e->codepoint == 'c' || e->codepoint == 'C') { clear_finished(a, p); return 1; }
        if (e->codepoint == 'd' || e->codepoint == 'D') { clean_orphans(a); return 1; }
    }
    return 0;
}
