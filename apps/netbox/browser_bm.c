/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Browser bookmarks: a drop-down list under the "Bookmarks" toolbar button. Ctrl+D adds or removes the current page, Ctrl+B opens
 * the list. Kept as "url<TAB>title" lines through the backend's store (a file in /config on the OS). Colours: theme only. */
#include <stdio.h>
#include <string.h>
#include "browser.h"
#include "browser_priv.h"

#define BM_MAX   32
#define BM_URL   256
#define BM_TITLE 48
#define BM_ROW   28
#define BM_W     380
#define STORE    "bookmarks"

struct bm {
    int n, open, hover, start_hover, start_sel;                      /* start_sel: the row picked with the arrow keys on the start page, -1 none */
    struct { char url[BM_URL], title[BM_TITLE]; } e[BM_MAX];
};

static struct bm *get(struct app *a, int create)
{
    struct br *b = B(a);
    if (!b->bm && create) {
        b->bm = app_realloc(a, 0, sizeof *b->bm);
        if (!b->bm) return 0;
        memset(b->bm, 0, sizeof *b->bm);
        b->bm->hover = -1; b->bm->start_hover = -1; b->bm->start_sel = -1;
        if (br_backend->load) {
            static char buf[BM_MAX * (BM_URL + BM_TITLE + 2)];
            long len = br_backend->load(br_backend->ctx, STORE, buf, sizeof buf - 1);
            if (len > 0) {
                buf[len] = 0;
                for (char *p = buf; *p && b->bm->n < BM_MAX; ) {
                    char *nl = strchr(p, '\n'), *tab = strchr(p, '\t');
                    if (nl) *nl = 0;
                    if (tab && (!nl || tab < nl)) {
                        *tab = 0;
                        int k = b->bm->n++;
                        snprintf(b->bm->e[k].url, BM_URL, "%s", p);
                        snprintf(b->bm->e[k].title, BM_TITLE, "%s", tab + 1);
                    }
                    if (!nl) break;
                    p = nl + 1;
                }
            }
        }
    }
    return b->bm;
}

static void save(struct app *a)
{
    struct bm *m = get(a, 0);
    if (!m || !br_backend->save) return;
    static char buf[BM_MAX * (BM_URL + BM_TITLE + 2)];
    size_t n = 0;
    for (int i = 0; i < m->n; i++) n += (size_t)snprintf(buf + n, sizeof buf - n, "%s\t%s\n", m->e[i].url, m->e[i].title);
    br_backend->save(br_backend->ctx, STORE, buf, n);
}

void bm_free(struct app *a)
{
    struct br *b = B(a);
    if (b->bm) { app_free(a, b->bm); b->bm = 0; }
}

static int find(const struct bm *m, const char *url)
{
    for (int i = 0; i < m->n; i++) if (!strcmp(m->e[i].url, url)) return i;
    return -1;
}

int bm_count(struct app *a) { struct bm *m = get(a, 1); return m ? m->n : 0; }
int bm_open(struct app *a) { struct bm *m = get(a, 0); return m && m->open; }
int bm_has(struct app *a) { struct bm *m = get(a, 1); return m && B(a)->url[0] && find(m, B(a)->url) >= 0; }

/* Add the current page, or remove it when it is already there. */
void bm_toggle_page(struct app *a)
{
    struct br *b = B(a);
    struct bm *m = get(a, 1);
    if (!m || !b->url[0] || strlen(b->url) >= BM_URL) { br_say(a, "Nothing to bookmark here"); return; }
    int i = find(m, b->url);
    if (i >= 0) {
        memmove(&m->e[i], &m->e[i + 1], sizeof m->e[0] * (size_t)(m->n - i - 1));
        m->n--;
        br_say(a, "Bookmark removed");
        br_log("NTOS: browser bookmark removed");
    } else if (m->n >= BM_MAX) {
        br_say(a, "Bookmark list is full");
        return;
    } else {
        snprintf(m->e[m->n].url, BM_URL, "%s", b->url);
        snprintf(m->e[m->n].title, BM_TITLE, "%s", b->pg && b->pg->title[0] ? b->pg->title : b->url);
        for (char *t = m->e[m->n].title; *t; t++) if (*t == '\t' || *t == '\n' || *t == '\r') *t = ' ';
        m->n++;
        br_say(a, "Bookmark added");
        br_log("NTOS: browser bookmark added");
    }
    save(a);
}

