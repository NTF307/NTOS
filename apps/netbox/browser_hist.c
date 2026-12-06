/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Browser history: the last HS_MAX pages visited (newest first), kept in /config/history.txt as "url<TAB>title" lines, shown by Ctrl+H, and
 * offered as address-bar suggestions together with the bookmarks. Local only. "history=0" in /config/browser.conf keeps nothing: no list, no
 * file writes. Colours: theme only. */
#include <stdio.h>
#include <string.h>
#include "browser.h"
#include "browser_priv.h"
#include "../../browser/histfile.h"

#define HS_MAX 200
#define HS_URL B_HF_URL
#define HS_TITLE B_HF_TITLE
#define HS_ROW 26
#define HS_HDR 36
#define HS_STORE "history.txt"
#define HS_FLUSH_MS 15000
#define HS_ZMAX 64
#define HS_ZSTORE "zoom.txt"
#define HS_SESSION "session.txt"
#define HS_SESSION_MS 30000
#define SG_MAX 6
#define SG_ROW 26

#define hent b_hf_entry
struct sug { char url[HS_URL], title[HS_TITLE]; int from_bm; };

struct hs {
    int nz, zdirty;                                  /* per-site zoom (host -> percent) */
    struct { char host[64]; uint16_t z; } zs[HS_ZMAX];
    struct hent sess[BR_MAX_TABS];                   /* the last session's tabs, offered on the start page when there were two or more */
    int sess_n, sess_off;                            /* sess_off: history was cleared; no session file until a page is shown again */
    uint32_t sess_hash; uint64_t sess_at;            /* what was written last, and when it was last looked at */
    int n, open, sel, top, hover, keep, dirty;
    uint64_t last_flush;
    struct hent e[HS_MAX];
    /* address-bar suggestions */
    char last[128];
    int sn, ssel;
    struct sug s[SG_MAX];
};

static struct hs *get(struct app *a, int create)
{
    struct br *b = B(a);
    if (!b->hs && create) {
        b->hs = app_realloc(a, 0, sizeof *b->hs);
        if (!b->hs) return 0;
        struct hs *h = b->hs;
        memset(h, 0, sizeof *h);
        h->sel = -1; h->hover = -1; h->ssel = -1; h->keep = 1;
        if (br_backend->load) {                                              /* history=0 in browser.conf */
            char cf[512];
            long n = br_backend->load(br_backend->ctx, "browser.conf", cf, sizeof cf - 1);
            if (n > 0) {
                cf[n] = 0;
                for (char *l = cf; *l;) {
                    char *e = strchr(l, 10);
                    if (e) *e = 0;
                    if (!strncmp(l, "history=0", 9)) h->keep = 0;
                    if (!e) break;
                    l = e + 1;
                }
            }
        }
        if (h->keep && br_backend->load) {
            static char buf[HS_MAX * (HS_URL + HS_TITLE + 2) + 1];
            long len = br_backend->load(br_backend->ctx, HS_STORE, buf, sizeof buf - 1);
            if (len > 0) h->n = b_hf_parse(buf, (size_t)len, h->e, HS_MAX);          /* untrusted text: histfile.c checks every line */
            long sl = br_backend->load(br_backend->ctx, HS_SESSION, buf, sizeof buf - 1);   /* same file rules as the history: untrusted */
            if (sl > 0) { h->sess_n = b_hf_parse(buf, (size_t)sl, h->sess, BR_MAX_TABS); if (h->sess_n < 2) h->sess_n = 0; }
            long zl = br_backend->load(br_backend->ctx, HS_ZSTORE, buf, sizeof buf - 1);   /* "host<TAB>percent" lines, also untrusted */
            if (zl > 0) {
                struct b_hf_zoom zz[HS_ZMAX];
                h->nz = b_hf_zoom_parse(buf, (size_t)zl, zz, HS_ZMAX, ZOOM_MIN, ZOOM_MAX);
                for (int k = 0; k < h->nz; k++) { memcpy(h->zs[k].host, zz[k].host, sizeof h->zs[k].host); h->zs[k].z = zz[k].z; }
            }
        }
    }
    return b->hs;
}

