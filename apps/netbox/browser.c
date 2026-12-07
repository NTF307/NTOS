/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Browser window: toolbar (back, forward, reload/stop, address bar), find bar, the page, a scroll bar and a status line.
 * Chrome colours come from the theme only; page colours come from the page's CSS (browser/paint.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "browser_priv.h"
#include "../../browser/pdf.h"
#include "../../gui/theme.h"

const struct br_backend *br_backend;


void br_log(const char *m) { if (br_backend && br_backend->log) br_backend->log(br_backend->ctx, m); }
#define log_msg br_log

/* ---- geometry ---------------------------------------------------------------------------------------------------- */
static struct ntos_rect r_back(void) { return ntos_rect_make(PAD, 6, 64, BTN_H); }
static struct ntos_rect r_fwd(void) { return ntos_rect_make(PAD + 70, 6, 78, BTN_H); }
static struct ntos_rect r_reload(void) { return ntos_rect_make(PAD + 154, 6, 72, BTN_H); }
static struct ntos_rect r_addr(const struct app *a)
{
    int x = PAD + 234;
    return ntos_rect_make(x, 6, a->content.w - x - 2 * PAD - 96, BTN_H);          /* leaves room for the Bookmarks button */
}
static int find_y(const struct br *b) { return TB_H + (b->ntabs > 1 ? TAB_H : 0) + 5; }
static struct ntos_rect r_find_field(const struct br *b) { return ntos_rect_make(PAD, find_y(b), 240, 28); }
static struct ntos_rect r_find_btn(const struct br *b, int i) { return ntos_rect_make(PAD + 248 + i * 74, find_y(b), 68, 28); }
static struct ntos_rect r_track(const struct ntos_rect *p) { return ntos_rect_make(p->x + p->w - SB_W, p->y, SB_W, p->h); }

static void thumb(const struct br *b, const struct ntos_rect *tr, int *ty, int *th_h)
{
    int vis = b->view_h, tot = b->content_h;
    int h = (int)((long)tr->h * vis / (tot > 0 ? tot : 1));
    if (h < 24) h = 24;
    int range = tr->h - h, mx = tot - vis;
    *th_h = h;
    *ty = tr->y + (mx > 0 ? (int)((long)range * b->scroll / mx) : 0);
}


static const uint16_t zoom_levels[] = { 50, 67, 80, 90, 100, 110, 125, 150, 175, 200, 250, 300 };
static int zoom_step(int z, int dir)
{
    int n = (int)(sizeof zoom_levels / sizeof zoom_levels[0]);
    if (dir > 0) { for (int i = 0; i < n; i++) if (zoom_levels[i] > z) return zoom_levels[i]; return zoom_levels[n - 1]; }
    for (int i = n - 1; i >= 0; i--) if (zoom_levels[i] < z) return zoom_levels[i];
    return zoom_levels[0];
}
static void ctx_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th);
static int zbuf_grow(struct app *a, size_t px)
{
    struct br *b = B(a);
    uint32_t *n = app_alloc(a, px * 4);
    if (!n) return 0;
    if (b->zbuf) app_free(a, b->zbuf);
    b->zbuf = n; b->zcap = px;
    return 1;
}

/* Zoom to `z` percent (clamped; 0 = back to 100). The page is laid out again for the new width. */
static void set_zoom(struct app *a, int z)
{
    struct br *b = B(a);
    if (z <= 0) z = 100;
    if (z < ZOOM_MIN) z = ZOOM_MIN;
    if (z > ZOOM_MAX) z = ZOOM_MAX;
    struct ntos_rect p = r_page(a, b);
    if (z < 100 && (size_t)(p.w * 100 / z) * (size_t)(p.h * 100 / z) > ZOOM_MAX_PX) return;     /* would not fit the offscreen budget */
    int old = zoom_of(b);
    b->zoom = z == 100 ? 0 : z;
    if (z != old) {
        hs_zoom_set(a, b->url[0] ? b->url : b->want, z);                 /* remembered for this site */
        int top = b->scroll;
        b->scroll = top * old / z;
        update_geometry(a);
        char m[48];
        snprintf(m, sizeof m, "Zoom %d%%", z);
        br_say(a, m);
        log_msg(z > 100 ? "NTOS: browser zoom in" : "NTOS: browser zoom out");
    }
    app_invalidate(a);
}

void update_geometry(struct app *a)
{
    struct br *b = B(a);
    struct ntos_rect p = r_vpage(a, b);
    b->view_w = p.w - SB_W > 0 ? p.w - SB_W : 1;
    b->view_h = p.h > 0 ? p.h : 1;
    b->content_h = b->lay ? b->lay->height : 0;
    set_scroll(b, b->scroll);
}

/* ---- history and navigation -------------------------------------------------------------------------------------- */
void set_addr_text(struct app *a, const char *s)
{
    struct br *b = B(a);
    te_set_text(&b->addr, s, strlen(s));
}

static void clear_selection(struct br *b)
{
    memset(&b->sel_a, 0, sizeof b->sel_a);
    memset(&b->sel_b, 0, sizeof b->sel_b);
    memset(&b->find_cur, 0, sizeof b->find_cur);
}

void drop_page(struct app *a)
{
    struct br *b = B(a);
    b->in_drag = 0; b->kb_sc = 0;
    if (b->lay) { b_layout_free(b->lay); br_backend->mem->free(br_backend->mem->ctx, b->lay); b->lay = 0; }
    if (b->pg) { b_page_unref(b->pg); b->pg = 0; }
    clear_selection(b);
    b->hover_link = b->down_link = 0;
    b->hover_url[0] = 0;
    b->content_h = 0;
}

/* Start loading `url`. push: record it in the history. restore: scroll to apply when the page arrives (or -1). */
void br_say(struct app *a, const char *text)
{
    snprintf(B(a)->status, sizeof B(a)->status, "%s", text);
    app_invalidate(a);
}

/* A new empty entry after the current one (the oldest goes when the list is full). */
static void hist_push(struct br *b)
{
    if (b->nhist && b->hpos >= 0) b->hist[b->hpos].scroll = b->scroll;
    if (b->hpos + 1 < MAX_HIST) {
        b->nhist = b->hpos + 2;
        b->hpos++;
    } else {
        memmove(&b->hist[0], &b->hist[1], sizeof b->hist[0] * (MAX_HIST - 1));
        b->nhist = MAX_HIST; b->hpos = MAX_HIST - 1;
    }
    memset(&b->hist[b->hpos], 0, sizeof b->hist[0]);
}

/* post: a form submission (NULL = GET). redact: the URL carries form data, so the status line shows it without the query. */
void br_navigate(struct app *a, const char *url, const struct b_req *post, int push, int restore, int redact)
{
    struct br *b = B(a);
    b->dl_failed = 0;
    char u[URL_MAX];
    snprintf(u, sizeof u, "%s", url);
    const char *frag = b_url_fragment(u);
    b->anchor[0] = 0; b->anchor_on = 0;
    if (frag && *frag) { snprintf(b->anchor, sizeof b->anchor, "%s", frag); b->anchor_on = 1; }
    b_url_strip_fragment(u);
    { int sz = hs_zoom_get(a, u); b->zoom = sz == 100 ? 0 : sz; }          /* a site has its own zoom */
    if (push) {
        hist_push(b);
        snprintf(b->hist[b->hpos].url, URL_MAX, "%s", u);
        b->hist[b->hpos].posted = post != 0;
    }
    if (!redact) b->warn[0] = 0;
    b->gen++;
    b->req_w = 0;
    b->js_mask = 0; b->pend_link = 0; b->pend_form = 0; b->nojs = 0;
    b->loading = 1; b->have_err = 0; b->got_first = 0;
    b->restore = restore; b->restore_on = restore >= 0;
    snprintf(b->want, sizeof b->want, "%s", u);
    {
        char shown[URL_MAX];
        snprintf(shown, sizeof shown, "%s", u);
        char *q = redact ? strchr(shown, '?') : 0;
        if (q) strcpy(q, "?...");
        if (b->warn[0]) snprintf(b->status, sizeof b->status, "%s - loading %s", b->warn, shown);
        else snprintf(b->status, sizeof b->status, "Loading %s", shown);
    }
    update_geometry(a);
    if (!b->pg) set_addr_text(a, u);
    br_backend->navigate(br_backend->ctx, u, post, b->view_w, b->view_h, b->gen);
    log_msg("NTOS: browser navigate");
    app_invalidate(a);
}

static void start_nav(struct app *a, const char *url, int push, int restore) { br_navigate(a, url, 0, push, restore, 0); }

/* Reload: a page that came from a POST is fetched again with GET, never resent silently */
static void reload(struct app *a)
{
    struct br *b = B(a);
    if (!b->url[0]) return;
    if (b->hpos >= 0 && b->hist[b->hpos].posted) b->post_note = 1;
    start_nav(a, b->url, 0, b->scroll);
}

static void go_input(struct app *a)
{
    struct br *b = B(a);
    size_t n;
    const char *t = te_flatten(&b->addr, &n);
    char u[URL_MAX];
    if (!t || b_url_from_input(t, u, sizeof u) != 0) {
        snprintf(b->status, sizeof b->status, "Not an address I can open: use http, https or file");
        app_invalidate(a);
        return;
    }
    b->focus = F_PAGE;
    start_nav(a, u, 1, -1);
}

static void go_hist(struct app *a, int delta)
{
    struct br *b = B(a);
    int np = b->hpos + delta;
    if (np < 0 || np >= b->nhist) return;
    b->hist[b->hpos].scroll = b->scroll;
    if (b->pg && b->got_first && !b->loading && b->docser && b->hist[b->hpos].doc == b->docser && b->hist[np].doc == b->docser) {
        b->hpos = np;                                               /* same document (a pushState or fragment entry): no reload, scripts get popstate */
        snprintf(b->url, sizeof b->url, "%s", b->hist[np].url);
        b_url_strip_fragment(b->url);
        set_addr_text(a, b->hist[np].url);
        set_scroll(b, b->hist[np].scroll);
        if ((b->js_mask & 48) && br_backend->event) br_backend->event(br_backend->ctx, 'p', b->hist[np].st, b->hist[np].url);
        app_invalidate(a);
        return;
    }
    b->hpos = np;
    if (b->hist[np].posted) b->post_note = 1;                       /* a POST result is reloaded with GET, not resent */
    start_nav(a, b->hist[np].url, 0, b->hist[np].scroll);
}