void bm_toggle(struct app *a)
{
    struct bm *m = get(a, 1);
    if (!m) return;
    m->open = !m->open;
    m->hover = -1;
    app_invalidate(a);
}

static struct ntos_rect panel(struct app *a, const struct bm *m)
{
    int w = BM_W < a->content.w - 2 * PAD ? BM_W : a->content.w - 2 * PAD;
    return ntos_rect_make(a->content.w - PAD - w, TB_H - 2, w, (m->n + 1) * BM_ROW + 2);
}

static struct ntos_rect row(const struct ntos_rect *p, int i) { return ntos_rect_make(p->x + 1, p->y + 1 + i * BM_ROW, p->w - 2, BM_ROW); }

struct ntos_rect bm_button(const struct app *a) { return ntos_rect_make(a->content.w - PAD - 96, 6, 96, BTN_H); }

void bm_paint_button(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct ntos_rect r = bm_button(a);
    app_button(a, gc, th, &r, "Bookmarks", bm_open(a) ? NTOS_UI_DEFAULT : 0);
}

void bm_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct bm *m = get(a, 0);
    if (!m || !m->open) return;
    const struct ntos_font *fui = ntos_font_get(NTOS_FONT_UI);
    struct ntos_rect p = panel(a, m);
    ntos_fill_rect(gc, &p, th->menu_bg);
    ntos_rect_outline(gc, &p, th->menu_border);
    for (int i = 0; i <= m->n; i++) {
        struct ntos_rect r = row(&p, i);
        if (i == m->hover) ntos_fill_rect(gc, &r, th->surface_alt);
        struct ntos_rect clip = ntos_rect_make(r.x, r.y, r.w - (i ? BM_ROW : 0) - 8, r.h);
        struct ntos_rect old = ntos_gc_push_clip(gc, &clip);
        const char *s;
        ntos_color col = th->text;
        if (i == 0) { s = bm_has(a) ? "Remove this page from bookmarks" : "Add this page to bookmarks"; if (!B(a)->url[0]) col = th->text_disabled; }
        else s = m->e[i - 1].title;
        ntos_font_draw(gc, fui, r.x + 10, r.y + (r.h - fui->ascent - fui->descent) / 2, s, -1, col);
        ntos_gc_restore_clip(gc, old);
        if (i) ntos_font_draw(gc, fui, r.x + r.w - BM_ROW + 9, r.y + (r.h - fui->ascent - fui->descent) / 2, "x", -1, th->text_dim);
        if (i == 0 && m->n) { struct ntos_rect sep = ntos_rect_make(r.x, r.y + r.h - 1, r.w, 1); ntos_fill_rect(gc, &sep, th->track); }
    }
}

int bm_mouse(struct app *a, const struct ntos_event *e)
{
    struct bm *m = get(a, 0);
    struct ntos_rect btn = bm_button(a);
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT && ntos_rect_contains(&btn, e->x, e->y)) { bm_toggle(a); return 1; }
    if (!m || !m->open) return 0;
    struct ntos_rect p = panel(a, m);
    int in = ntos_rect_contains(&p, e->x, e->y);
    if (e->type == NTOS_EV_MOUSE_MOVE) {
        int h = in ? (e->y - p.y - 1) / BM_ROW : -1;
        if (h < 0 || h > m->n) h = -1;
        if (h != m->hover) { m->hover = h; app_invalidate(a); }
        return in;
    }
    if (e->type == NTOS_EV_MOUSE_WHEEL) return in;
    if (e->type == NTOS_EV_MOUSE_UP) return in;
    if (e->type != NTOS_EV_MOUSE_DOWN) return 0;
    if (!in) { m->open = 0; app_invalidate(a); return 0; }              /* click elsewhere: close, and let it act */
    int i = (e->y - p.y - 1) / BM_ROW;
    if (i < 0 || i > m->n) return 1;
    if (i == 0) { bm_toggle_page(a); m->open = 0; app_invalidate(a); return 1; }
    struct ntos_rect r = row(&p, i);
    if (e->x >= r.x + r.w - BM_ROW) {                                   /* the x: delete this entry, stay open */
        memmove(&m->e[i - 1], &m->e[i], sizeof m->e[0] * (size_t)(m->n - i));
        m->n--; m->hover = -1;
        save(a);
        app_invalidate(a);
        return 1;
    }
    char url[BM_URL];
    snprintf(url, sizeof url, "%s", m->e[i - 1].url);
    m->open = 0;
    B(a)->focus = F_PAGE;
    br_navigate(a, url, 0, 1, -1, 0);
    return 1;
}

