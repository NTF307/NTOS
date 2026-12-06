/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Browser tabs. Only the tab on screen holds a page: switching away keeps its address, title, history and scroll position and
 * drops the page; coming back loads it again (a background tab costs a few KB, not a whole document). The strip shows when there are two
 * tabs or more. Ctrl+T new tab, Ctrl+W close, Ctrl+Tab / Ctrl+Shift+Tab / Ctrl+PgDn / Ctrl+PgUp switch, Ctrl+1..8 jump, Ctrl+click on a link
 * opens it in a new tab. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "browser_priv.h"
#include "../../gui/font.h"
#include "../../gui/widgets.h"

#define TAB_MAXW 200
#define TAB_NEW_W 30
#define TAB_X_W 18

struct btab {
    char url[URL_MAX];
    char title[64];
    struct hist *hist;
    int nhist, hpos, scroll, zoom;
    uint32_t icon[256];                          /* the page's favicon scaled to 16x16 (ARGB), while the tab is in the background */
    uint8_t has_icon;
};

static struct btab *T(struct br *b) { return (struct btab *)b->tabs; }

/* the favicon of the page on screen (its <link rel=icon> or the host's /favicon.ico, already decoded by the loader), scaled to 16x16 */
static int cur_icon(const struct br *b, uint32_t out[256])
{
    if (!b->pg) return 0;
    if (__atomic_load_n(&b->pg->has_fav, __ATOMIC_ACQUIRE)) {                              /* the host's /favicon.ico (the page has no <link rel=icon>) */
        const struct b_pimg *p = &b->pg->fav;
        for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) out[y * 16 + x] = p->px[(y * p->h / 16) * p->w + x * p->w / 16];
        return p->w > 0 && p->h > 0;
    }
    int n = __atomic_load_n(&b->pg->nimg, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) {
        const struct b_pimg *p = &b->pg->imgs[i];
        if (!p->node || p->node->tag != B_T_link || !p->px || p->w < 1 || p->h < 1) continue;
        for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) out[y * 16 + x] = p->px[(y * p->h / 16) * p->w + x * p->w / 16];
        return 1;
    }
    return 0;
}

/* the tab on screen goes into its slot */
static void tab_save(struct app *a, int i)
{
    struct br *b = B(a);
    struct btab *t = &T(b)[i];
    const char *u = (b->loading || b->have_err) && b->want[0] ? b->want : b->url;
    snprintf(t->url, sizeof t->url, "%s", u);
    snprintf(t->title, sizeof t->title, "%s", b->pg && b->pg->title[0] ? b->pg->title : "");
    if (t->hist) { app_free(a, t->hist); t->hist = 0; }
    t->nhist = 0;
    if (b->nhist > 0) {
        t->hist = app_alloc(a, sizeof(struct hist) * (size_t)b->nhist);
        if (t->hist) { memcpy(t->hist, b->hist, sizeof(struct hist) * (size_t)b->nhist); t->nhist = b->nhist; }
    }
    t->hpos = t->nhist ? b->hpos : -1;
    t->scroll = b->scroll;
    t->zoom = b->zoom;
    t->has_icon = (uint8_t)cur_icon(b, t->icon);
}

/* a slot goes on screen (the page is fetched again) */
static void tab_load(struct app *a, int i)
{
    struct br *b = B(a);
    struct btab *t = &T(b)[i];
    if (b->loading) br_backend->cancel(br_backend->ctx);
    b->gen++;                                                   /* whatever the old tab still delivers is stale */
    drop_page(a);
    b->url[0] = 0; b->want[0] = 0; b->err[0] = 0; b->have_err = 0; b->loading = 0; b->warn[0] = 0; b->status[0] = 0; b->scroll = 0;
    b->docser++;
    b->nhist = 0; b->hpos = -1;
    if (t->hist && t->nhist > 0) {
        memcpy(b->hist, t->hist, sizeof(struct hist) * (size_t)t->nhist);
        for (int k = 0; k < t->nhist; k++) { b->hist[k].doc = 0; b->hist[k].st = 0; }
        b->nhist = t->nhist; b->hpos = t->hpos;
    }
    if (t->hist) { app_free(a, t->hist); t->hist = 0; }
    t->nhist = 0;
    b->zoom = t->zoom;
    b->find_open = 0;
    if (b->hpos >= 0 && b->hist[b->hpos].posted) b->post_note = 1;                 /* a POST result is loaded again with GET, never resent */
    if (t->url[0]) { b->focus = F_PAGE; update_geometry(a); br_navigate(a, t->url, 0, 0, t->scroll, 0); }
    else { set_addr_text(a, ""); b->focus = F_ADDR; app_set_title(a, "New tab", 0); }
    app_invalidate(a);
}