static void flush(struct app *a, int force)
{
    struct hs *h = get(a, 0);
    if (!h || !br_backend->save || (!force && !h->keep)) return;
    if (h->zdirty) {
        static char zb[HS_ZMAX * 80];
        size_t zn = 0;
        for (int i = 0; i < h->nz; i++) zn += (size_t)snprintf(zb + zn, sizeof zb - zn, "%s\t%d\n", h->zs[i].host, h->zs[i].z);
        br_backend->save(br_backend->ctx, HS_ZSTORE, zb, zn);
        h->zdirty = 0;
    }
    if (!h->dirty) return;
    static char buf[HS_MAX * (HS_URL + HS_TITLE + 2) + 1];
    size_t n = b_hf_format(h->e, h->n, buf, sizeof buf);
    br_backend->save(br_backend->ctx, HS_STORE, buf, n);
    h->dirty = 0;
    h->last_flush = a->now;
}

/* ---- session: the open tabs, written every 30 s and when the browser closes; offered once on the next start page ---- */
void hs_session_save(struct app *a)
{
    struct hs *h = get(a, 1);
    if (!h || !h->keep || h->sess_off || !br_backend->save) return;
    struct hent t[BR_MAX_TABS];
    int n = tab_snapshot(a, t, BR_MAX_TABS);
    if (!n) return;                                                        /* the start page only (maybe with the old session still on offer): nothing to write */
    static char buf[BR_MAX_TABS * (HS_URL + HS_TITLE + 2) + 1];
    size_t len = b_hf_format(t, n, buf, sizeof buf);
    uint32_t hh = 2166136261u;
    for (size_t i = 0; i < len; i++) hh = (hh ^ (unsigned char)buf[i]) * 16777619u;
    if (hh == h->sess_hash && h->sess_hash) return;
    h->sess_hash = hh;
    br_backend->save(br_backend->ctx, HS_SESSION, buf, len);
}

static struct ntos_rect sess_row(const struct ntos_rect *pr)
{
    int w = pr->w - 40 < 480 ? pr->w - 40 : 480;
    return ntos_rect_make(pr->x + (pr->w - w) / 2, pr->y + 64, w, 22);
}

static int sess_offered(struct app *a, struct hs *h)
{
    struct br *b = B(a);
    return h && h->sess_n > 1 && !b->lay && !b->loading && !b->have_err && !b->start_blank;
}

void hs_session_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *pr)
{
    struct hs *h = get(a, 1);
    if (!sess_offered(a, h)) return;
    struct ntos_rect r = sess_row(pr);
    char t[64];
    snprintf(t, sizeof t, "Restore last session (%d tabs)", h->sess_n);
    ntos_font_draw(gc, ntos_font_get(NTOS_FONT_UI), r.x + 8, r.y + 3, t, -1, th->accent);
}

int hs_session_restore(struct app *a)
{
    struct hs *h = get(a, 1);
    if (!sess_offered(a, h)) return 0;
    struct hent t[BR_MAX_TABS];
    int n = h->sess_n;
    memcpy(t, h->sess, sizeof t);
    h->sess_n = 0;
    br_log("NTOS: browser session restored");
    tab_restore(a, t, n);
    return 1;
}

int hs_session_mouse(struct app *a, const struct ntos_event *e, const struct ntos_rect *pr)
{
    struct hs *h = get(a, 1);
    if (!sess_offered(a, h) || e->type != NTOS_EV_MOUSE_DOWN || e->button != NTOS_BTN_LEFT) return 0;
    struct ntos_rect r = sess_row(pr);
    return ntos_rect_contains(&r, e->x, e->y) && hs_session_restore(a);
}