int bm_key(struct app *a, const struct ntos_event *e)
{
    struct bm *m = get(a, 0);
    if (m && m->open && e->key == KEY_ESC) { m->open = 0; app_invalidate(a); return 1; }
    return 0;
}

/* ---- the start page: when no page is shown, the bookmarks are listed under the address box ------------------------------ */
#define ST_ROW 26
#define ST_TOP 84
static struct ntos_rect st_row(const struct ntos_rect *pr, int i)
{
    int w = pr->w - 40 < 480 ? pr->w - 40 : 480;
    return ntos_rect_make(pr->x + (pr->w - w) / 2, pr->y + ST_TOP + 28 + i * ST_ROW, w, ST_ROW);
}

void bm_start_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *pr)
{
    struct bm *m = get(a, 1);
    const struct ntos_font *fui = ntos_font_get(NTOS_FONT_UI);
    struct ntos_rect h = st_row(pr, -1);
    ntos_font_draw(gc, fui, h.x + 8, h.y + 4, "Bookmarks", -1, th->text_dim);
    if (!m || !m->n) { ntos_font_draw(gc, fui, h.x + 8, h.y + 4 + ST_ROW, "None yet: press Ctrl+D on a page to add it.", -1, th->text_dim); return; }
    for (int i = 0; i < m->n && st_row(pr, i).y + ST_ROW <= pr->y + pr->h; i++) {
        struct ntos_rect r = st_row(pr, i);
        if (i == m->start_hover || i == m->start_sel) ntos_fill_rect(gc, &r, th->surface_alt);
        struct ntos_rect clip = ntos_rect_make(r.x, r.y, r.w - 4, r.h), old = ntos_gc_push_clip(gc, &clip);
        ntos_font_draw(gc, fui, r.x + 8, r.y + (r.h - fui->ascent - fui->descent) / 2, m->e[i].title[0] ? m->e[i].title : m->e[i].url, -1, th->accent);
        ntos_gc_restore_clip(gc, old);
    }
}

/* Mouse over the start page list: hover highlight, a click opens the bookmark. Returns 1 when the event was used. */
int bm_start_mouse(struct app *a, const struct ntos_event *e, const struct ntos_rect *pr)
{
    struct bm *m = get(a, 1);
    if (!m || !ntos_rect_contains(pr, e->x, e->y)) return 0;
    int hit = -1;
    for (int i = 0; i < m->n; i++) { struct ntos_rect r = st_row(pr, i); if (r.y + ST_ROW > pr->y + pr->h) break; if (ntos_rect_contains(&r, e->x, e->y)) { hit = i; break; } }
    if (e->type == NTOS_EV_MOUSE_MOVE) { if (hit != m->start_hover) { m->start_hover = hit; app_invalidate(a); } return 0; }
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT && hit >= 0) {
        char url[BM_URL];
        snprintf(url, sizeof url, "%s", m->e[hit].url);
        B(a)->focus = F_PAGE;
        br_navigate(a, url, 0, 1, -1, 0);
        return 1;
    }
    return 0;
}

/* Keys on the start page: Down/Up pick a bookmark (Up from the first goes back to the address box), Enter opens the picked one.
 * Any other key drops the pick, so typing an address and pressing Enter still goes to the address. Returns 1 when the key was used. */
int bm_start_key(struct app *a, const struct ntos_event *e)
{
    struct bm *m = get(a, 0);
    if (!m || !m->n) return 0;
    if (e->key == KEY_DOWN) { m->start_sel = m->start_sel < m->n - 1 ? m->start_sel + 1 : m->n - 1; m->start_hover = -1; app_invalidate(a); return 1; }
    if (e->key == KEY_UP && m->start_sel >= 0) { m->start_sel--; app_invalidate(a); return 1; }
    if (e->key == KEY_ENTER && m->start_sel >= 0) {
        char url[BM_URL];
        snprintf(url, sizeof url, "%s", m->e[m->start_sel].url);
        m->start_sel = -1;
        B(a)->focus = F_PAGE;
        br_navigate(a, url, 0, 1, -1, 0);
        return 1;
    }
    if (m->start_sel >= 0) { m->start_sel = -1; app_invalidate(a); }
    return 0;
}