static void stop_load(struct app *a)
{
    struct br *b = B(a);
    if (!b->loading) return;
    br_backend->cancel(br_backend->ctx);
    b->gen++;                                                       /* whatever still arrives is stale */
    b->loading = 0;
    snprintf(b->status, sizeof b->status, "Stopped");
    app_invalidate(a);
}

static void resolve_link(const struct br *b, const struct b_node *link, char *out, size_t cap)
{
    const char *href = link ? b_attr(link, "href") : 0;
    out[0] = 0;
    if (!href || !b->pg) return;
    char base[URL_MAX];
    const char *docu = b->url[0] ? b->url : b->pg->url;               /* the address pushState set, not the one the page was loaded from */
    snprintf(base, sizeof base, "%s", docu);
    if (b->pg->doc->base_href && *b->pg->doc->base_href) { char t[URL_MAX]; if (b_url_resolve(docu, b->pg->doc->base_href, t, sizeof t) == 0) snprintf(base, sizeof base, "%s", t); }
    if (b_url_resolve(base, href, out, cap) != 0) out[0] = 0;
}

static void go_url(struct app *a, const char *u, int replace);

static void follow_link(struct app *a, const struct b_node *link)
{
    struct br *b = B(a);
    char u[URL_MAX];
    resolve_link(b, link, u, sizeof u);
    if (!u[0] || (!b_url_is_http(u) && !b_url_is_file(u))) { snprintf(b->status, sizeof b->status, "This link type is not supported"); app_invalidate(a); return; }
    if (b_url_is_file(u) && b->url[0] && !b_url_is_file(b->url)) { snprintf(b->status, sizeof b->status, "Blocked: web pages cannot open local files"); log_msg("NTOS: browser blocked file link"); app_invalidate(a); return; }
    const char *tg = b_attr(link, "target");
    if (tg && !b_strneq_ci(tg, "_blank", 7)) tg = 0;
    if (tg) { tab_new(a, u); return; }                              /* target=_blank: a new tab (the user clicked it) */
    go_url(a, u, 0);
}

/* Open an absolute, already checked URL like a link does (replace: instead of adding a history entry). */
static void go_url(struct app *a, const char *u, int replace)
{
    struct br *b = B(a);
    char cur[URL_MAX], tgt[URL_MAX];
    snprintf(cur, sizeof cur, "%s", b->url);
    snprintf(tgt, sizeof tgt, "%s", u);
    b_url_strip_fragment(tgt);
    const char *frag = b_url_fragment(u);
    int y;
    if (b->lay && !strcmp(cur, tgt) && frag && *frag) {             /* same document: just scroll */
        if (b->nhist) b->hist[b->hpos].scroll = b->scroll;
        if (b_layout_anchor_y(b->lay, frag, &y)) set_scroll(b, y);
        if (replace) snprintf(b->hist[b->hpos].url, URL_MAX, "%s", u);
        else { hist_push(b); snprintf(b->hist[b->hpos].url, URL_MAX, "%s", u); b->hist[b->hpos].scroll = b->scroll; b->hist[b->hpos].doc = b->docser; }
        if ((b->js_mask & 48) && br_backend->event) br_backend->event(br_backend->ctx, 'p', 0, u);      /* popstate / hashchange for the page's scripts */
        app_invalidate(a);
        return;
    }
    start_nav(a, u, !replace, -1);
}

/* ---- results from the loader ------------------------------------------------------------------------------------- */
static void apply_scroll(struct br *b)
{
    int y;
    if (b->anchor_on && b->lay && b_layout_anchor_y(b->lay, b->anchor, &y)) set_scroll(b, y);
    else if (b->restore_on) set_scroll(b, b->restore);
}

static int key_default(struct app *a, const struct ntos_event *e);

/* keydown / keyup for the page's scripts. When they listen for cancelable keys (js_mask bit 128) a key down is held until they answer
 * (BRE_KEYA): preventDefault stops what the browser would do with it. Returns 1 when the key is held (or dropped, queue full), else 0. */
static int key_event(struct app *a, const struct ntos_event *e, int kind)
{
    struct br *b = B(a);
    if (!(b->js_mask & 4) || !br_backend->event || (b->focus != F_PAGE && b->focus != F_CTL)) return 0;
    char buf[10];
    const char *n = 0;
    switch (e->key) {
    case KEY_ENTER: n = "Enter"; break;       case KEY_ESC: n = "Escape"; break;      case KEY_BACKSPACE: n = "Backspace"; break;
    case KEY_TAB: n = "Tab"; break;           case KEY_DELETE: n = "Delete"; break;   case KEY_HOME: n = "Home"; break;
    case KEY_END: n = "End"; break;           case KEY_PGUP: n = "PageUp"; break;     case KEY_PGDN: n = "PageDown"; break;
    case KEY_LEFT: n = "ArrowLeft"; break;    case KEY_RIGHT: n = "ArrowRight"; break; case KEY_UP: n = "ArrowUp"; break;
    case KEY_DOWN: n = "ArrowDown"; break;    case KEY_SPACE: n = " "; break;
    }
    if (!n && e->codepoint >= 0x20 && e->codepoint != 0x7F) { buf[b_utf8_encode(e->codepoint, buf)] = 0; n = buf; }
    if (!n && e->key >= KEY_A && e->key <= KEY_Z) { buf[0] = (char)('a' + e->key - KEY_A); buf[1] = 0; n = buf; }
    if (n) {
        char kb[24];                                                /* one hex digit of modifiers, then the key name */
        snprintf(kb, sizeof kb, "%x%s", (unsigned)(e->mods & 15), n);
        int hold = kind == 'K' && (b->js_mask & 128);
        if (hold && b->nkq >= 8) return 1;
        br_backend->event(br_backend->ctx, kind, bf_cur_id(a), kb);
        if (hold) { if (!b->nkq) b->kq_at = a->now; b->kq[b->nkq++] = *e; return 1; }
    }
    return 0;
}

/* The scripts have answered (or given up): let the held keys through, the first one only when it was not cancelled. */
static void keys_release(struct app *a, int all)
{
    struct br *b = B(a);
    while (b->nkq) {
        struct ntos_event e = b->kq[0];
        memmove(&b->kq[0], &b->kq[1], (size_t)(b->nkq - 1) * sizeof b->kq[0]);
        b->nkq--;
        if (!all) return;
        key_default(a, &e);
    }
    app_invalidate(a);
}

/* Scripts may only stay on their own site: the address of the page on screen and the target share scheme, host and port. */
int br_same_origin(const char *x, const char *y)
{
    const char *p = strstr(x, "://");
    const char *q = strstr(y, "://");
    if (!p || !q) return 0;
    size_t lx = (size_t)(p - x) + 3, ly = (size_t)(q - y) + 3;
    while (x[lx] && x[lx] != '/' && x[lx] != '?' && x[lx] != '#') lx++;
    while (y[ly] && y[ly] != '/' && y[ly] != '?' && y[ly] != '#') ly++;
    return lx == ly && b_strneq_ci(x, y, lx);
}

/* location.* / history.* from a script (BRE_NAV, BRE_PUSH) */
static void js_nav(struct app *a, const struct br_event *ev)
{
    struct br *b = B(a);
    const char *u = ev->err;
    if (!b->pg || !b->got_first) return;
    if (ev->kind == BRE_NAV && ev->final == 4) {                        /* window.open(url): a new tab, but only right after a click or key press */
        if (!b_url_is_http(u) || (b->url[0] && !b_url_is_http(b->url))) { snprintf(b->status, sizeof b->status, "Blocked: a script tried to open a new tab with that address"); log_msg("NTOS: browser popup blocked"); app_invalidate(a); return; }
        if (!b->user_ms || b->ctx_open || b->ntabs >= BR_MAX_TABS || a->now - b->user_ms > 2000) {
            snprintf(b->status, sizeof b->status, b->ntabs >= BR_MAX_TABS ? "Blocked: too many tabs" : "Blocked: this page tried to open a new tab without a click");
            log_msg("NTOS: browser popup blocked");
            app_invalidate(a);
            return;
        }
        tab_new(a, u);
        return;
    }
    if (ev->kind == BRE_NAV && ev->final == 2) { reload(a); return; }
    if (ev->kind == BRE_NAV && ev->final == 3) { int d = atoi(u); if (d) go_hist(a, d); else reload(a); return; }
    if (!b_url_is_http(b->url) || !b_url_is_http(u) || !br_same_origin(u, b->url)) {
        snprintf(b->status, sizeof b->status, "Blocked: a script tried to leave this site");
        log_msg("NTOS: browser blocked script navigation");
        app_invalidate(a);
        return;
    }
    if (ev->kind == BRE_NAV) { go_url(a, u, ev->final == 1); return; }
    if (ev->final == 0) { hist_push(b); b->hist[b->hpos].scroll = b->scroll; }                        /* pushState: a new entry, no load */
    struct hist *h = &b->hist[b->hpos < 0 ? 0 : b->hpos];
    if (b->hpos < 0) { b->hpos = 0; b->nhist = 1; }
    snprintf(h->url, URL_MAX, "%s", u);
    h->doc = b->docser; h->st = ev->gen;
    snprintf(b->url, sizeof b->url, "%s", u);
    b_url_strip_fragment(b->url);
    set_addr_text(a, u);
    app_invalidate(a);
}