void hs_tick(struct app *a, uint64_t now)
{
    struct hs *h = get(a, 1);
    if (h && now - h->sess_at >= HS_SESSION_MS) { h->sess_at = now; hs_session_save(a); }
    if (h && (h->dirty || h->zdirty) && now - h->last_flush >= HS_FLUSH_MS) flush(a, 0);
}

void hs_free(struct app *a)
{
    struct br *b = B(a);
    flush(a, 0);
    if (b->hs) { app_free(a, b->hs); b->hs = 0; }
}

/* a page was shown: it goes to the top of the list (an older entry for the same address goes) */
void hs_record(struct app *a, const char *url, const char *title)
{
    struct hs *h = get(a, 1);
    if (h) { h->sess_n = 0; h->sess_off = 0; }                             /* a page was shown: the offer is over, and the session is written again */
    if (!h || !h->keep || strlen(url) >= HS_URL) return;
    if (!b_hf_url_ok(url)) return;
    int at = h->n < HS_MAX ? h->n : HS_MAX - 1;
    for (int i = 0; i < h->n; i++) if (!strcmp(h->e[i].url, url)) { at = i; break; }
    memmove(&h->e[1], &h->e[0], sizeof h->e[0] * (size_t)at);
    if (at == h->n && h->n < HS_MAX) h->n++;
    snprintf(h->e[0].url, HS_URL, "%s", url);
    b_hf_clean(h->e[0].title, HS_TITLE, title && *title ? title : url);
    h->dirty = 1;
    br_log("NTOS: browser history recorded");
}

/* a title arrives after the entry was made */
void hs_set_title(struct app *a, const char *url, const char *title)
{
    struct hs *h = get(a, 0);
    if (!h || !h->keep || !h->n || strcmp(h->e[0].url, url) || !title || !*title) return;
    b_hf_clean(h->e[0].title, HS_TITLE, title);
    h->dirty = 1;
}

int hs_count(struct app *a) { struct hs *h = get(a, 1); return h ? h->n : 0; }
int hs_open(struct app *a) { struct hs *h = get(a, 0); return h && h->open; }

void hs_clear(struct app *a)
{
    struct hs *h = get(a, 1);
    if (!h) return;
    h->n = 0; h->sel = -1; h->top = 0; h->sn = 0; h->ssel = -1; h->nz = 0;
    h->dirty = 1; h->zdirty = 1;
    h->sess_n = 0; h->sess_off = 1; h->sess_hash = 0;                       /* the session goes too (also with history=0: wiping is always allowed) */
    if (br_backend->save) br_backend->save(br_backend->ctx, HS_SESSION, "", 0);
    flush(a, 1);                                                          /* also with history=0: wiping is always allowed */
    br_log("NTOS: browser history cleared");
    app_invalidate(a);
}

void hs_toggle(struct app *a)
{
    struct hs *h = get(a, 1);
    if (!h) return;
    h->open = !h->open;
    h->sel = -1; h->top = 0; h->hover = -1;
    if (h->open) br_log("NTOS: browser history opened");
    app_invalidate(a);
}

/* ---- the page ---------------------------------------------------------------------------------------------------- */
static struct ntos_rect hb_clear(const struct ntos_rect *p) { return ntos_rect_make(p->x + p->w - 12 - 76 - 8 - 130, p->y + 4, 130, 28); }
static struct ntos_rect hb_close(const struct ntos_rect *p) { return ntos_rect_make(p->x + p->w - 12 - 76, p->y + 4, 76, 28); }
static int rows_vis(const struct ntos_rect *p) { int v = (p->h - HS_HDR) / HS_ROW; return v < 1 ? 1 : v; }

static void keep_visible(struct hs *h, const struct ntos_rect *p)
{
    int v = rows_vis(p);
    if (h->sel < h->top) h->top = h->sel;
    if (h->sel >= h->top + v) h->top = h->sel - v + 1;
    if (h->top > h->n - v) h->top = h->n - v;
    if (h->top < 0) h->top = 0;
}