static int tabs_init(struct app *a)
{
    struct br *b = B(a);
    if (b->tabs) return 1;
    b->tabs = app_alloc(a, sizeof(struct btab) * BR_MAX_TABS);
    if (!b->tabs) return 0;
    memset(b->tabs, 0, sizeof(struct btab) * BR_MAX_TABS);
    b->ntabs = 1; b->tab = 0;
    return 1;
}

static void geometry_changed(struct app *a) { update_geometry(a); app_invalidate(a); }

void tab_switch(struct app *a, int i)
{
    struct br *b = B(a);
    if (!b->tabs || i < 0 || i >= b->ntabs || i == b->tab) return;
    tab_save(a, b->tab);
    b->tab = i;
    tab_load(a, i);
    geometry_changed(a);
    br_log("NTOS: browser tab switch");
}

/* a new tab after the current one; url NULL/empty = the start page */
void tab_new(struct app *a, const char *url)
{
    struct br *b = B(a);
    if (!tabs_init(a)) return;
    if (b->ntabs >= BR_MAX_TABS) { br_say(a, "Too many tabs"); return; }
    tab_save(a, b->tab);
    int at = b->tab + 1;
    memmove(&T(b)[at + 1], &T(b)[at], sizeof(struct btab) * (size_t)(b->ntabs - at));
    memset(&T(b)[at], 0, sizeof(struct btab));
    T(b)[at].hpos = -1;
    T(b)[at].zoom = b->zoom;
    if (url && *url) {                                          /* start the page with its first history entry */
        snprintf(T(b)[at].url, sizeof T(b)[at].url, "%s", url);
        T(b)[at].hist = app_alloc(a, sizeof(struct hist));
        if (T(b)[at].hist) { memset(T(b)[at].hist, 0, sizeof(struct hist)); snprintf(T(b)[at].hist->url, URL_MAX, "%s", url); T(b)[at].nhist = 1; T(b)[at].hpos = 0; }
    }
    b->ntabs++;
    b->tab = at;
    tab_load(a, at);
    geometry_changed(a);
    br_log("NTOS: browser tab new");
}

void tab_close(struct app *a, int i)
{
    struct br *b = B(a);
    if (!b->tabs || b->ntabs < 2 || i < 0 || i >= b->ntabs) return;
    if (i == b->tab) {
        struct btab *t = &T(b)[i];
        if (t->hist) { app_free(a, t->hist); t->hist = 0; }
        memmove(t, t + 1, sizeof(struct btab) * (size_t)(b->ntabs - i - 1));
        memset(&T(b)[b->ntabs - 1], 0, sizeof(struct btab));
        b->ntabs--;
        if (b->tab >= b->ntabs) b->tab = b->ntabs - 1;
        tab_load(a, b->tab);
    } else {
        struct btab *t = &T(b)[i];
        if (t->hist) { app_free(a, t->hist); t->hist = 0; }
        memmove(t, t + 1, sizeof(struct btab) * (size_t)(b->ntabs - i - 1));
        memset(&T(b)[b->ntabs - 1], 0, sizeof(struct btab));
        b->ntabs--;
        if (i < b->tab) b->tab--;
    }
    geometry_changed(a);
    br_log("NTOS: browser tab closed");
}

void tab_free(struct app *a)
{
    struct br *b = B(a);
    if (!b->tabs) return;
    for (int i = 0; i < BR_MAX_TABS; i++) if (T(b)[i].hist) app_free(a, T(b)[i].hist);
    app_free(a, b->tabs);
    b->tabs = 0; b->ntabs = 0;
}

/* ---- strip ------------------------------------------------------------------------------------------------------- */
static int tab_w(const struct app *a, const struct br *b)
{
    int w = (a->content.w - 2 * PAD - TAB_NEW_W) / (b->ntabs ? b->ntabs : 1);
    return w > TAB_MAXW ? TAB_MAXW : w < 40 ? 40 : w;
}
static struct ntos_rect tab_rect(const struct app *a, const struct br *b, int i)
{
    return ntos_rect_make(PAD + i * tab_w(a, b), TB_H, tab_w(a, b) - 2, TAB_H - 2);
}
static struct ntos_rect tab_plus(const struct app *a, const struct br *b)
{
    return ntos_rect_make(PAD + b->ntabs * tab_w(a, b), TB_H, TAB_NEW_W - 2, TAB_H - 2);
}