static void take_event(struct app *a, struct br_event *ev)
{
    struct br *b = B(a);
    const struct b_mem *m = br_backend->mem;
    if (ev->kind == BRE_DOWNLOAD) {
        snprintf(b->status, sizeof b->status, "%s", ev->err);
        b->dl_failed = ev->err[0] != 'S' && b->dl_url[0];
        dl_finished(a, ev->err);
        {
            char m[200];
            snprintf(m, sizeof m, "NTOS: browser download %s", ev->err[0] == 'S' ? "saved" : ev->err);
            log_msg(m);
            if (ev->err[0] == 'S') { snprintf(m, sizeof m, "NTOS: browser download %s", ev->err); log_msg(m); }       /* "Saved <file> (<n> bytes)" */
        }
        app_invalidate(a);
        return;
    }
    if (ev->kind == BRE_KEYA) {
        if (b->kskip > 0) { b->kskip--; return; }            /* the keys were let through already: this is the late answer */
        if (b->nkq) { struct ntos_event k = b->kq[0]; int cancelled = ev->final; keys_release(a, 0); b->kq_at = a->now; if (!cancelled) key_default(a, &k); app_invalidate(a); }
        return;
    }
    if (ev->kind == BRE_WATCH) {
        uint32_t id = (uint32_t)ev->final;
        int i;
        for (i = 0; i < b->nwatch && b->watch[i] != id; i++) {}
        if (i == b->nwatch && b->nwatch < B_RECT_MAX) { b->watch[b->nwatch] = id; b->wknown[b->nwatch] = 0; b->nwatch++; }
        b->wdirty = 1;
        return;
    }
    if (ev->kind == BRE_JS) {
        b->js_mask = ev->final;
        if (!ev->final) { b->kskip = 0; keys_release(a, 1); }
        if (!ev->final && b->pend_link) { const struct b_node *l = b->pend_link; b->pend_link = 0; follow_link(a, l); }
        if (!ev->final && b->pend_form) { const struct b_node *f = b->pend_form, *s = b->pend_sub; b->pend_form = 0; bf_submit_now(a, f, s); }
        return;
    }
    if (ev->kind == BRE_SUBMIT) { const struct b_node *f = b->pend_form, *s = b->pend_sub; b->pend_form = 0; if (f && !ev->final) bf_submit_now(a, f, s); return; }
    if (ev->kind == BRE_NOJS) { b->nojs = ev->final; log_msg(ev->final == 1 ? "NTOS: browser scripts off (switched off)" : "NTOS: browser scripts off (no add-on)"); app_invalidate(a); return; }
    if (ev->kind == BRE_FORM) { bf_submit_id(a, (uint32_t)ev->final); return; }
    if (ev->kind == BRE_NAV || ev->kind == BRE_PUSH) { js_nav(a, ev); return; }
    if (ev->kind == BRE_VALUE) { bf_set_value(a, (uint32_t)ev->final, ev->gen, ev->blob ? ev->blob : ev->err, ev->blob ? strlen(ev->blob) : strlen(ev->err)); return; }
    if (ev->kind == BRE_CLICK) { const struct b_node *l = b->pend_link; b->pend_link = 0; if (l && !ev->final) follow_link(a, l); return; }
    if (ev->gen != b->gen) {                                        /* stale: release what it carries */
        if (ev->lay) { b_layout_free(ev->lay); m->free(m->ctx, ev->lay); }
        if (ev->pg) b_page_unref(ev->pg);
        return;
    }
    if (ev->kind == BRE_ERROR) {
        b->loading = 0;
        if (!b->pg) { b->have_err = 1; snprintf(b->err, sizeof b->err, "%s", ev->err); }
        snprintf(b->status, sizeof b->status, "Failed: %s%s", ev->err, br_backend->download && strstr(ev->err, "cannot display") ? " - Ctrl+S saves it to /disk" : "");
        char msg[200];
        snprintf(msg, sizeof msg, "NTOS: browser error %s", ev->err);
        log_msg(msg);
        app_invalidate(a);
        return;
    }
    int new_doc = !b->pg || b->pg != ev->pg;
    if (new_doc) b->sum_id = b->down_sum = 0;
    struct b_layout *old_lay = b->lay;
    struct b_page *old_pg = b->pg;
    b->in_drag = 0; b->kb_sc = 0;                                   /* its scroll box dies with the old layout */
    b->lay = ev->lay; b->pg = ev->pg;                               /* takes over the event's reference */
    if (old_lay) { b_layout_free(old_lay); m->free(m->ctx, old_lay); }
    if (old_pg) b_page_unref(old_pg);
    if (new_doc) {
        clear_selection(b);
        b->hover_link = b->down_link = 0;
        b->hover_url[0] = 0;
        b->selecting = 0;
        b->find_ver++;
        snprintf(b->url, sizeof b->url, "%s", b->pg->url);
        b->docser++;
        if (b->nhist && b->hpos >= 0) { snprintf(b->hist[b->hpos].url, URL_MAX, "%s", b->url); b->hist[b->hpos].doc = b->docser; b->hist[b->hpos].st = 0; }
        set_addr_text(a, b->url);
        app_set_title(a, b->pg->title[0] ? b->pg->title : b->url, 0);
        b->scroll = 0;
        b->got_first = 1;
        b->have_err = 0;
        bf_new_doc(a);
        b->nwatch = 0; b->wdirty = 0; b->vknown = 0; b->wlay = 0;
        if (b->nkq) { b->nkq = 0; b->kskip = 0; }
    }
    bf_layout(a);
    update_geometry(a);
    if (new_doc || ev->final) apply_scroll(b);
    if (ev->final) {
        b->loading = 0;
        if (!b->pg->posted) hs_record(a, b->url, b->pg->title);
        if (b->hpos >= 0 && b->hpos < b->nhist) b->hist[b->hpos].posted = b->pg->posted != 0;
        if (b->post_note) snprintf(b->status, sizeof b->status, "Done - this page came from a form: it was loaded again with GET, the form was not resent");
        else if (b->lay && b->lay->cut) snprintf(b->status, sizeof b->status, "Done - page too large: shown in part");
        else if (b->warn[0]) snprintf(b->status, sizeof b->status, "%s", b->warn);
        else snprintf(b->status, sizeof b->status, "Done");
        b->post_note = 0;
        log_msg("NTOS: browser page ready");
    } else {
        snprintf(b->status, sizeof b->status, "Loading images (%d/%d)", b->pg->nimg, b->pg->nimg_wanted);
    }
    app_invalidate(a);
}

/* ---- find -------------------------------------------------------------------------------------------------------- */
static void find_update(struct app *a, int from_top)
{
    struct br *b = B(a);
    size_t n;
    const char *t = te_flatten(&b->find, &n);
    snprintf(b->find_text, sizeof b->find_text, "%s", t ? t : "");
    b->find_count = b->lay ? b_find_count(b->lay, b->find_text) : 0;
    memset(&b->find_cur, 0, sizeof b->find_cur);
    if (from_top && b->find_count) {
        int y;
        if (b_find_next(b->lay, b->find_text, 0, 0, &b->find_cur, &y)) set_scroll(b, y - b->view_h / 3);
    }
    app_invalidate(a);
}

static void find_step(struct app *a, int back)
{
    struct br *b = B(a);
    if (!b->lay || !b->find_text[0]) return;
    int y;
    struct b_pos p;
    if (b_find_next(b->lay, b->find_text, b->find_cur.box ? &b->find_cur : 0, back, &p, &y)) {
        b->find_cur = p;
        set_scroll(b, y - b->view_h / 3);
    }
    app_invalidate(a);
}

static void open_find(struct app *a)
{
    struct br *b = B(a);
    b->find_open = 1;
    b->focus = F_FIND;
    te_select_all(&b->find);
    update_geometry(a);
    find_update(a, 0);
}

static void close_find(struct app *a)
{
    struct br *b = B(a);
    b->find_open = 0;
    b->find_text[0] = 0;
    b->find_count = 0;
    memset(&b->find_cur, 0, sizeof b->find_cur);
    b->focus = F_PAGE;
    update_geometry(a);
    app_invalidate(a);
}

/* ---- painting ---------------------------------------------------------------------------------------------------- */
static int img_pixels(void *u, const struct b_node *n, const uint32_t **px, int *w, int *h, int *stride)
{
    const struct b_page *pg = u;
    const struct b_pimg *p = pg ? b_page_image(pg, n) : 0;
    if (!p || !p->px) return 0;
    *px = p->px; *w = p->w; *h = p->h; *stride = p->w;
    return 1;
}

static void img_shown(void *u, const struct b_node *n) { if (u) b_page_anim_mark(u, n); }

static int img_svg(void *u, const struct b_node *n, const struct b_node **svg)
{
    const struct b_page *pg = u;
    const struct b_pimg *p = pg ? b_page_image(pg, n) : 0;
    if (!p || !p->svg) return 0;
    *svg = p->svg;
    return 1;
}

static struct ntos_rect r_dl_cancel(const struct app *a) { return ntos_rect_make(a->content.w - 78, a->content.h - STATUS_H + 2, 70, STATUS_H - 4); }

static void centered(struct ntos_gc *gc, const struct ntos_rect *r, int dy, const struct ntos_font *f, const char *s, uint32_t col)
{
    int w = ntos_font_width(f, s, (int)strlen(s));
    ntos_font_draw(gc, f, r->x + (r->w - w) / 2, r->y + r->h / 2 + dy, s, -1, col);
}

/* One line of advice for the usual failures (the message itself comes from the fetch layer). */
/* A failed secure handshake ("TLS: <reason>" from the fetch layer): the plain-words cause and what it means. No way around it from here. */
static int is_tls_err(const char *e) { return !strncmp(e, "TLS: ", 5); }
static const char *tls_cause(const char *e)
{
    e += 5;
    if (strstr(e, "trusted root") || strstr(e, "not a CA") || strstr(e, "issuer")) return "The certificate was issued by an authority this browser does not trust (or is self-signed).";
    if (strstr(e, "expired")) return "The site's certificate has expired or is not valid yet. Check that the clock is right.";
    if (strstr(e, "time unknown")) return "The clock is not set, so the certificate dates cannot be checked.";
    if (strstr(e, "host name") || strstr(e, "server name")) return "The certificate belongs to a different site than the one you asked for.";
    if (strstr(e, "certificate")) return "The site's certificate is damaged or not acceptable.";
    return "The secure handshake with the site failed.";
}
static const char *err_hint(const char *e)
{
    if (strstr(e, "resolve") || strstr(e, "DNS") || strstr(e, "dns")) return "Check the address for typing mistakes.";
    if (strstr(e, "connect") || strstr(e, "timed out") || strstr(e, "timeout")) return "Check the network connection (Settings > Network), then try again.";
    if (strstr(e, "blocked")) return "A web page may not open files on this computer.";
    if (strstr(e, "too large")) return "The page is bigger than this browser can hold in memory.";
    if (strstr(e, "cannot display")) return "NTOS cannot show this kind of file.";
    if (strstr(e, "scheme")) return "Only http, https and file addresses can be opened.";
    if (strstr(e, "redirect")) return "The site keeps sending the browser in circles.";
    return "Press F5 or choose Try again.";
}