void hs_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct hs *h = get(a, 0);
    if (!h || !h->open) return;
    struct br *b = B(a);
    struct ntos_rect p = r_page(a, b);
    const struct ntos_font *fui = ntos_font_get(NTOS_FONT_UI), *fsm = ntos_font_get(NTOS_FONT_UI_SMALL);
    struct ntos_rect old = ntos_gc_push_clip(gc, &p);
    ntos_fill_rect(gc, &p, th->surface);
    char t[48];
    snprintf(t, sizeof t, "History (%d)", h->n);
    ntos_font_draw(gc, ntos_font_get(NTOS_FONT_UI_BOLD), p.x + 14, p.y + 9, t, -1, th->text);
    struct ntos_rect cl = hb_clear(&p), cx = hb_close(&p);
    app_button(a, gc, th, &cl, "Clear history", h->n ? 0 : NTOS_UI_DISABLED);
    app_button(a, gc, th, &cx, "Close", 0);
    ntos_hline(gc, p.x, p.y + HS_HDR - 1, p.w, th->border);
    if (!h->keep) ntos_font_draw(gc, fsm, p.x + 14, p.y + HS_HDR + 10, "History is switched off (history=0 in /config/browser.conf): nothing is kept.", -1, th->text_dim);
    else if (!h->n) ntos_font_draw(gc, fsm, p.x + 14, p.y + HS_HDR + 10, "Nothing visited yet.", -1, th->text_dim);
    int v = rows_vis(&p);
    for (int i = 0; i < v && h->top + i < h->n; i++) {
        int k = h->top + i;
        struct ntos_rect r = ntos_rect_make(p.x, p.y + HS_HDR + i * HS_ROW, p.w, HS_ROW);
        if (k == h->sel || k == h->hover) ntos_fill_rect(gc, &r, th->surface_alt);
        int tw = (r.w - 40) * 45 / 100;
        struct ntos_rect c1 = ntos_rect_make(r.x + 14, r.y, tw, r.h), o1 = ntos_gc_push_clip(gc, &c1);
        ntos_font_draw_ellipsis(gc, fui, c1.x, r.y + (r.h - fui->ascent - fui->descent) / 2, h->e[k].title, -1, c1.w, th->text);
        ntos_gc_restore_clip(gc, o1);
        struct ntos_rect c2 = ntos_rect_make(r.x + 14 + tw + 12, r.y, r.w - 14 - tw - 12 - 36, r.h), o2 = ntos_gc_push_clip(gc, &c2);
        ntos_font_draw_ellipsis(gc, fsm, c2.x, r.y + 6, h->e[k].url, -1, c2.w, th->text_dim);
        ntos_gc_restore_clip(gc, o2);
        ntos_font_draw(gc, fui, r.x + r.w - 28, r.y + (r.h - fui->ascent - fui->descent) / 2, "x", -1, th->text_dim);
    }
    ntos_gc_restore_clip(gc, old);
}

static void open_entry(struct app *a, struct hs *h, int k)
{
    char url[HS_URL];
    snprintf(url, sizeof url, "%s", h->e[k].url);
    h->open = 0;
    B(a)->focus = F_PAGE;
    br_navigate(a, url, 0, 1, -1, 0);
}