void tab_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct br *b = B(a);
    if (b->ntabs < 2) return;
    const struct ntos_font *fsm = ntos_font_get(NTOS_FONT_UI_SMALL);
    for (int i = 0; i < b->ntabs; i++) {
        struct ntos_rect r = tab_rect(a, b, i);
        int on = i == b->tab;
        ntos_round_rect_top(gc, &r, 6, on ? th->surface : th->surface_alt);
        const char *t = on ? (b->pg && b->pg->title[0] ? b->pg->title : (b->url[0] ? b->url : "New tab"))
                           : (T(b)[i].title[0] ? T(b)[i].title : T(b)[i].url[0] ? T(b)[i].url : "New tab");
        uint32_t live[256];
        const uint32_t *ic = on ? (cur_icon(b, live) ? live : 0) : (T(b)[i].has_icon ? T(b)[i].icon : 0);
        int ix = ic ? 22 : 8;
        if (ic) { struct ntos_surface is = { (uint32_t *)ic, 16, 16, 16, 0 }; ntos_blit_alpha(gc, r.x + 6, r.y + 5, &is, 0, 255); }
        struct ntos_rect tc = ntos_rect_make(r.x + ix, r.y, r.w - ix - TAB_X_W, r.h);
        struct ntos_rect old = ntos_gc_push_clip(gc, &tc);
        ntos_font_draw_ellipsis(gc, fsm, tc.x, r.y + 6, t, -1, tc.w, on ? th->text : th->text_dim);
        ntos_gc_restore_clip(gc, old);
        ntos_font_draw(gc, fsm, r.x + r.w - TAB_X_W + 4, r.y + 6, "x", -1, th->text_dim);
    }
    struct ntos_rect p = tab_plus(a, b);
    ntos_font_draw(gc, ntos_font_get(NTOS_FONT_UI), p.x + 9, p.y + 3, "+", -1, th->text_dim);
    ntos_hline(gc, 0, TB_H + TAB_H - 1, a->content.w, th->border);
}

int tab_mouse(struct app *a, const struct ntos_event *e)
{
    struct br *b = B(a);
    if (b->ntabs < 2) return 0;
    if (e->type != NTOS_EV_MOUSE_DOWN || (e->button != NTOS_BTN_LEFT && e->button != NTOS_BTN_MIDDLE)) return 0;
    if (e->y < TB_H || e->y >= TB_H + TAB_H) return 0;
    struct ntos_rect p = tab_plus(a, b);
    if (e->button == NTOS_BTN_LEFT && ntos_rect_contains(&p, e->x, e->y)) { tab_new(a, 0); return 1; }
    for (int i = 0; i < b->ntabs; i++) {
        struct ntos_rect r = tab_rect(a, b, i);
        if (!ntos_rect_contains(&r, e->x, e->y)) continue;
        if (e->button == NTOS_BTN_MIDDLE || e->x >= r.x + r.w - TAB_X_W) tab_close(a, i);          /* the x, or middle button */
        else tab_switch(a, i);
        return 1;
    }
    return 1;
}

/* keys: returns 1 when handled */
int tab_key(struct app *a, const struct ntos_event *e)
{
    struct br *b = B(a);
    int ctrl = (e->mods & NTOS_MOD_CTRL) != 0, shift = (e->mods & NTOS_MOD_SHIFT) != 0;
    if (!ctrl) return 0;
    int ch = (int)e->codepoint;
    if (e->key == 0x17 || ch == 't' || ch == 'T') { tab_new(a, 0); return 1; }                                   /* Ctrl+T (HID 0x17) */
    if (!b->tabs || b->ntabs < 2) {
        return e->key == 0x1A || ch == 'w' || ch == 'W';                                                     /* Ctrl+W with one tab: nothing */
    }
    if (e->key == 0x1A || ch == 'w' || ch == 'W') { tab_close(a, b->tab); return 1; }                            /* Ctrl+W (HID 0x1A) */
    if (e->key == KEY_TAB || e->key == 0x4E || e->key == 0x4B) {                                                 /* Ctrl+Tab, Ctrl+PgDn, Ctrl+PgUp */
        int back = (e->key == KEY_TAB && shift) || e->key == 0x4B;
        tab_switch(a, (b->tab + (back ? b->ntabs - 1 : 1)) % b->ntabs);
        return 1;
    }
    if (e->key >= 0x1E && e->key <= 0x25) {                                                                       /* Ctrl+1..8 */
        int i = e->key - 0x1E;
        if (i < b->ntabs) tab_switch(a, i);
        return 1;
    }
    return 0;
}