/* The error page's two buttons: Try again, and Save to /disk (fetches the address as a file, for what the browser cannot show). */
static struct ntos_rect err_btn(const struct ntos_rect *pr, int i)
{
    int w = 140, gap = 12, x0 = pr->x + (pr->w - (2 * w + gap)) / 2;
    return ntos_rect_make(x0 + i * (w + gap), pr->y + pr->h / 2 + 44, w, NTOS_CTRL_H);
}

static int can_save(const struct br *b) { return br_backend->download && (!strncmp(b->want, "http://", 7) || !strncmp(b->want, "https://", 8)); }

static void save_download(struct app *a)
{
    struct br *b = B(a);
    if (!can_save(b)) { br_say(a, "Nothing to save here"); return; }
    snprintf(b->dl_url, sizeof b->dl_url, "%s", b->want);
    b->dl_failed = 0;
    br_backend->download(br_backend->ctx, b->dl_url);
    dl_started(a, b->dl_url);
    br_say(a, "Saving to /disk...");
}

void br_retry_url(struct app *a, const char *url)
{
    struct br *b = B(a);
    if (!url[0] || !br_backend->download) return;
    snprintf(b->dl_url, sizeof b->dl_url, "%s", url);
    b->dl_failed = 0;
    br_backend->download(br_backend->ctx, b->dl_url);
    dl_started(a, b->dl_url);
    br_say(a, "Resuming the download...");
}

/* the status line's Retry: the same address again (the worker resumes the half file when the server allows it) */
static void retry_download(struct app *a)
{
    struct br *b = B(a);
    if (!b->dl_url[0]) return;
    char url[URL_MAX];
    snprintf(url, sizeof url, "%s", b->dl_url);
    br_retry_url(a, url);
}

/* Ctrl+P: the page on screen as a PDF in /disk (raster A4 pages, see browser/pdf.c) */
static void print_pdf(struct app *a)
{
    struct br *b = B(a);
    if (!b->lay || !br_backend->save_pdf) { br_say(a, "Nothing to print here"); return; }
    if (b->loading) { br_say(a, "Wait for the page to finish loading"); return; }
    int rc = br_backend->save_pdf(br_backend->ctx, 0, 0, 0, 0, 0, 0);                          /* room on /disk? before the work */
    if (rc < 0) { br_say(a, rc == -NTOS_ENOSPC ? "Not printed: the disk is full" : "Not printed: no /disk to save to"); br_log(rc == -NTOS_ENOSPC ? "NTOS: browser print failed full" : "NTOS: browser print failed"); return; }
    struct b_view v;
    memset(&v, 0, sizeof v);
    v.theme = &ntos_theme_light;                                                               /* paper is white */
    struct b_paint_env env = { img_pixels, b->pg, img_svg, 0 };
    uint8_t *pdf;
    size_t len;
    int pages, cut;
    char m[160], name[80];
    rc = b_pdf_build(b->lay, &v, &env, te_ra, a, &pdf, &len, &pages, &cut);
    b_layout_scroll(b->lay, 0, b->scroll);
    if (rc) { b_pdf_message(0, rc, 0, 0, 0, 0, m, sizeof m); br_say(a, m); return; }
    rc = br_backend->save_pdf(br_backend->ctx, b->pg ? b->pg->title : 0, b->url, pdf, len, name, sizeof name);
    te_ra(a, pdf, 0);
    b_pdf_message(1, rc, name, pages, cut, len, m, sizeof m);
    br_say(a, m);
    if (rc) { br_log(rc == -NTOS_ENOSPC ? "NTOS: browser print failed full" : "NTOS: browser print failed"); return; }
    snprintf(m, sizeof m, "NTOS: browser printed pdf %s %d", name, pages);
    br_log(m);
}

static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct br *b = B(a);
    update_geometry(a);
    struct ntos_rect all = a->content;
    ntos_fill_rect(gc, &all, th->bg);
    const struct ntos_font *fui = ntos_font_get(NTOS_FONT_UI), *fsm = ntos_font_get(NTOS_FONT_UI_SMALL), *fh = ntos_font_get(NTOS_FONT_UI_LARGE);

    /* toolbar */
    struct ntos_rect rb = r_back(), rf = r_fwd(), rr = r_reload(), ra = r_addr(a);
    app_button(a, gc, th, &rb, "Back", b->hpos > 0 ? 0 : NTOS_UI_DISABLED);
    app_button(a, gc, th, &rf, "Forward", b->hpos + 1 < b->nhist ? 0 : NTOS_UI_DISABLED);
    app_button(a, gc, th, &rr, b->loading ? "Stop" : "Reload", b->url[0] || b->loading ? 0 : NTOS_UI_DISABLED);
    bm_paint_button(a, gc, th);
    struct ntos_rect ain = ntos_rect_inset(ra, 2);
    te_set_view(&b->addr, &ain);
    te_paint(&b->addr, gc, th, b->focus == F_ADDR && !a->nov, a->blink_on);
    ntos_rect_outline(gc, &ra, b->focus == F_ADDR ? th->accent : th->border);

    tab_paint(a, gc, th);

    /* find bar */
    if (b->find_open) {
        struct ntos_rect fr = r_find_field(b), fin = ntos_rect_inset(fr, 2);
        te_set_view(&b->find, &fin);
        te_paint(&b->find, gc, th, b->focus == F_FIND && !a->nov, a->blink_on);
        ntos_rect_outline(gc, &fr, b->focus == F_FIND ? th->accent : th->border);
        struct ntos_rect p = r_find_btn(b, 0), n = r_find_btn(b, 1), c = r_find_btn(b, 2);
        app_button(a, gc, th, &p, "Prev", 0);
        app_button(a, gc, th, &n, "Next", 0);
        app_button(a, gc, th, &c, "Close", 0);
        char cnt[48];
        size_t k = 0;
        if (b->find_text[0]) { cnt[0] = 0; app_cat_u(cnt, sizeof cnt, (uint64_t)b->find_count); app_cat(cnt, sizeof cnt, b->find_count == 1 ? " match" : " matches"); k = 1; }
        if (k) ntos_font_draw(gc, fui, c.x + c.w + 12, c.y + 6, cnt, -1, b->find_count ? th->text_dim : th->danger);
    }

    /* page */
    struct ntos_rect pr = r_page(a, b);
    struct ntos_rect old = ntos_gc_push_clip(gc, &pr);
    if (b->lay && b->lay->root) {
        struct b_view v;
        memset(&v, 0, sizeof v);
        v.theme = th; v.x = pr.x; v.y = pr.y - b->scroll;
        v.sel_a = b->sel_a; v.sel_b = b->sel_b;
        if (b->find_open && b->find_text[0]) { v.find = b->find_text; v.find_cur = b->find_cur; }
        struct ntos_rect pc = ntos_rect_make(pr.x, pr.y, pr.w - SB_W, pr.h);
        struct ntos_rect o2 = ntos_gc_push_clip(gc, &pc);
        struct b_paint_env env = { img_pixels, b->pg, img_svg, img_shown };
        if (b->pg) b_page_anim_begin(b->pg);
        b_layout_scroll(b->lay, 0, b->scroll);
        int z = zoom_of(b);
        if (z == 100) {
            b_paint(gc, b->lay, &v, &env);
            bf_paint(a, gc, th, &pr);
        } else {                                                        /* zoomed: paint the page at its own size, then scale it to the window */
            struct ntos_rect vp = r_vpage(a, b);
            int vw = vp.w, vh = vp.h;
            size_t need = (size_t)vw * (size_t)vh;
            if (need > ZOOM_MAX_PX || (need > b->zcap && !zbuf_grow(a, need))) { b->zoom = 100; app_invalidate(a); }
            else {
                struct ntos_surface zs = { b->zbuf, vw, vh, vw, 0 };
                struct ntos_gc zg;
                ntos_gc_init(&zg, &zs);
                struct ntos_rect all = ntos_rect_make(0, 0, vw, vh), zp = all;
                ntos_fill_rect(&zg, &all, th->surface);
                v.x = 0; v.y = -b->scroll;
                b_paint(&zg, b->lay, &v, &env);
                bf_paint(a, &zg, th, &zp);
                struct ntos_rect src = ntos_rect_make(0, 0, vw - SB_W, vh);
                ntos_blit_scaled(gc, &pc, &zs, &src);
            }
        }
        ntos_gc_restore_clip(gc, o2);
        struct ntos_rect tr = r_track(&pr);
        ntos_fill_rect(gc, &tr, th->bg);
        ntos_ui_scrollbar(gc, th, &tr, b->scroll, b->view_h, b->content_h);
    } else {
        ntos_fill_rect(gc, &pr, th->surface);
        if (b->have_err && is_tls_err(b->err)) {
            char host[128];
            const char *u = b->url[0] ? b->url : b->want, *h = strstr(u, "://");
            h = h ? h + 3 : u;
            size_t n = 0;
            while (h[n] && h[n] != 47 && h[n] != 63 && h[n] != 35) n++;      /* up to the first / ? # */
            if (n >= sizeof host) n = sizeof host - 1;
            memcpy(host, h, n); host[n] = 0;
            centered(gc, &pr, -92, fh, "Your connection is not private", th->danger);
            centered(gc, &pr, -56, fui, host, th->text);
            centered(gc, &pr, -30, fui, tls_cause(b->err), th->text);
            centered(gc, &pr, -8, fui, b->err + 5, th->text_dim);
            centered(gc, &pr, 14, fui, "Nothing was sent to the site. Someone may be pretending to be it.", th->text_dim);
            struct ntos_rect bk = err_btn(&pr, 0), rt = err_btn(&pr, 1);
            app_button(a, gc, th, &bk, "Go back", b->hpos > 0 ? NTOS_UI_DEFAULT : NTOS_UI_DEFAULT | NTOS_UI_DISABLED);
            app_button(a, gc, th, &rt, "Try again", 0);
        } else if (b->have_err) {
            centered(gc, &pr, -62, fh, "This page can't be loaded", th->text);
            centered(gc, &pr, -26, fui, b->url, th->text_dim);
            centered(gc, &pr, -4, fui, b->err, th->danger);
            centered(gc, &pr, 20, fui, err_hint(b->err), th->text_dim);
            struct ntos_rect tr = err_btn(&pr, 0), sv = err_btn(&pr, 1);
            app_button(a, gc, th, &tr, "Try again", NTOS_UI_DEFAULT);
            app_button(a, gc, th, &sv, "Save to /disk", can_save(b) ? 0 : NTOS_UI_DISABLED);
        } else if (b->loading) {
            centered(gc, &pr, -8, fui, "Loading...", th->text_dim);
        } else {
            struct ntos_rect top = ntos_rect_make(pr.x, pr.y, pr.w, 0);
            centered(gc, &top, 18, fh, "NTOS Browser", th->text);
            centered(gc, &top, 48, fui, "Type an address above and press Enter.", th->text_dim);
            if (!b->start_blank) { hs_session_paint(a, gc, th, &pr); bm_start_paint(a, gc, th, &pr); }
        }
    }
    ntos_gc_restore_clip(gc, old);

    hs_paint(a, gc, th);

    /* status line */
    struct ntos_rect sr = ntos_rect_make(0, a->content.h - STATUS_H, a->content.w, STATUS_H);
    ntos_fill_rect(gc, &sr, th->surface_alt);
    ntos_hline(gc, 0, sr.y, sr.w, th->border);
    const char *st = b->hover_url[0] ? b->hover_url : b->status;
    struct ntos_rect sc = ntos_rect_inset(sr, 0);
    struct ntos_rect sold = ntos_gc_push_clip(gc, &sc);
    int stw = sr.w - 20;
    if (b->dl_on) {                                                 /* download: "NN%" bar and a Cancel button at the right */
        struct ntos_rect cb = r_dl_cancel(a), bar = ntos_rect_make(cb.x - 150, sr.y + 7, 140, STATUS_H - 14);
        int pct = b->dl_total ? (int)(b->dl_got >= b->dl_total ? 100 : b->dl_got * 100 / b->dl_total) : -1;
        char t[48];
        if (pct >= 0) snprintf(t, sizeof t, "Downloading %d%% (%lu KB)", pct, b->dl_got >> 10);
        else snprintf(t, sizeof t, "Downloading %lu KB", b->dl_got >> 10);
        ntos_rect_outline(gc, &bar, th->border);
        struct ntos_rect fl = ntos_rect_make(bar.x + 1, bar.y + 1, pct >= 0 ? (bar.w - 2) * pct / 100 : 0, bar.h - 2);
        if (fl.w > 0) ntos_fill_rect(gc, &fl, th->accent);
        app_button(a, gc, th, &cb, "Cancel", 0);
        stw = bar.x - 20;
        st = t;
    }
    if (b->dl_failed && !b->dl_on) {                                 /* a failed download: Retry at the right */
        struct ntos_rect cb = r_dl_cancel(a);
        app_button(a, gc, th, &cb, "Retry", 0);
        stw = cb.x - 20;
    }
    if (b->nojs && !b->dl_on) {                                      /* scripts on this page are not running */
        const char *h = b->nojs == 1 ? "JavaScript is off" : "JavaScript add-on not available";
        int hw = ntos_font_width(fsm, h, (int)strlen(h));
        ntos_font_draw(gc, fsm, sr.w - hw - 10, sr.y + 5, h, -1, th->accent);
        stw = sr.w - hw - 40;
    }
    if (!b->dl_on && !b->dl_failed && b->lay) {                      /* right end: the connection and the zoom */
        int rx = (b->nojs ? stw : sr.w) - 10;
        int z = zoom_of(b);
        char zt[16];
        const char *sec = !strncmp(b->url, "https://", 8) ? "Secure (HTTPS)" : !strncmp(b->url, "http://", 7) ? "Not secure" : "";
        if (z != 100) {
            snprintf(zt, sizeof zt, "%d%%", z);
            rx -= ntos_font_width(fsm, zt, (int)strlen(zt));
            ntos_font_draw(gc, fsm, rx, sr.y + 5, zt, -1, th->text);
            rx -= 16;
        }
        if (*sec) {
            rx -= ntos_font_width(fsm, sec, (int)strlen(sec));
            ntos_font_draw(gc, fsm, rx, sr.y + 5, sec, -1, sec[0] == 'N' ? th->danger : th->text_dim);
            rx -= 16;
        }
        if (rx - 20 < stw) stw = rx - 20;
    }
    ntos_font_draw_ellipsis(gc, fsm, 10, sr.y + 5, st, -1, stw, th->text_dim);
    ntos_gc_restore_clip(gc, sold);
    bm_paint(a, gc, th);
    dl_paint(a, gc, th);
    hs_sug_paint(a, gc, th);
    ctx_paint(a, gc, th);
}