int hs_mouse(struct app *a, const struct ntos_event *e)
{
    struct hs *h = get(a, 0);
    if (!h || !h->open) return 0;
    struct ntos_rect p = r_page(a, B(a));
    int in = ntos_rect_contains(&p, e->x, e->y);
    if (!in) return 0;
    int v = rows_vis(&p), row = (e->y - p.y - HS_HDR) / HS_ROW;
    int k = e->y >= p.y + HS_HDR && row < v && h->top + row < h->n ? h->top + row : -1;
    if (e->type == NTOS_EV_MOUSE_MOVE) { int hv = k; if (hv != h->hover) { h->hover = hv; app_invalidate(a); } return 1; }
    if (e->type == NTOS_EV_MOUSE_WHEEL) {
        h->top -= e->wheel * 3;
        if (h->top > h->n - v) h->top = h->n - v;
        if (h->top < 0) h->top = 0;
        app_invalidate(a);
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_UP) return 1;
    if (e->type != NTOS_EV_MOUSE_DOWN || e->button != NTOS_BTN_LEFT) return 1;
    struct ntos_rect cl = hb_clear(&p), cx = hb_close(&p);
    if (ntos_rect_contains(&cx, e->x, e->y)) { h->open = 0; app_invalidate(a); return 1; }
    if (ntos_rect_contains(&cl, e->x, e->y)) { if (h->n) hs_clear(a); return 1; }
    if (k < 0) return 1;
    if (e->x >= p.x + p.w - 36) {                                         /* the x: forget this entry */
        memmove(&h->e[k], &h->e[k + 1], sizeof h->e[0] * (size_t)(h->n - k - 1));
        h->n--; h->dirty = 1; h->hover = -1;
        flush(a, 0);
        app_invalidate(a);
        return 1;
    }
    open_entry(a, h, k);
    return 1;
}

int hs_key(struct app *a, const struct ntos_event *e)
{
    struct hs *h = get(a, 0);
    if (!h || !h->open) return 0;
    struct ntos_rect p = r_page(a, B(a));
    int v = rows_vis(&p);
    if (e->key == KEY_ESC) { h->open = 0; app_invalidate(a); return 1; }
    if (e->mods & (NTOS_MOD_CTRL | NTOS_MOD_ALT)) return 0;
    if (e->key == KEY_DOWN) { if (h->sel < h->n - 1) h->sel++; keep_visible(h, &p); app_invalidate(a); return 1; }
    if (e->key == KEY_UP) { if (h->sel > 0) h->sel--; else if (h->sel < 0 && h->n) h->sel = 0; keep_visible(h, &p); app_invalidate(a); return 1; }
    if (e->key == KEY_PGDN) { h->sel = h->sel + v < h->n ? h->sel + v : h->n - 1; keep_visible(h, &p); app_invalidate(a); return 1; }
    if (e->key == KEY_PGUP) { h->sel = h->sel - v > 0 ? h->sel - v : 0; keep_visible(h, &p); app_invalidate(a); return 1; }
    if (e->key == KEY_HOME) { h->sel = h->n ? 0 : -1; keep_visible(h, &p); app_invalidate(a); return 1; }
    if (e->key == KEY_END) { h->sel = h->n - 1; keep_visible(h, &p); app_invalidate(a); return 1; }
    if ((e->key == KEY_ENTER || e->key == 0x58) && h->sel >= 0 && h->sel < h->n) { open_entry(a, h, h->sel); return 1; }
    if (e->key == KEY_DELETE && h->sel >= 0 && h->sel < h->n) {
        memmove(&h->e[h->sel], &h->e[h->sel + 1], sizeof h->e[0] * (size_t)(h->n - h->sel - 1));
        h->n--; h->dirty = 1;
        if (h->sel >= h->n) h->sel = h->n - 1;
        flush(a, 0);
        app_invalidate(a);
        return 1;
    }
    return 0;
}

/* ---- address-bar suggestions: history and bookmarks that contain what was typed ------------------------------------------ */
static int has_ci(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    if (!nl) return 1;
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < nl && hay[i]) {
            char c = hay[i], d = needle[i];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (d >= 'A' && d <= 'Z') d = (char)(d + 32);
            if (c != d) break;
            i++;
        }
        if (i == nl) return 1;
    }
    return 0;
}

static void sug_add(struct hs *h, const char *url, const char *title, int bm)
{
    if (h->sn >= SG_MAX) return;
    for (int i = 0; i < h->sn; i++) if (!strcmp(h->s[i].url, url)) return;
    snprintf(h->s[h->sn].url, HS_URL, "%s", url);
    snprintf(h->s[h->sn].title, HS_TITLE, "%s", title);
    h->s[h->sn].from_bm = bm;
    h->sn++;
}

/* Refresh the list when the typed text changed; the address box is focused and the text is not what the page shows. */
static void sug_update(struct app *a, struct hs *h)
{
    struct br *b = B(a);
    size_t n = 0;
    const char *t = b->focus == F_ADDR ? te_flatten(&b->addr, &n) : 0;
    char cur[128];
    cur[0] = 0;
    if (t && n && n < sizeof cur) { memcpy(cur, t, n); cur[n] = 0; }
    if (!strcmp(cur, h->last)) return;
    snprintf(h->last, sizeof h->last, "%s", cur);
    h->sn = 0; h->ssel = -1;
    if (!cur[0] || !strcmp(cur, b->url) || h->open) return;
    for (int i = 0; i < bm_count(a); i++) {                                 /* bookmarks first */
        const char *u, *ti;
        if (bm_entry(a, i, &u, &ti) && (has_ci(u, cur) || has_ci(ti, cur))) sug_add(h, u, ti, 1);
    }
    if (h->keep) for (int i = 0; i < h->n; i++) if (has_ci(h->e[i].url, cur) || has_ci(h->e[i].title, cur)) sug_add(h, h->e[i].url, h->e[i].title, 0);
}

static struct ntos_rect sg_panel(const struct app *a, const struct hs *h)
{
    int x0 = PAD + 234;                                                     /* the address box (browser.c r_addr) */
    struct ntos_rect ra = ntos_rect_make(x0, 6, a->content.w - x0 - 2 * PAD - 96, BTN_H);
    return ntos_rect_make(ra.x, ra.y + ra.h, ra.w, h->sn * SG_ROW + 2);
}

int hs_sug_visible(struct app *a)
{
    struct hs *h = get(a, 1);
    if (!h) return 0;
    sug_update(a, h);
    return h->sn > 0 && B(a)->focus == F_ADDR;
}

void hs_sug_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    if (!hs_sug_visible(a)) return;
    struct hs *h = get(a, 0);
    const struct ntos_font *fui = ntos_font_get(NTOS_FONT_UI), *fsm = ntos_font_get(NTOS_FONT_UI_SMALL);
    struct ntos_rect p = sg_panel(a, h);
    ntos_fill_rect(gc, &p, th->menu_bg);
    ntos_rect_outline(gc, &p, th->menu_border);
    for (int i = 0; i < h->sn; i++) {
        struct ntos_rect r = ntos_rect_make(p.x + 1, p.y + 1 + i * SG_ROW, p.w - 2, SG_ROW);
        if (i == h->ssel) ntos_fill_rect(gc, &r, th->accent_soft);
        int tw = (r.w - 24) * 42 / 100;
        struct ntos_rect c1 = ntos_rect_make(r.x + 10, r.y, tw, r.h), o1 = ntos_gc_push_clip(gc, &c1);
        ntos_font_draw_ellipsis(gc, fui, c1.x, r.y + (r.h - fui->ascent - fui->descent) / 2, h->s[i].title, -1, c1.w, th->text);
        ntos_gc_restore_clip(gc, o1);
        struct ntos_rect c2 = ntos_rect_make(r.x + 10 + tw + 10, r.y, r.w - tw - 30 - (h->s[i].from_bm ? 70 : 0), r.h), o2 = ntos_gc_push_clip(gc, &c2);
        ntos_font_draw_ellipsis(gc, fsm, c2.x, r.y + 6, h->s[i].url, -1, c2.w, th->text_dim);
        ntos_gc_restore_clip(gc, o2);
        if (h->s[i].from_bm) ntos_font_draw(gc, fsm, r.x + r.w - 66, r.y + 6, "bookmark", -1, th->text_dim);
    }
}