/* ---- events ------------------------------------------------------------------------------------------------------ */
static void select_all(struct br *b)
{
    struct b_pos p0, p1;
    if (b->lay && b_nearest_pos(b->lay, 0, 0, &p0) && b_nearest_pos(b->lay, 1 << 20, 1 << 24, &p1)) { b->sel_a = p0; b->sel_b = p1; }
}

static void copy_selection(struct app *a)
{
    struct br *b = B(a);
    if (!b->lay || !b->sel_a.box || !a->env->clip) return;
    size_t cap = 1 << 16;
    char *buf = app_alloc(a, cap);
    if (!buf) return;
    size_t n = b_extract_text(b->lay, b->sel_a, b->sel_b, buf, cap);
    if (n) a->env->clip->set(a->env->clip->ctx, buf, n);
    app_free(a, buf);
}

static void hover_at(struct app *a, int x, int y)
{
    struct br *b = B(a);
    struct ntos_rect pr = r_vpage(a, b);
    const struct b_node *l = 0;
    if (b->lay && x >= pr.x && x < pr.x + pr.w - SB_W && y >= pr.y && y < pr.y + pr.h) {
        struct b_hit h;
        b_layout_scroll(b->lay, 0, b->scroll);
        if (b_hit_test(b->lay, x - pr.x, y - pr.y + b->scroll, &h)) l = h.link;
    }
    if (l != b->hover_link) {
        b->hover_link = l;
        resolve_link(b, l, b->hover_url, sizeof b->hover_url);
        app_invalidate(a);
    }
}