int hs_sug_mouse(struct app *a, const struct ntos_event *e)
{
    if (!hs_sug_visible(a)) return 0;
    struct hs *h = get(a, 0);
    struct ntos_rect p = sg_panel(a, h);
    if (!ntos_rect_contains(&p, e->x, e->y)) return 0;
    if (e->type == NTOS_EV_MOUSE_MOVE) return 1;
    if (e->type != NTOS_EV_MOUSE_DOWN || e->button != NTOS_BTN_LEFT) return 1;
    int i = (e->y - p.y - 1) / SG_ROW;
    if (i < 0 || i >= h->sn) return 1;
    char url[HS_URL];
    snprintf(url, sizeof url, "%s", h->s[i].url);
    h->sn = 0; h->last[0] = 0;
    B(a)->focus = F_PAGE;
    br_navigate(a, url, 0, 1, -1, 0);
    return 1;
}

/* Down/Up pick a suggestion, Enter opens the picked one (without a pick it falls through to what was typed), Esc closes the list. */
int hs_sug_key(struct app *a, const struct ntos_event *e)
{
    if (!hs_sug_visible(a)) return 0;
    struct hs *h = get(a, 0);
    if (e->mods & (NTOS_MOD_CTRL | NTOS_MOD_ALT)) return 0;
    if (e->key == KEY_DOWN) { h->ssel = h->ssel < h->sn - 1 ? h->ssel + 1 : h->sn - 1; app_invalidate(a); return 1; }
    if (e->key == KEY_UP) { if (h->ssel >= 0) h->ssel--; app_invalidate(a); return 1; }
    if ((e->key == KEY_ENTER || e->key == 0x58) && h->ssel >= 0) {
        char url[HS_URL];
        snprintf(url, sizeof url, "%s", h->s[h->ssel].url);
        h->sn = 0; h->last[0] = 0; h->ssel = -1;
        B(a)->focus = F_PAGE;
        br_navigate(a, url, 0, 1, -1, 0);
        return 1;
    }
    if (e->key == KEY_ESC) { h->sn = 0; snprintf(h->last, sizeof h->last, "%s", "\x01"); app_invalidate(a); return 1; }       /* until the text changes */
    return 0;
}

/* ---- zoom per site ----------------------------------------------------------------------------------------------------- */
static void host_of(const char *url, char *out, size_t cap)
{
    const char *h = strstr(url, "://");
    size_t n = 0;
    out[0] = 0;
    if (!h) return;
    h += 3;
    while (h[n] && h[n] != '/' && h[n] != '?' && h[n] != '#' && n + 1 < cap) { char c = h[n]; out[n] = c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; n++; }
    out[n] = 0;
}

/* the zoom for the site of url: 100 when none was set. history=0: kept for this session only (not read from or written to /config/zoom.txt). */
int hs_zoom_get(struct app *a, const char *url)
{
    struct hs *h = get(a, 1);
    char host[64];
    host_of(url, host, sizeof host);
    if (!h || !host[0]) return 100;
    for (int i = 0; i < h->nz; i++) if (!strcmp(h->zs[i].host, host)) return h->zs[i].z;
    return 100;
}

void hs_zoom_set(struct app *a, const char *url, int z)
{
    struct hs *h = get(a, 1);
    char host[64];
    host_of(url, host, sizeof host);
    if (!h || !host[0]) return;
    int at = -1;
    for (int i = 0; i < h->nz; i++) if (!strcmp(h->zs[i].host, host)) { at = i; break; }
    if (z == 100) {
        if (at >= 0) { memmove(&h->zs[at], &h->zs[at + 1], sizeof h->zs[0] * (size_t)(h->nz - at - 1)); h->nz--; h->zdirty = 1; }
        return;
    }
    if (at < 0) {
        if (h->nz >= HS_ZMAX) { memmove(&h->zs[0], &h->zs[1], sizeof h->zs[0] * (HS_ZMAX - 1)); h->nz = HS_ZMAX - 1; }     /* the oldest goes */
        at = h->nz++;
        snprintf(h->zs[at].host, sizeof h->zs[at].host, "%s", host);
    }
    h->zs[at].z = (uint16_t)z;
    h->zdirty = 1;
}