static int page_mouse(struct app *a, const struct ntos_event *e)
{
    struct br *b = B(a);
    struct ntos_rect pr = r_vpage(a, b), tr = r_track(&pr);
    int inside = ntos_rect_contains(&pr, e->x, e->y);
    if (!b->lay && !b->loading && !b->have_err && !b->start_blank) { struct ntos_rect rp = r_page(a, b); if (hs_session_mouse(a, e, &rp) || bm_start_mouse(a, e, &rp)) return 1; }
    if (e->type == NTOS_EV_MOUSE_WHEEL) {
        if (!inside) return 0;
        if (e->mods & NTOS_MOD_CTRL) { set_zoom(a, zoom_step(zoom_of(b), e->wheel > 0 ? 1 : -1)); return 1; }          /* Ctrl+wheel */
        if (b->lay && e->x < pr.x + pr.w - SB_W) {                               /* an inner scroll box under the pointer takes it first */
            b_layout_scroll(b->lay, 0, b->scroll);
            int wd = -e->wheel * LINE_STEP, horiz = (e->mods & NTOS_MOD_SHIFT) != 0;                 /* shift + wheel scrolls sideways */
            if (b_scroll_wheel(b->lay, e->x - pr.x, e->y - pr.y + b->scroll, horiz ? wd : 0, horiz ? 0 : wd)) { app_invalidate(a); return 1; }
        }
        set_scroll(b, b->scroll - e->wheel * LINE_STEP);
        b->anchor_on = b->restore_on = 0;
        app_invalidate(a);
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == 1) {
        if (!inside) return 0;
        b->focus = F_PAGE;
        if (ntos_rect_contains(&tr, e->x, e->y)) {
            int ty, th_h;
            thumb(b, &tr, &ty, &th_h);
            if (e->y >= ty && e->y < ty + th_h) { b->sb_drag = 1; b->sb_grab = e->y - ty; }
            else set_scroll(b, b->scroll + (e->y < ty ? -1 : 1) * (b->view_h - 40));
            b->anchor_on = b->restore_on = 0;
            app_invalidate(a);
            return 1;
        }
        if (!b->lay) return 1;
        struct b_hit h = { 0 };
        int px = e->x - pr.x, py = e->y - pr.y + b->scroll;
        b_layout_scroll(b->lay, 0, b->scroll);
        b->kb_sc = b_scroller_at(b->lay, px, py);
        int sp = b_scroll_press(b->lay, px, py, &b->in_sd);
        if (sp) { b->in_drag = sp == 1; app_invalidate(a); return 1; }
        b->down_x = e->x; b->down_y = e->y; b->moved = 0;
        b->down_link = b_hit_test(b->lay, px, py, &h) ? h.link : 0;
        b->down_sum = 0;
        b->down_el = 0;
        for (const struct b_node *n = h.box ? h.box->node : 0; n; n = n->parent) if (n->type == B_NODE_ELEMENT) { b->down_el = n->id; break; }
        if (h.box && !b->down_link)                                              /* inside a <summary>: remember it for the click */
            for (const struct b_node *n = h.box->node; n; n = n->parent)
                if (n->tag == B_T_summary && n->parent && n->parent->tag == B_T_details) { b->down_sum = n->id; break; }
        struct b_pos p;
        if (b_nearest_pos(b->lay, px, py, &p)) {
            int dbl = b->last_click_ms && a->now - b->last_click_ms <= (uint64_t)a->dbl_ms && iabs(e->x - b->last_x) <= 4 && iabs(e->y - b->last_y) <= 4;
            b->last_click_ms = dbl ? 0 : a->now; b->last_x = e->x; b->last_y = e->y;
            if (dbl) {                                                          /* double-click: the word under the pointer */
                b_word_at(p, &b->sel_a, &b->sel_b);
                b->selecting = 0; b->down_link = 0;
                log_msg("NTOS: browser select word");
            } else if ((e->mods & NTOS_MOD_SHIFT) && b->sel_a.box) {            /* Shift+click: extend the selection to here */
                b->sel_b = p; b->selecting = 1; b->moved = 1; b->down_link = 0;
                log_msg("NTOS: browser select extend");
            } else { b->sel_a = b->sel_b = p; b->selecting = 1; }
        }
        app_invalidate(a);
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_MOVE) {
        if (b->in_drag && b->lay) { b_scroll_drag(&b->in_sd, e->x - pr.x, e->y - pr.y + b->scroll); app_invalidate(a); return 1; }
        if (b->sb_drag) {
            int ty, th_h;
            thumb(b, &tr, &ty, &th_h);
            int range = tr.h - th_h, mx = max_scroll(b);
            if (range > 0) set_scroll(b, (int)((long)(e->y - b->sb_grab - tr.y) * mx / range));
            app_invalidate(a);
            return 1;
        }
        if (b->selecting && b->lay) {
            if (iabs(e->x - b->down_x) + iabs(e->y - b->down_y) > 3) b->moved = 1;
            if (b->moved) {
                if (e->y < pr.y) set_scroll(b, b->scroll - 24);
                else if (e->y >= pr.y + pr.h) set_scroll(b, b->scroll + 24);
                struct b_pos p;
                if (b_nearest_pos(b->lay, e->x - pr.x, e->y - pr.y + b->scroll, &p)) b->sel_b = p;
                app_invalidate(a);
            }
            return 1;
        }
        hover_at(a, e->x, e->y);
        return 0;
    }
    if (e->type == NTOS_EV_MOUSE_UP && e->button == 1) {
        if (b->in_drag) { b->in_drag = 0; return 1; }
        if (b->sb_drag) { b->sb_drag = 0; return 1; }
        if (b->selecting) {
            b->selecting = 0;
            if (!b->moved) {
                memset(&b->sel_a, 0, sizeof b->sel_a); memset(&b->sel_b, 0, sizeof b->sel_b);
                const struct b_node *l = b->down_link;
                b->down_link = 0;
                if ((b->js_mask & 1) && br_backend->click && b->down_el) {          /* the page's scripts see the click first */
                    br_backend->click(br_backend->ctx, b->down_el);
                    if (l) { b->pend_link = l; b->pend_at = a->now; }
                } else if (l && (e->mods & NTOS_MOD_CTRL)) {                        /* Ctrl+click: the link in a new tab */
                    char lu[URL_MAX];
                    resolve_link(b, l, lu, sizeof lu);
                    if (b_url_is_http(lu)) tab_new(a, lu); else follow_link(a, l);
                } else if (l) follow_link(a, l);
                if (!l && b->down_sum && br_backend->toggle) { b->sum_id = b->down_sum; br_backend->toggle(br_backend->ctx, b->sum_id, b->view_w, b->view_h); }
                b->down_sum = 0;
            }
            app_invalidate(a);
            return 1;
        }
    }
    return 0;
}

/* ---- right-click menu: Copy, Select all, and for a link: open in a new tab, copy the address ------------------------------------ */
enum { CX_COPY = 1, CX_ALL, CX_NEWTAB, CX_COPYLINK };
#define CX_ROW 26
#define CX_W 200
static struct ntos_rect ctx_rect(const struct app *a, const struct br *b)
{
    int h = b->ctx_n * CX_ROW + 2, x = b->ctx_x, y = b->ctx_y;
    if (x + CX_W > a->content.w) x = a->content.w - CX_W;
    if (y + h > a->content.h) y = a->content.h - h;
    return ntos_rect_make(x < 0 ? 0 : x, y < 0 ? 0 : y, CX_W, h);
}
static const char *ctx_label(int act)
{
    return act == CX_COPY ? "Copy" : act == CX_ALL ? "Select all" : act == CX_NEWTAB ? "Open link in new tab" : "Copy link address";
}
static void ctx_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct br *b = B(a);
    if (!b->ctx_open) return;
    const struct ntos_font *fui = ntos_font_get(NTOS_FONT_UI);
    struct ntos_rect p = ctx_rect(a, b);
    ntos_fill_rect(gc, &p, th->menu_bg);
    ntos_rect_outline(gc, &p, th->menu_border);
    for (int i = 0; i < b->ctx_n; i++) {
        struct ntos_rect r = ntos_rect_make(p.x + 1, p.y + 1 + i * CX_ROW, p.w - 2, CX_ROW);
        int dis = b->ctx_act[i] == CX_COPY && !b->sel_a.box;
        if (i == b->ctx_hover && !dis) ntos_fill_rect(gc, &r, th->surface_alt);
        ntos_font_draw(gc, fui, r.x + 10, r.y + (r.h - fui->ascent - fui->descent) / 2, ctx_label(b->ctx_act[i]), -1, dis ? th->text_disabled : th->text);
    }
}
/* Right button on the page (virt = the event in page px, raw = where it happened on screen). */
static int ctx_open_at(struct app *a, const struct ntos_event *raw, const struct ntos_event *virt)
{
    struct br *b = B(a);
    struct ntos_rect pr = r_vpage(a, b);
    if (!b->lay || !ntos_rect_contains(&pr, virt->x, virt->y) || virt->x >= pr.x + pr.w - SB_W) return 0;
    struct b_hit h;
    b_layout_scroll(b->lay, 0, b->scroll);
    const struct b_node *l = b_hit_test(b->lay, virt->x - pr.x, virt->y - pr.y + b->scroll, &h) ? h.link : 0;
    b->ctx_n = 0;
    b->ctx_act[b->ctx_n++] = CX_COPY;
    b->ctx_act[b->ctx_n++] = CX_ALL;
    b->ctx_url[0] = 0;
    if (l) resolve_link(b, l, b->ctx_url, sizeof b->ctx_url);
    if (b->ctx_url[0]) { b->ctx_act[b->ctx_n++] = CX_NEWTAB; b->ctx_act[b->ctx_n++] = CX_COPYLINK; }
    b->ctx_x = raw->x; b->ctx_y = raw->y; b->ctx_hover = -1; b->ctx_open = 1;
    log_msg("NTOS: browser context menu");
    app_invalidate(a);
    return 1;
}
static int ctx_mouse(struct app *a, const struct ntos_event *e)
{
    struct br *b = B(a);
    if (!b->ctx_open) return 0;
    struct ntos_rect p = ctx_rect(a, b);
    int in = ntos_rect_contains(&p, e->x, e->y), i = in ? (e->y - p.y - 1) / CX_ROW : -1;
    if (i >= b->ctx_n) i = -1;
    if (e->type == NTOS_EV_MOUSE_MOVE) { if (i != b->ctx_hover) { b->ctx_hover = i; app_invalidate(a); } return in; }
    if (e->type == NTOS_EV_MOUSE_UP || e->type == NTOS_EV_MOUSE_WHEEL) return in;
    if (e->type != NTOS_EV_MOUSE_DOWN) return 0;
    b->ctx_open = 0;
    app_invalidate(a);
    if (!in || i < 0) return in;                                     /* click elsewhere: close, and let it act */
    switch (b->ctx_act[i]) {
    case CX_COPY: copy_selection(a); break;
    case CX_ALL: select_all(b); break;
    case CX_NEWTAB: tab_new(a, b->ctx_url); break;
    case CX_COPYLINK: if (a->env->clip) a->env->clip->set(a->env->clip->ctx, b->ctx_url, strlen(b->ctx_url)); break;
    }
    return 1;
}

static void dialog_done(struct app *a, int id, int result, const char *text) { if (!bf_dialog_done(a, id, result, text)) bm_dialog_done(a, id, result, text); }

static int event(struct app *a, const struct ntos_event *e)
{
    struct br *b = B(a);
    if (e->type == NTOS_EV_MOUSE_DOWN || e->type == NTOS_EV_KEY_DOWN) b->user_ms = a->now;
    struct ntos_rect rb = r_back(), rf = r_fwd(), rr = r_reload(), ra = r_addr(a);

    if (ctx_mouse(a, e)) return 1;
    if ((e->type == NTOS_EV_MOUSE_DOWN || e->type == NTOS_EV_MOUSE_MOVE || e->type == NTOS_EV_MOUSE_UP) && hs_sug_mouse(a, e)) return 1;
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == 1) {
        struct ntos_rect dc = r_dl_cancel(a);
        if (b->dl_on && ntos_rect_contains(&dc, e->x, e->y)) { br_backend->cancel(br_backend->ctx); return 1; }
        if (b->dl_failed && !b->dl_on && ntos_rect_contains(&dc, e->x, e->y)) { retry_download(a); return 1; }
        if (ntos_rect_contains(&rb, e->x, e->y)) { go_hist(a, -1); return 1; }
        if (ntos_rect_contains(&rf, e->x, e->y)) { go_hist(a, 1); return 1; }
        if (ntos_rect_contains(&rr, e->x, e->y)) {
            if (b->loading) stop_load(a); else reload(a);
            return 1;
        }
        if (ntos_rect_contains(&ra, e->x, e->y)) {
            if (b->focus != F_ADDR) { b->focus = F_ADDR; te_select_all(&b->addr); }
            else te_event(&b->addr, e, a->now);
            app_invalidate(a);
            return 1;
        }
        if (b->find_open) {
            struct ntos_rect ff = r_find_field(b), p = r_find_btn(b, 0), n = r_find_btn(b, 1), c = r_find_btn(b, 2);
            if (ntos_rect_contains(&ff, e->x, e->y)) { b->focus = F_FIND; te_event(&b->find, e, a->now); app_invalidate(a); return 1; }
            if (ntos_rect_contains(&p, e->x, e->y)) { find_step(a, 1); return 1; }
            if (ntos_rect_contains(&n, e->x, e->y)) { find_step(a, 0); return 1; }
            if (ntos_rect_contains(&c, e->x, e->y)) { close_find(a); return 1; }
        }
        if (b->have_err && !b->lay) {
            struct ntos_rect pr = r_page(a, b);
            struct ntos_rect tr = err_btn(&pr, 0), sv = err_btn(&pr, 1);
            if (is_tls_err(b->err)) {                                   /* "Go back" and "Try again"; there is no way to open the page anyway */
                if (ntos_rect_contains(&tr, e->x, e->y)) { if (b->hpos > 0) go_hist(a, -1); return 1; }
                if (ntos_rect_contains(&sv, e->x, e->y) && b->want[0]) { start_nav(a, b->want, 0, -1); return 1; }
                return 0;
            }
            if (ntos_rect_contains(&tr, e->x, e->y) && b->want[0]) { start_nav(a, b->want, 0, -1); return 1; }
            if (ntos_rect_contains(&sv, e->x, e->y) && can_save(b)) { save_download(a); return 1; }
        }
    }
    if ((e->type == NTOS_EV_MOUSE_MOVE || e->type == NTOS_EV_MOUSE_UP) && (b->focus == F_ADDR || b->focus == F_FIND) && !b->selecting) {
        struct textedit *t = b->focus == F_ADDR ? &b->addr : &b->find;
        if (t->drag) { te_event(t, e, a->now); app_invalidate(a); return 1; }
    }
    if (dl_mouse(a, e)) return 1;
    if (bm_mouse(a, e)) return 1;
    if (hs_mouse(a, e)) return 1;
    if (tab_mouse(a, e)) return 1;
    if (e->type == NTOS_EV_MOUSE_DOWN && (e->button == NTOS_BTN_BACK || e->button == NTOS_BTN_FORWARD)) {      /* mouse side buttons */
        go_hist(a, e->button == NTOS_BTN_BACK ? -1 : 1);
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_DOWN || e->type == NTOS_EV_MOUSE_UP || e->type == NTOS_EV_MOUSE_MOVE || e->type == NTOS_EV_MOUSE_WHEEL) {
        struct ntos_event ze;
        const struct ntos_event *raw = e;
        int z = zoom_of(b);
        if (z != 100 && b->lay) {                                       /* into page px: the page area is scaled around its top-left corner */
            struct ntos_rect pr = r_page(a, b);
            ze = *e;
            if (ze.y >= pr.y) ze.y = pr.y + (ze.y - pr.y) * 100 / z;
            if (ze.x >= pr.x + pr.w - SB_W) { struct ntos_rect vp = r_vpage(a, b); ze.x = vp.x + vp.w - SB_W + (ze.x - (pr.x + pr.w - SB_W)); }
            else ze.x = pr.x + (ze.x - pr.x) * 100 / z;
            e = &ze;
        }
        if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_RIGHT && !hs_open(a) && ctx_open_at(a, raw, e)) return 1;
        if (bf_mouse(a, e)) return 1;
        if (page_mouse(a, e)) return 1;
        return 0;
    }
    if (e->type == NTOS_EV_KEY_UP) {
        key_event(a, e, 'k');
        if (b->focus == F_ADDR) te_event(&b->addr, e, a->now);
        else if (b->focus == F_FIND) te_event(&b->find, e, a->now);
        else if (b->focus == F_CTL) bf_key(a, e);
        return 1;
    }
    if (e->type != NTOS_EV_KEY_DOWN) return 0;

    int ctrl = (e->mods & NTOS_MOD_CTRL) != 0, alt = (e->mods & NTOS_MOD_ALT) != 0, shift = (e->mods & NTOS_MOD_SHIFT) != 0;
    int ch = (int)e->codepoint;
    /* global shortcuts */
    if (b->ctx_open && e->key == KEY_ESC) { b->ctx_open = 0; app_invalidate(a); return 1; }
    if (hs_key(a, e)) return 1;
    if (dl_key(a, e)) return 1;
    if (bm_key(a, e)) return 1;
    if (tab_key(a, e)) return 1;
    if (ctrl && (e->key == 0x0B || ch == 'h' || ch == 'H')) { hs_toggle(a); return 1; }                                                 /* Ctrl+H: history */
    if (ctrl && (ch == '+' || ch == '=' || e->key == 0x2E || e->key == 0x57)) { set_zoom(a, zoom_step(zoom_of(b), 1)); return 1; }                                          /* Ctrl+plus */
    if (ctrl && (ch == '-' || ch == '_' || e->key == 0x2D || e->key == 0x56)) { set_zoom(a, zoom_step(zoom_of(b), -1)); return 1; }                                         /* Ctrl+minus */
    if (ctrl && (ch == '0' || e->key == 0x27 || e->key == 0x62)) { set_zoom(a, 100); return 1; }                                                                               /* Ctrl+0 */
    if (ctrl && (ch == 'p' || ch == 'P' || e->key == 0x13)) { print_pdf(a); return 1; }                                               /* Ctrl+P: PDF */
    if (ctrl && (ch == 's' || ch == 'S' || e->key == 0x16)) { save_download(a); return 1; }                                             /* Ctrl+S */
    if (ctrl && (ch == 'd' || ch == 'D' || e->key == 0x07)) { bm_toggle_page(a); return 1; }                                          /* Ctrl+D */
    if (ctrl && (ch == 'j' || ch == 'J' || e->key == 0x0D)) { dl_toggle(a); return 1; }                                                                  /* Ctrl+J: downloads */
    if (ctrl && (ch == 'b' || ch == 'B' || e->key == 0x05)) { bm_toggle(a); return 1; }                                                                  /* Ctrl+B */
    if (ctrl && (e->key == 0x0F || ch == 'l' || ch == 'L')) { b->focus = F_ADDR; te_select_all(&b->addr); app_invalidate(a); return 1; }   /* Ctrl+L */
    if (ctrl && (e->key == 0x09 || ch == 'f' || ch == 'F')) { open_find(a); return 1; }                                                      /* Ctrl+F */
    if (e->key == KEY_F5 || (ctrl && e->key == 0x15)) { reload(a); return 1; }                                                            /* F5, Ctrl+R */
    if (alt && e->key == KEY_LEFT) { go_hist(a, -1); return 1; }
    if (alt && e->key == KEY_RIGHT) { go_hist(a, 1); return 1; }
    if (e->key == KEY_F3) { if (!b->find_open) open_find(a); else find_step(a, shift); return 1; }
    if (alt && e->key == KEY_HOME && b->home[0]) { b->focus = F_PAGE; start_nav(a, b->home, 1, -1); return 1; }
    if (key_event(a, e, 'K')) return 1;
    return key_default(a, e);
}

/* what the browser does with a key down once the page's scripts have had their say */
static int key_default(struct app *a, const struct ntos_event *e)
{
    struct br *b = B(a);
    int ctrl = (e->mods & NTOS_MOD_CTRL) != 0, shift = (e->mods & NTOS_MOD_SHIFT) != 0;
    int ch = (int)e->codepoint;
    (void)ch;
    if (b->focus == F_CTL) { if (bf_key(a, e)) return 1; }
    if (e->key == KEY_TAB && b->focus == F_PAGE && bf_has_controls(a)) { if (bf_key(a, e)) return 1; }

    if ((b->focus == F_ADDR || b->focus == F_PAGE) && !b->lay && !b->loading && !b->have_err && !b->start_blank && bm_start_key(a, e)) return 1;
    if (b->focus == F_ADDR) {
        if (hs_sug_key(a, e)) return 1;                                  /* a suggestion picked with the arrows opens; Enter without a pick goes to what was typed */
        if (e->key == KEY_ENTER || e->key == 0x58) { go_input(a); return 1; }
        if (e->key == KEY_ESC) { set_addr_text(a, b->url); b->focus = F_PAGE; app_invalidate(a); return 1; }
        te_event(&b->addr, e, a->now);
        app_invalidate(a);
        return 1;
    }
    if (b->focus == F_FIND) {
        if (e->key == KEY_ENTER || e->key == 0x58) { find_step(a, shift); return 1; }
        if (e->key == KEY_ESC) { close_find(a); return 1; }
        unsigned r = te_event(&b->find, e, a->now);
        if (r & TE_CHANGED) find_update(a, 1);
        app_invalidate(a);
        return 1;
    }
    /* page focus */
    if (ctrl && (ch == 'c' || ch == 'C' || e->key == 0x06)) { copy_selection(a); return 1; }
    if (ctrl && (ch == 'a' || ch == 'A' || e->key == 0x04)) { select_all(b); app_invalidate(a); return 1; }
    if (e->key == KEY_ESC) {
        if (b->dl_on) br_backend->cancel(br_backend->ctx);
        else if (b->loading) stop_load(a);
        else { clear_selection(b); app_invalidate(a); }
        return 1;
    }
    if (e->key == KEY_ENTER && b->sum_id && b->lay && br_backend->toggle) { br_backend->toggle(br_backend->ctx, b->sum_id, b->view_w, b->view_h); return 1; }
    if (b->kb_sc && b->lay) {                                            /* the inner scroll box last clicked in gets the keys it can use */
        struct b_scroller *sc = b->kb_sc;
        int dx = 0, dy = 0;
        if (e->key == KEY_DOWN) dy = LINE_STEP;
        else if (e->key == KEY_UP) dy = -LINE_STEP;
        else if (e->key == KEY_RIGHT) dx = LINE_STEP;
        else if (e->key == KEY_LEFT) dx = -LINE_STEP;
        else if (e->key == KEY_PGDN || (e->key == KEY_SPACE && !shift)) dy = sc->view_h - 20;
        else if (e->key == KEY_PGUP || (e->key == KEY_SPACE && shift)) dy = -(sc->view_h - 20);
        else if (e->key == KEY_HOME) dy = -sc->scroll;
        else if (e->key == KEY_END) dy = sc->content_h;
        if ((dx || dy) && b_scroller_move(sc, dx, dy)) { app_invalidate(a); return 1; }
    }
    int step = 0;
    if (e->key == KEY_DOWN) step = LINE_STEP;
    else if (e->key == KEY_UP) step = -LINE_STEP;
    else if (e->key == KEY_PGDN || (e->key == KEY_SPACE && !shift)) step = b->view_h - 40;
    else if (e->key == KEY_PGUP || (e->key == KEY_SPACE && shift)) step = -(b->view_h - 40);
    if (step) { set_scroll(b, b->scroll + step); b->anchor_on = b->restore_on = 0; app_invalidate(a); return 1; }
    if (e->key == KEY_HOME) { set_scroll(b, 0); app_invalidate(a); return 1; }
    if (e->key == KEY_END) { set_scroll(b, max_scroll(b)); app_invalidate(a); return 1; }
    return 0;
}

/* The boxes of the elements the page's scripts read the layout of, and the view, go to the script process whenever they changed. */
static void js_layout_sync(struct app *a)
{
    struct br *b = B(a);
    if (!(b->js_mask & 64) || !br_backend->event || !b->lay) return;
    char t[64];
    if (b->nwatch && (b->wlay != b->lay || b->wdirty)) {
        int r[B_RECT_MAX][4];
        b_layout_node_rects(b->lay, b->watch, b->nwatch, r);
        for (int i = 0; i < b->nwatch; i++) {
            if (b->wknown[i] && !memcmp(b->wr[i], r[i], sizeof r[i])) continue;
            memcpy(b->wr[i], r[i], sizeof r[i]); b->wknown[i] = 1;
            snprintf(t, sizeof t, "%d %d %d %d", r[i][0], r[i][1], r[i][2], r[i][3]);
            br_backend->event(br_backend->ctx, 'b', b->watch[i], t);
        }
        b->wlay = b->lay; b->wdirty = 0;
    }
    int v[6] = { b->view_w, b->view_h, 0, b->scroll, b->lay->width, b->lay->height };
    if (!b->vknown || memcmp(v, b->vsent, sizeof v)) {
        memcpy(b->vsent, v, sizeof v); b->vknown = 1;
        snprintf(t, sizeof t, "%d %d %d %d %d %d", v[0], v[1], v[2], v[3], v[4], v[5]);
        br_backend->event(br_backend->ctx, 'v', 0, t);
    }
}

/* ---- lifecycle ---------------------------------------------------------------------------------------------------- */
static void tick(struct app *a, uint64_t now)
{
    struct br *b = B(a);
    struct br_event ev;
    int guard = 0;
    while (guard++ < 8 && br_backend->poll(br_backend->ctx, &ev)) { take_event(a, &ev); free(ev.blob); ev.blob = 0; }
    hs_tick(a, now);
    /* resize: lay the page out again (no fetch, no parse) 150 ms after the width stopped changing, and only between loads */
    int hq = b->pg && b->pg->st.sheet.nbph > 0;                         /* the page has (min/max-height) queries: the height counts too */
    int seen = b->view_w + (hq ? b->view_h << 16 : 0);
    if (seen != b->w_seen) { b->w_seen = seen; b->w_seen_at = now; }
    else if (b->lay && !b->loading && (b->view_w != b->lay->viewport_w || (hq && b->view_h != b->lay->viewport_h)) && seen != b->req_w && now - b->w_seen_at >= 150) {
        b->req_w = seen;
        br_backend->relayout(br_backend->ctx, b->view_w, b->view_h);
    }
    if (br_backend->dl_progress) {                                      /* download progress: status line bar */
        unsigned long g = 0, t = 0;
        int on = br_backend->dl_progress(br_backend->ctx, &g, &t);
        if (on != b->dl_on || g != b->dl_got || t != b->dl_total) { b->dl_on = on; b->dl_got = g; b->dl_total = t; app_invalidate(a); }
        if (on && g && !b->dl_logged) { b->dl_logged = 1; log_msg("NTOS: browser download progress"); }
        if (!on) b->dl_logged = 0;
    }
    if (b->pend_form && now - b->pend_form_at > 800) { const struct b_node *f = b->pend_form, *s = b->pend_sub; b->pend_form = 0; bf_submit_now(a, f, s); }   /* no answer: send it */
    if (b->pend_link && now - b->pend_at > 800) { const struct b_node *l = b->pend_link; b->pend_link = 0; follow_link(a, l); }   /* no answer: follow it */
    if (b->nkq && now - b->kq_at > 800) { b->kskip += b->nkq; keys_release(a, 1); }   /* no answer: let the keys through */
    js_layout_sync(a);
    if (a->hidden != b->was_hidden) { b->was_hidden = a->hidden; log_msg(a->hidden ? "NTOS: browser animations paused (window hidden)" : "NTOS: browser animations resumed (window shown)"); }
    if (a->hidden) a->wants_fast = 0;                                   /* minimised or hidden: nothing is seen, so no frame ticks */
    else if (b->pg && b->lay && !b->loading) {                          /* animated GIFs: the ones painted on screen move on */
        uint64_t wake = 0;
        if (b_page_animate(b->pg, now, &wake)) app_invalidate(a);
        a->wants_fast = wake != 0;
    }
    if (b->loading) a->wants_fast = 0;
}

static void resized(struct app *a)
{
    update_geometry(a);                                                 /* the layout follows once the width has settled: see tick */
    app_invalidate(a);
}

/* /config/browser.conf: "start=bookmarks|duckduckgo|blank|<URL>" picks the start page (no key: the bookmark list when there are bookmarks, else DuckDuckGo) */
static void read_start_conf(char *out, size_t cap)
{
    char buf[512];
    out[0] = 0;
    long n = br_backend->load ? br_backend->load(br_backend->ctx, "browser.conf", buf, sizeof buf - 1) : -1;
    if (n <= 0) return;
    buf[n] = 0;
    for (char *l = buf; *l;) {
        char *e = strchr(l, 10);
        if (e) *e = 0;
        if (!strncmp(l, "start=", 6)) {
            size_t k = 0;
            for (const char *v = l + 6; *v && *v != 13 && k + 1 < cap; v++) out[k++] = *v;
            while (k && out[k - 1] == 32) k--;
            out[k] = 0;
        }
        if (!e) break;
        l = e + 1;
    }
}

static int init(struct app *a, const char *arg)
{
    struct br *b = B(a);
    if (!br_backend) return -1;
    te_init(&b->addr, te_ra, a, a->env->clip, TE_SINGLE);
    te_init(&b->find, te_ra, a, a->env->clip, TE_SINGLE);
    b->te_ok = 1;
    b->hpos = -1;
    a->wants_blink = 1;
    b->focus = F_ADDR;
    a->content = ntos_rect_make(0, 0, a->def->width, a->def->height);
    update_geometry(a);
    snprintf(b->home, sizeof b->home, "%s", "https://html.duckduckgo.com/html/");
    int list_start = bm_count(a) > 0;                                /* bookmarks exist: the list is the start page, unless start= / --home= says otherwise */
    {
        char sv[URL_MAX], u[URL_MAX];
        read_start_conf(sv, sizeof sv);
        if (!strcmp(sv, "bookmarks")) list_start = 1;
        else if (!strcmp(sv, "blank")) { list_start = 0; b->start_blank = 1; }
        else if (!strcmp(sv, "duckduckgo")) list_start = 0;
        else if (sv[0] && b_url_from_input(sv, u, sizeof u) == 0) { list_start = 0; snprintf(b->home, sizeof b->home, "%s", u); }
    }
    if (arg && !strncmp(arg, "--home=", 7)) {                       /* tests and kiosks: a different start page */
        list_start = 0;
        b->start_blank = 0;
        char u[URL_MAX];
        if (!strcmp(arg + 7, "bookmarks")) list_start = 1;
        else if (b_url_from_input(arg + 7, u, sizeof u) == 0) snprintf(b->home, sizeof b->home, "%s", u);
        arg = 0;
    }
    if (arg && *arg) {
        char u[URL_MAX];
        if (b_url_from_input(arg, u, sizeof u) == 0) { start_nav(a, u, 1, -1); b->focus = F_PAGE; }
        else set_addr_text(a, arg);
    } else if (b->start_blank) log_msg("NTOS: browser start page blank");
    else if (!list_start) {                                          /* no address: the start page */
        start_nav(a, b->home, 1, -1);
        b->focus = F_PAGE;
    } else log_msg("NTOS: browser start page");                    /* the bookmark list is shown */
    return 0;
}

static void done(struct app *a)
{
    struct br *b = B(a);
    if (br_backend) br_backend->cancel(br_backend->ctx);
    drop_page(a);
    if (b->zbuf) { app_free(a, b->zbuf); b->zbuf = 0; b->zcap = 0; }
    hs_session_save(a);                                          /* the tabs, before they go */
    tab_free(a);
    hs_free(a);
    bf_free(a);
    bm_free(a);
    dl_free(a);
    if (b->te_ok) { te_free(&b->addr); te_free(&b->find); }
}

const struct app_def app_browser = {
    .id = "browser", .name = "Browser", .width = 900, .height = 640,
    .state_size = sizeof(struct br), .nmenus = 0,
    .init = init, .done = done, .paint = paint, .event = event, .tick = tick, .dialog_done = dialog_done, .resized = resized,
};

void br_info(struct app *a, struct br_info *o)
{
    struct br *b = B(a);
    memset(o, 0, sizeof *o);
    o->loading = b->loading; o->has_page = b->lay != 0; o->has_error = b->have_err; o->scroll = b->scroll;
    o->content_h = b->content_h; o->view_h = b->view_h; o->view_w = b->view_w; o->nhist = b->nhist; o->hpos = b->hpos;
    o->find_open = b->find_open; o->find_count = b->find_count;
    snprintf(o->url, sizeof o->url, "%s", b->url);
    snprintf(o->title, sizeof o->title, "%s", b->pg ? b->pg->title : "");
    snprintf(o->status, sizeof o->status, "%s", b->status);
    snprintf(o->err, sizeof o->err, "%s", b->err);
    o->page = r_page(a, b); o->addr = r_addr(a); o->back = r_back(); o->fwd = r_fwd(); o->reload = r_reload();
    o->lay = b->lay;
}
