/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "wm.h"
#include "../draw.h"
#include "../widgets.h"

#define EDGE_L 1
#define EDGE_R 2
#define EDGE_T 4
#define EDGE_B 8
#define GRAB_IN   5          /* resize zone inside the border */
#define GRAB_OUT  4          /* and outside it (over the shadow) */
#define CORNER    14
#define MIN_OUTER_W 150
#define MIN_OUTER_H (NTOS_TITLEBAR_H + 2 + 40)
#define DOUBLE_CLICK_MS 400                       /* when the embedder does not say (wm_backend.dblclick_ms) */
#define CUR_MAX 20

enum { LAYER_DESKTOP = 0, LAYER_NORMAL = 1, LAYER_TOP = 2, LAYER_LOCK = 3 };
enum { Z_NONE, Z_CLIENT, Z_TITLE, Z_BTN, Z_EDGE };
enum { G_NONE, G_MOVE, G_RESIZE, G_CLIENT, G_BTN };

struct wm_win {
    int32_t id;
    uint32_t flags;
    struct ntos_rect r;                 /* outer */
    struct ntos_surface surf;           /* client pixels */
    char title[64];
    uint8_t cursor, layer, minimized, maximized, hidden, focused, hover_btn, has_pend, hover_client, icon;
    struct ntos_rect restore, pend;
    uint16_t qh, qt;
    struct ntos_event q[WM_EVENT_QUEUE];
};

struct hit { struct wm_win *w; int zone, edge, btn; };

struct wm {
    struct wm_backend be;
    struct ntos_surface *screen;
    const struct ntos_theme *th;
    uint32_t theme_code;                  /* NTOS_THEME_CODE: what clients read back */
    struct ntos_rect work;
    struct wm_win *order[WM_MAX_WINDOWS];   /* bottom -> top */
    int n, next_id, cascade;
    struct wm_win *focus;
    struct wm_win *lock;                  /* the lock screen (NTOS_WIN_LOCK) while it exists */
    int mx, my, mods;
    uint8_t buttons;
    struct { int mode; struct wm_win *w; int sx, sy, edge, btn; struct ntos_rect r0; } g;
    uint64_t last_click_ms; int last_click_id;
    struct ntos_dirty dmg;
    int shape, shape_drawn;
    bool cur_drawn, cur_dirty;
    struct ntos_rect cur_rect;
    uint32_t under[CUR_MAX * CUR_MAX];
};

/* ------------------------------------------------------------------ cursors */
static const char *const c_arrow[] = {
    "#           ", "##          ", "#.#         ", "#..#        ", "#...#       ", "#....#      ",
    "#.....#     ", "#......#    ", "#.......#   ", "#........#  ", "#.....#####", "#..#..#     ",
    "#.# #..#    ", "##  #..#    ", "#    #..#   ", "     #..#   ", "      ##    " };
static const char *const c_ibeam[] = {
    "#####", "#...#", "##.##", " #.# ", " #.# ", " #.# ", " #.# ", " #.# ", " #.# ", " #.# ", " #.# ", " #.# ",
    "##.##", "#...#", "#####", "     " };
static const char *const c_hand[] = {
    "    ##       ", "   #..#      ", "   #..#      ", "   #..#      ", "   #..###    ", "   #..#..##  ",
    "## #..#..#.# ", "#.##........#", "#..#........#", " #..........#", "  #.........#", "  #........# ",
    "   #.......# ", "   #......#  ", "    #.....#  ", "    #.....#  ", "    #######  " };
static const char *const c_wait[] = {
    "###########", "#.........#", " #.......# ", "  #.....#  ", "   #...#   ", "    #.#    ",
    "    #.#    ", "   #...#   ", "  #.....#  ", " #.......# ", "#.........#", "###########" };
static const char *const c_rh[] = {
    "    #     #    ", "   ##     ##   ", "  #.#     #.#  ", " #..#######..# ", "#.............#",
    " #..#######..# ", "  #.#     #.#  ", "   ##     ##   ", "    #     #    " };

struct cshape { const char *const *rows; int w, h, hx, hy; };
static const struct cshape shapes[] = {
    { c_arrow, 12, 17, 0, 0 }, { c_ibeam, 5, 16, 2, 8 }, { c_hand, 13, 17, 4, 0 },
    { c_wait, 11, 12, 5, 6 }, { c_rh, 15, 9, 7, 4 }, { c_rh, 9, 15, 4, 7 },     /* V = transposed H */
    { 0, 11, 11, 5, 5 }, { 0, 11, 11, 5, 5 } };

static int diag_px(int x, int y, int n)
{
    int s = x + y, s2 = 2 * (n - 1) - s, d = x - y;
    if (s <= 5) return (x == 0 || y == 0 || s == 5) ? 1 : 2;
    if (s2 <= 5) return (x == n - 1 || y == n - 1 || s2 == 5) ? 1 : 2;
    return d == 0 ? 2 : (d == 1 || d == -1) ? 1 : 0;
}

static int shape_px(int shape, int x, int y)
{
    const struct cshape *c = &shapes[shape];
    if (shape == NTOS_CURSOR_RESIZE_V) return c_rh[x][y] == '#' ? 1 : c_rh[x][y] == '.' ? 2 : 0;
    if (shape == WM_CURSOR_RESIZE_NWSE) return diag_px(x, y, 11);
    if (shape == WM_CURSOR_RESIZE_NESW) return diag_px(10 - x, y, 11);
    char ch = c->rows[y][x];
    return ch == '#' ? 1 : ch == '.' ? 2 : 0;
}

/* ------------------------------------------------------------------ geometry helpers */
static bool decorated(const struct wm_win *w) { return (w->flags & NTOS_WIN_DECORATED) != 0; }

static struct ntos_rect client_of(const struct wm_win *w)
{
    return decorated(w) ? ntos_ui_window_client(&w->r) : w->r;
}

static struct ntos_rect extent_of(const struct wm_win *w)
{
    struct ntos_rect r = w->r;
    if (decorated(w) && !w->maximized) {
        int b = NTOS_SHADOW_BLUR;
        r = ntos_rect_make(r.x - b, r.y - b, r.w + 2 * b, r.h + 2 * b + NTOS_SHADOW_DY);
    }
    return r;
}

static bool visible(const struct wm_win *w) { return !w->minimized && !w->hidden; }

static void dmg_add(struct wm *wm, struct ntos_rect r)
{
    struct ntos_rect full = ntos_rect_make(0, 0, wm->screen->width, wm->screen->height), t;
    if (ntos_rect_intersect(&r, &full, &t))
        ntos_dirty_add(&wm->dmg, &t);
}

static void dmg_win(struct wm *wm, const struct wm_win *w) { dmg_add(wm, extent_of(w)); }

static struct wm_win *find(const struct wm *wm, int id)
{
    for (int i = 0; i < wm->n; i++)
        if (wm->order[i]->id == id) return wm->order[i];
    return NULL;
}

/* ------------------------------------------------------------------ events */
static void post(struct wm *wm, struct wm_win *w, const struct ntos_event *ev)
{
    uint16_t last = (uint16_t)((w->qt + WM_EVENT_QUEUE - 1) % WM_EVENT_QUEUE);
    if (w->qh != w->qt && (ev->type == NTOS_EV_MOUSE_MOVE || ev->type == NTOS_EV_RESIZE) &&
        w->q[last].type == ev->type) {
        w->q[last] = *ev;                       /* coalesce */
        return;
    }
    uint16_t nt = (uint16_t)((w->qt + 1) % WM_EVENT_QUEUE);
    if (nt == w->qh) {
        if (ev->type == NTOS_EV_MOUSE_MOVE) return;
        w->qh = (uint16_t)((w->qh + 1) % WM_EVENT_QUEUE);     /* drop oldest to keep the important one */
    }
    w->q[w->qt] = *ev;
    w->qt = (uint16_t)((w->qt + 1) % WM_EVENT_QUEUE);
    if (wm->be.event_posted) wm->be.event_posted(wm->be.ctx, w->id);
}

/* An event for the desktop shell (the window flagged NTOS_WIN_DESKTOP), whatever has focus: media change. -ENOENT: no shell yet */
int wm_post_desktop(struct wm *wm, const struct ntos_event *ev)
{
    for (int i = 0; i < wm->n; i++)
        if (wm->order[i]->flags & NTOS_WIN_DESKTOP) { post(wm, wm->order[i], ev); return 0; }
    return -NTOS_ENOENT;
}

static void post_simple(struct wm *wm, struct wm_win *w, uint32_t type, int x, int y, int button)
{
    struct ntos_event e;
    memset(&e, 0, sizeof e);
    e.type = type; e.window = w->id; e.x = x; e.y = y; e.button = (uint8_t)button;
    e.mods = (uint16_t)wm->mods;
    post(wm, w, &e);
}

static void post_mouse(struct wm *wm, struct wm_win *w, uint32_t type, int button, int wheel)
{
    struct ntos_rect c = client_of(w);
    struct ntos_event e;
    memset(&e, 0, sizeof e);
    e.type = type; e.window = w->id; e.x = wm->mx - c.x; e.y = wm->my - c.y;
    e.button = (uint8_t)button; e.wheel = (int8_t)wheel; e.mods = (uint16_t)wm->mods;
    post(wm, w, &e);
}

/* ------------------------------------------------------------------ z-order / focus */
static void raise(struct wm *wm, struct wm_win *w)
{
    int i = 0;
    while (wm->order[i] != w) i++;
    memmove(&wm->order[i], &wm->order[i + 1], (size_t)(wm->n - i - 1) * sizeof w);
    int j = wm->n - 1;                                   /* insert below the first higher layer */
    while (j > 0 && wm->order[j - 1]->layer > w->layer) j--;
    memmove(&wm->order[j + 1], &wm->order[j], (size_t)(wm->n - 1 - j) * sizeof w);
    wm->order[j] = w;
    dmg_win(wm, w);
}

static bool focusable(const struct wm_win *w)
{
    return visible(w) && !(w->flags & (NTOS_WIN_NOFOCUS | NTOS_WIN_DESKTOP));
}

static void focus_set(struct wm *wm, struct wm_win *w)
{
    if (wm->lock && w != wm->lock) { if (w) raise(wm, w); return; }   /* locked: the lock screen keeps the focus */
    struct wm_win *old = wm->focus;
    if (w) raise(wm, w);
    if (old == w) return;
    wm->focus = w;
    if (old) {
        old->focused = 0;
        post_simple(wm, old, NTOS_EV_FOCUS, 0, 0, 0);
        dmg_win(wm, old);
    }
    if (w) {
        w->focused = 1;
        post_simple(wm, w, NTOS_EV_FOCUS, 0, 0, 1);
        dmg_win(wm, w);
    }
}

static struct wm_win *pick_focus(struct wm *wm, const struct wm_win *exclude)
{
    for (int i = wm->n - 1; i >= 0; i--)
        if (wm->order[i] != exclude && focusable(wm->order[i])) return wm->order[i];
    return NULL;
}

/* ------------------------------------------------------------------ surfaces / resize */
static void surf_free(struct wm *wm, struct ntos_surface *s)
{
    if (s->pixels) wm->be.free_surface(wm->be.ctx, s);
    s->pixels = NULL;
}

static int surf_resize(struct wm *wm, struct wm_win *w, int cw, int ch)
{
    struct ntos_surface ns;
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;
    if (w->surf.pixels && cw == w->surf.width && ch == w->surf.height) return 0;
    if (wm->be.alloc_surface(wm->be.ctx, cw, ch, &ns)) return -NTOS_ENOMEM;
    if (w->surf.pixels) {
        int rw = cw < w->surf.width ? cw : w->surf.width, rh = ch < w->surf.height ? ch : w->surf.height;
        for (int y = 0; y < rh; y++)
            memcpy(ns.pixels + (size_t)y * ns.stride, w->surf.pixels + (size_t)y * w->surf.stride, (size_t)rw * 4);
        surf_free(wm, &w->surf);
    }
    w->surf = ns;
    return 0;
}

static int clamp_i(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* Move/resize to `r` (outer). notify: tell the client about a size change. */
static void apply_outer(struct wm *wm, struct wm_win *w, struct ntos_rect r, bool notify)
{
    struct ntos_rect oldc = client_of(w);
    int cw = decorated(w) ? r.w - NTOS_WIN_CHROME_W : r.w, ch = decorated(w) ? r.h - NTOS_WIN_CHROME_H : r.h;
    dmg_win(wm, w);
    if (cw != oldc.w || ch != oldc.h) {
        if (surf_resize(wm, w, cw, ch)) {                 /* out of memory: keep the old size */
            r.w = w->r.w; r.h = w->r.h;
        } else if (notify) {
            post_simple(wm, w, NTOS_EV_RESIZE, cw, ch, 0);
        }
    }
    w->r = r;
    dmg_win(wm, w);
}

/* keep at least part of the title bar reachable */
static struct ntos_rect clamp_pos(const struct wm *wm, struct ntos_rect r, const struct wm_win *w)
{
    if (!(w->flags & NTOS_WIN_DESKTOP) && decorated(w)) {
        r.x = clamp_i(r.x, 80 - r.w, wm->screen->width - 80);
        r.y = clamp_i(r.y, 0, wm->screen->height - NTOS_TITLEBAR_H);
    }
    return r;
}

static void set_maximized(struct wm *wm, struct wm_win *w, bool on)
{
    if (on == (w->maximized != 0)) return;
    if (on) {
        w->restore = w->r;
        w->maximized = 1;
        apply_outer(wm, w, wm->work, true);
    } else {
        w->maximized = 0;
        apply_outer(wm, w, w->restore, true);
    }
}

static void set_minimized(struct wm *wm, struct wm_win *w, bool on)
{
    if (on == (w->minimized != 0)) return;
    dmg_win(wm, w);
    w->minimized = on;
    if (!w->hidden) post_simple(wm, w, NTOS_EV_VISIBLE, 0, 0, on ? 0 : 1);
    if (on) {
        if (wm->g.w == w) wm->g.mode = G_NONE;
        if (wm->focus == w) {
            struct wm_win *n = pick_focus(wm, w);
            wm->focus = NULL;
            w->focused = 0;
            post_simple(wm, w, NTOS_EV_FOCUS, 0, 0, 0);
            if (n) focus_set(wm, n);
        }
    }
}

/* ------------------------------------------------------------------ hit testing */
static int edge_cursor(int edge)
{
    if ((edge & (EDGE_L | EDGE_T)) == (EDGE_L | EDGE_T) || (edge & (EDGE_R | EDGE_B)) == (EDGE_R | EDGE_B))
        return WM_CURSOR_RESIZE_NWSE;
    if (edge & (EDGE_L | EDGE_R)) {
        if (edge & (EDGE_T | EDGE_B)) return WM_CURSOR_RESIZE_NESW;
        return NTOS_CURSOR_RESIZE_H;
    }
    return NTOS_CURSOR_RESIZE_V;
}

static struct hit hit_test(const struct wm *wm, int x, int y)
{
    struct hit h = { NULL, Z_NONE, 0, 0 };
    if (wm->lock) { h.w = wm->lock; h.zone = Z_CLIENT; return h; }     /* locked: every click goes to the lock screen */
    for (int i = wm->n - 1; i >= 0; i--) {
        struct wm_win *w = wm->order[i];
        if (!visible(w)) continue;
        const struct ntos_rect *o = &w->r;
        bool resizable = decorated(w) && (w->flags & NTOS_WIN_RESIZABLE) && !w->maximized;
        struct ntos_rect big = resizable ? ntos_rect_inset(*o, -GRAB_OUT) : *o;
        if (!ntos_rect_contains(&big, x, y)) continue;
        h.w = w;
        if (resizable) {
            int e = 0;
            bool near_l = x < o->x + GRAB_IN, near_r = x >= o->x + o->w - GRAB_IN;
            bool near_t = y < o->y + GRAB_IN, near_b = y >= o->y + o->h - GRAB_IN;
            if (near_l || near_r || near_t || near_b) {
                if (near_l || (x < o->x + CORNER && (near_t || near_b))) e |= EDGE_L;
                if (near_r || (x >= o->x + o->w - CORNER && (near_t || near_b))) e |= EDGE_R;
                if (near_t || (y < o->y + CORNER && (near_l || near_r))) e |= EDGE_T;
                if (near_b || (y >= o->y + o->h - CORNER && (near_l || near_r))) e |= EDGE_B;
                if (e) { h.zone = Z_EDGE; h.edge = e; return h; }
            }
            if (!ntos_rect_contains(o, x, y)) { h.w = NULL; continue; }
        }
        if (decorated(w) && y < o->y + NTOS_TITLEBAR_H) {
            struct ntos_rect cb, mb, xb;
            ntos_ui_titlebar_buttons(o, &cb, &mb, &xb);
            if (ntos_rect_contains(&cb, x, y)) { h.zone = Z_BTN; h.btn = 1; return h; }
            if (ntos_rect_contains(&mb, x, y)) { h.zone = Z_BTN; h.btn = 2; return h; }
            if ((w->flags & NTOS_WIN_RESIZABLE) && ntos_rect_contains(&xb, x, y)) { h.zone = Z_BTN; h.btn = 3; return h; }
            h.zone = Z_TITLE;
            return h;
        }
        h.zone = Z_CLIENT;
        return h;
    }
    h.w = NULL;
    return h;
}

/* ------------------------------------------------------------------ pointer handling */
static void titlebar_damage(struct wm *wm, const struct wm_win *w)
{
    if (decorated(w)) dmg_add(wm, ntos_rect_make(w->r.x, w->r.y, w->r.w, NTOS_TITLEBAR_H));
}

static void set_shape(struct wm *wm, int s)
{
    if (s != wm->shape) { wm->shape = s; wm->cur_dirty = true; }
}

static void update_hover(struct wm *wm)
{
    struct hit h = hit_test(wm, wm->mx, wm->my);
    /* hover state of every window: title button highlight + "pointer left" notification */
    for (int i = 0; i < wm->n; i++) {
        struct wm_win *w = wm->order[i];
        int hb = (w == h.w && h.zone == Z_BTN) ? h.btn : 0;
        if (w->hover_btn != hb) { w->hover_btn = (uint8_t)hb; titlebar_damage(wm, w); }
        bool in = (w == h.w && h.zone == Z_CLIENT);
        if (w->hover_client && !in && !(wm->g.mode == G_CLIENT && wm->g.w == w)) {
            post_simple(wm, w, NTOS_EV_MOUSE_MOVE, -1, -1, 0);
            w->hover_client = 0;
        }
    }
    if (h.w && h.zone == Z_CLIENT && !(wm->g.mode == G_CLIENT && wm->g.w != h.w)) {
        h.w->hover_client = 1;
        post_mouse(wm, h.w, NTOS_EV_MOUSE_MOVE, 0, 0);
    }
    int s = NTOS_CURSOR_ARROW;
    if (wm->g.mode == G_RESIZE) s = edge_cursor(wm->g.edge);
    else if (wm->g.mode == G_CLIENT) s = wm->g.w->cursor;
    else if (h.zone == Z_EDGE) s = edge_cursor(h.edge);
    else if (h.zone == Z_CLIENT) s = h.w->cursor;
    set_shape(wm, s);
}

static void do_resize_drag(struct wm *wm)
{
    struct wm_win *w = wm->g.w;
    struct ntos_rect r = wm->g.r0;
    int dx = wm->mx - wm->g.sx, dy = wm->my - wm->g.sy, e = wm->g.edge;
    if (e & EDGE_R) r.w = wm->g.r0.w + dx;
    if (e & EDGE_B) r.h = wm->g.r0.h + dy;
    if (e & EDGE_L) { r.w = wm->g.r0.w - dx; }
    if (e & EDGE_T) { r.h = wm->g.r0.h - dy; }
    if (r.w < MIN_OUTER_W) r.w = MIN_OUTER_W;
    if (r.h < MIN_OUTER_H) r.h = MIN_OUTER_H;
    if (e & EDGE_L) r.x = wm->g.r0.x + wm->g.r0.w - r.w;
    if (e & EDGE_T) r.y = wm->g.r0.y + wm->g.r0.h - r.h;
    if (r.x != w->r.x || r.y != w->r.y || r.w != w->r.w || r.h != w->r.h) {
        w->pend = r; w->has_pend = 1;                 /* applied (once) in wm_tick */
    }
}

static void mouse_moved(struct wm *wm)
{
    wm->cur_dirty = true;
    switch (wm->g.mode) {
    case G_MOVE: {
        struct wm_win *w = wm->g.w;
        struct ntos_rect r = wm->g.r0;
        r.x += wm->mx - wm->g.sx; r.y += wm->my - wm->g.sy;
        r = clamp_pos(wm, r, w);
        if (r.x != w->r.x || r.y != w->r.y) {
            dmg_win(wm, w);
            w->r = r;
            dmg_win(wm, w);
        }
        break;
    }
    case G_RESIZE: do_resize_drag(wm); break;
    case G_CLIENT: post_mouse(wm, wm->g.w, NTOS_EV_MOUSE_MOVE, 0, 0); break;
    default: break;
    }
    update_hover(wm);
}

static void button_down(struct wm *wm, int button)
{
    struct hit h = hit_test(wm, wm->mx, wm->my);
    if (!h.w) return;
    struct wm_win *w = h.w;
    if (w->flags & NTOS_WIN_DESKTOP) {
        focus_set(wm, NULL);
        wm->g.mode = G_CLIENT; wm->g.w = w;
        post_mouse(wm, w, NTOS_EV_MOUSE_DOWN, button, 0);
        return;
    }
    if (w->flags & NTOS_WIN_NOFOCUS) {
        if (h.zone == Z_CLIENT) {
            wm->g.mode = G_CLIENT; wm->g.w = w;
            post_mouse(wm, w, NTOS_EV_MOUSE_DOWN, button, 0);
        }
        return;
    }
    if (wm->focus != w || w->layer == LAYER_NORMAL) focus_set(wm, w);
    switch (h.zone) {
    case Z_BTN:
        if (button == NTOS_BTN_LEFT) { wm->g.mode = G_BTN; wm->g.w = w; wm->g.btn = h.btn; }
        break;
    case Z_TITLE:
        if (button != NTOS_BTN_LEFT) break;
        {
            uint64_t now = wm->be.now_ms ? wm->be.now_ms(wm->be.ctx) : 0;
            if (wm->last_click_id == w->id && wm->last_click_ms && now - wm->last_click_ms <= (uint64_t)(wm->be.dblclick_ms ? wm->be.dblclick_ms(wm->be.ctx) : DOUBLE_CLICK_MS) &&
                (w->flags & NTOS_WIN_RESIZABLE)) {
                set_maximized(wm, w, !w->maximized);
                wm->last_click_ms = 0;
                break;
            }
            wm->last_click_ms = now ? now : 1; wm->last_click_id = w->id;
            if (!w->maximized) { wm->g.mode = G_MOVE; wm->g.w = w; wm->g.sx = wm->mx; wm->g.sy = wm->my; wm->g.r0 = w->r; }
        }
        break;
    case Z_EDGE:
        if (button == NTOS_BTN_LEFT) {
            wm->g.mode = G_RESIZE; wm->g.w = w; wm->g.sx = wm->mx; wm->g.sy = wm->my;
            wm->g.r0 = w->r; wm->g.edge = h.edge;
        }
        break;
    case Z_CLIENT:
        wm->g.mode = G_CLIENT; wm->g.w = w;
        post_mouse(wm, w, NTOS_EV_MOUSE_DOWN, button, 0);
        break;
    }
}

static void button_up(struct wm *wm, int button)
{
    struct wm_win *w = wm->g.w;
    if (wm->g.mode == G_CLIENT && w) {
        post_mouse(wm, w, NTOS_EV_MOUSE_UP, button, 0);
    } else if (wm->g.mode == G_BTN && w && button == NTOS_BTN_LEFT) {
        struct hit h = hit_test(wm, wm->mx, wm->my);
        if (h.w == w && h.zone == Z_BTN && h.btn == wm->g.btn) {
            if (h.btn == 1) post_simple(wm, w, NTOS_EV_CLOSE, 0, 0, 0);
            else if (h.btn == 2) set_minimized(wm, w, true);
            else if (h.btn == 3) set_maximized(wm, w, !w->maximized);
        }
    }
    if (wm->buttons == 0) {
        if (wm->g.mode == G_RESIZE && w && w->has_pend) {       /* settle immediately on release */
            w->has_pend = 0;
            apply_outer(wm, w, w->pend, true);
        }
        wm->g.mode = G_NONE; wm->g.w = NULL;
        update_hover(wm);
    }
}

void wm_input(struct wm *wm, const struct wm_raw *in)
{
    if (in->kind == WM_RAW_KEY) {
        wm->mods = in->mods;
        if (in->down && in->key == 0x3D && (in->mods & NTOS_MOD_ALT) && wm->focus && !wm->lock) {   /* Alt+F4 */
            post_simple(wm, wm->focus, NTOS_EV_CLOSE, 0, 0, 0);
            return;
        }
        struct wm_win *to = wm->focus;                         /* PrtSc (screenshot) and Win+L (lock) go to the desktop */
        int power = in->key == NTOS_KEY_POWER || in->key == NTOS_KEY_SLEEP;   /* power / sleep buttons: the desktop, locked or not */
        if (wm->lock && !power) to = wm->lock;                 /* locked: every other key goes to the lock screen */
        else if (power || in->key == NTOS_KEY_PRINTSCREEN || (in->key == 0x0F && (in->mods & NTOS_MOD_SUPER)))   /* PrtSc and Win+L */
            for (int i = 0; i < wm->n; i++) if (wm->order[i]->flags & NTOS_WIN_DESKTOP) { to = wm->order[i]; break; }
        if (!to) return;
        struct ntos_event e;
        memset(&e, 0, sizeof e);
        e.type = in->down ? NTOS_EV_KEY_DOWN : NTOS_EV_KEY_UP;
        e.window = to->id; e.key = in->key; e.codepoint = in->codepoint; e.mods = in->mods;
        post(wm, to, &e);
        return;
    }
    int nx = in->kind == WM_RAW_MOUSE_REL ? wm->mx + in->x : in->x;
    int ny = in->kind == WM_RAW_MOUSE_REL ? wm->my + in->y : in->y;
    nx = clamp_i(nx, 0, wm->screen->width - 1);
    ny = clamp_i(ny, 0, wm->screen->height - 1);
    if (nx != wm->mx || ny != wm->my) {
        wm->mx = nx; wm->my = ny;
        mouse_moved(wm);
    }
    uint8_t changed = (uint8_t)(in->buttons ^ wm->buttons);
    for (int b = 0; b < 5; b++) {                                   /* left, right, middle, side buttons 4 and 5 */
        uint8_t bit = (uint8_t)(1u << b);
        if (!(changed & bit)) continue;
        if (in->buttons & bit) { wm->buttons |= bit; button_down(wm, b + 1); }
        else { wm->buttons &= (uint8_t)~bit; button_up(wm, b + 1); }
    }
    if (in->wheel) {
        struct hit h = hit_test(wm, wm->mx, wm->my);
        struct wm_win *t = (wm->g.mode == G_CLIENT) ? wm->g.w : (h.zone == Z_CLIENT ? h.w : NULL);
        if (t) post_mouse(wm, t, NTOS_EV_MOUSE_WHEEL, 0, in->wheel);
    }
}

/* ------------------------------------------------------------------ compositing */
static bool covers(const struct wm_win *w, const struct ntos_rect *r)
{
    if (w->flags & NTOS_WIN_TRANSPARENT) return false;
    struct ntos_rect o = decorated(w) ? ntos_rect_inset(w->r, NTOS_WIN_RADIUS) : w->r;
    return r->x >= o.x && r->y >= o.y && r->x + r->w <= o.x + o.w && r->y + r->h <= o.y + o.h;
}

static void blit_client(struct ntos_gc *gc, const struct wm_win *w, struct ntos_rect c)
{
    if (!w->surf.pixels) return;
    struct ntos_rect old = ntos_gc_push_clip(gc, &c);              /* a surface bigger than its window (resize not
                                                                       settled yet) must not paint outside it */
    if (w->flags & NTOS_WIN_TRANSPARENT) ntos_blit_alpha(gc, c.x, c.y, &w->surf, NULL, 255);
    else ntos_blit(gc, c.x, c.y, &w->surf, NULL);
    ntos_gc_restore_clip(gc, old);
}

static void draw_window(struct wm *wm, struct ntos_gc *gc, const struct wm_win *w)
{
    struct ntos_rect c = client_of(w), ext = extent_of(w), t;
    if (!ntos_rect_intersect(&ext, &gc->clip, &t)) return;
    if (decorated(w)) {
        const struct ntos_theme *th = wm->th;
        if (!w->maximized) ntos_ui_window_shadow(gc, th, &w->r, w->focused);
        struct ntos_rect strips[4] = {
            { w->r.x, w->r.y, w->r.w, c.y - w->r.y },
            { w->r.x, c.y + c.h, w->r.w, w->r.y + w->r.h - (c.y + c.h) },
            { w->r.x, c.y, c.x - w->r.x, c.h },
            { c.x + c.w, c.y, w->r.x + w->r.w - (c.x + c.w), c.h } };
        for (int i = 0; i < 4; i++) {
            struct ntos_rect old = ntos_gc_push_clip(gc, &strips[i]);
            if (!ntos_rect_empty(&gc->clip))
                ntos_ui_window_chrome(gc, th, &w->r, w->title, w->focused, w->hover_btn,
                                      (w->flags & NTOS_WIN_RESIZABLE) != 0);
            ntos_gc_restore_clip(gc, old);
        }
    }
    blit_client(gc, w, c);
}

static void composite(struct wm *wm, const struct ntos_rect *r)
{
    struct ntos_gc gc;
    ntos_gc_init(&gc, wm->screen);
    ntos_gc_set_clip(&gc, r);
    if (ntos_rect_empty(&gc.clip)) return;
    int start = 0;
    for (int i = wm->n - 1; i >= 0; i--)
        if (visible(wm->order[i]) && covers(wm->order[i], &gc.clip)) { start = i; break; }
    for (int i = start; i < wm->n; i++)
        if (visible(wm->order[i])) draw_window(wm, &gc, wm->order[i]);
}

static struct ntos_rect cursor_rect(const struct wm *wm)
{
    const struct cshape *c = &shapes[wm->shape];
    struct ntos_rect r = ntos_rect_make(wm->mx - c->hx, wm->my - c->hy, c->w, c->h), t;
    struct ntos_rect full = ntos_rect_make(0, 0, wm->screen->width, wm->screen->height);
    ntos_rect_intersect(&r, &full, &t);
    return t;
}

static void cursor_restore(struct wm *wm)
{
    if (!wm->cur_drawn) return;
    const struct ntos_rect *r = &wm->cur_rect;
    for (int y = 0; y < r->h; y++)
        memcpy(wm->screen->pixels + (size_t)(r->y + y) * wm->screen->stride + r->x, wm->under + y * r->w, (size_t)r->w * 4);
    wm->cur_drawn = false;
}

static void cursor_draw(struct wm *wm)
{
    struct ntos_rect r = cursor_rect(wm);
    const struct cshape *c = &shapes[wm->shape];
    wm->cur_rect = r;
    wm->shape_drawn = wm->shape;
    if (ntos_rect_empty(&r)) return;
    for (int y = 0; y < r.h; y++)
        memcpy(wm->under + y * r.w, wm->screen->pixels + (size_t)(r.y + y) * wm->screen->stride + r.x, (size_t)r.w * 4);
    int ox = wm->mx - c->hx, oy = wm->my - c->hy;
    for (int y = r.y; y < r.y + r.h; y++)
        for (int x = r.x; x < r.x + r.w; x++) {
            int p = shape_px(wm->shape, x - ox, y - oy);
            if (p) wm->screen->pixels[(size_t)y * wm->screen->stride + x] = p == 1 ? wm->th->cursor_edge : wm->th->cursor_fill;
        }
    wm->cur_drawn = true;
}

bool wm_needs_tick(const struct wm *wm)
{
    if (wm->dmg.n || wm->cur_dirty) return true;
    for (int i = 0; i < wm->n; i++) if (wm->order[i]->has_pend) return true;
    return false;
}

int wm_pending_damage(const struct wm *wm) { return wm->dmg.n; }

int wm_tick(struct wm *wm)
{
    for (int i = 0; i < wm->n; i++) {
        struct wm_win *w = wm->order[i];
        if (w->has_pend) { w->has_pend = 0; apply_outer(wm, w, w->pend, true); }
    }
    if (!wm->dmg.n && !wm->cur_dirty) return 0;
    struct ntos_rect out[NTOS_DIRTY_MAX + 4];
    int n = 0;
    struct ntos_rect old_cur = wm->cur_drawn ? wm->cur_rect : ntos_rect_make(0, 0, 0, 0);
    bool restore = wm->cur_drawn && (wm->cur_dirty || wm->shape != wm->shape_drawn);
    for (int i = 0; i < wm->dmg.n && !restore && wm->cur_drawn; i++) {
        struct ntos_rect t;
        if (ntos_rect_intersect(&wm->dmg.r[i], &wm->cur_rect, &t)) restore = true;
    }
    if (restore) cursor_restore(wm);
    for (int i = 0; i < wm->dmg.n; i++) {
        composite(wm, &wm->dmg.r[i]);
        out[n++] = wm->dmg.r[i];
    }
    ntos_dirty_clear(&wm->dmg);
    if (!wm->cur_drawn) {
        cursor_draw(wm);
        if (!ntos_rect_empty(&old_cur)) out[n++] = old_cur;
        if (!ntos_rect_empty(&wm->cur_rect)) out[n++] = wm->cur_rect;
    }
    wm->cur_dirty = false;
    if (n && wm->be.present) wm->be.present(wm->be.ctx, out, n);
    return n;
}

void wm_damage_all(struct wm *wm)
{
    dmg_add(wm, ntos_rect_make(0, 0, wm->screen->width, wm->screen->height));
}

void wm_cursor_pos(const struct wm *wm, int *x, int *y) { *x = wm->mx; *y = wm->my; }
int wm_cursor_shape(const struct wm *wm) { return wm->shape; }
int wm_focus_id(const struct wm *wm) { return wm->focus ? wm->focus->id : 0; }

/* ------------------------------------------------------------------ lifecycle */
struct wm *wm_init(const struct wm_backend *be, struct ntos_surface *screen)
{
    struct wm *wm = be->alloc(be->ctx, sizeof *wm);
    if (!wm) return NULL;
    memset(wm, 0, sizeof *wm);
    wm->be = *be;
    wm->screen = screen;
    wm->th = &ntos_theme_light;
    wm->work = ntos_rect_make(0, 0, screen->width, screen->height);
    wm->next_id = 1;
    wm->mx = screen->width / 2; wm->my = screen->height / 2;
    wm->cur_dirty = true;
    return wm;
}

void wm_shutdown(struct wm *wm)
{
    struct wm_backend be = wm->be;
    while (wm->n) wm_destroy(wm, wm->order[wm->n - 1]->id);
    be.free(be.ctx, wm);
}

void wm_set_theme(struct wm *wm, const struct ntos_theme *th)
{
    wm->th = th;
    wm->theme_code = (wm->theme_code & ~1u) | (th->is_dark ? 1u : 0u);   /* keep what clients read back in step */
    wm->cur_dirty = true;
    wm_damage_all(wm);
}

/* System-wide theme switch (light/dark, accent, wallpaper): repaint the chrome and tell every client to redraw. */
void wm_set_theme_code(struct wm *wm, uint32_t code)
{
    wm->theme_code = code & NTOS_THEME_MASK;
    wm_set_theme(wm, ntos_theme_for_code(wm->theme_code));
    for (int i = 0; i < wm->n; i++) post_simple(wm, wm->order[i], NTOS_EV_REDRAW, 0, 0, 0);
}

void wm_set_dark(struct wm *wm, int dark)
{
    wm_set_theme_code(wm, (wm->theme_code & ~1u) | (dark ? 1u : 0u));
}

int wm_is_dark(const struct wm *wm) { return wm->th->is_dark; }
uint32_t wm_theme_code(const struct wm *wm) { return wm->theme_code; }

void wm_set_work_area(struct wm *wm, const struct ntos_rect *r)
{
    struct ntos_rect full = ntos_rect_make(0, 0, wm->screen->width, wm->screen->height);
    ntos_rect_intersect(r, &full, &wm->work);
    for (int i = 0; i < wm->n; i++)               /* keep maximised windows filling the work area */
        if (wm->order[i]->maximized) apply_outer(wm, wm->order[i], wm->work, true);
}

void wm_screen_changed(struct wm *wm)
{
    struct ntos_rect full = ntos_rect_make(0, 0, wm->screen->width, wm->screen->height);
    struct ntos_rect work;
    if (!ntos_rect_intersect(&wm->work, &full, &work) || work.w < full.w / 2 || work.h < full.h / 2) work = full;
    wm->work = work;
    for (int i = 0; i < wm->n; i++) {
        struct wm_win *w = wm->order[i];
        if (w->flags & NTOS_WIN_DESKTOP) apply_outer(wm, w, full, true);
        else if (w->maximized) apply_outer(wm, w, wm->work, true);
        else {
            struct ntos_rect r = w->r;
            if (r.w > full.w) r.w = full.w;                 /* bigger than the new screen: shrink to fit */
            if (r.h > full.h) r.h = full.h;
            if (r.x + r.w > full.w) r.x = full.w - r.w;
            if (r.y + r.h > full.h) r.y = full.h - r.h;
            if (r.x < 0) r.x = 0;
            if (r.y < 0) r.y = 0;
            apply_outer(wm, w, clamp_pos(wm, r, w), true);
        }
    }
    wm->mx = clamp_i(wm->mx, 0, full.w - 1);
    wm->my = clamp_i(wm->my, 0, full.h - 1);
    wm_damage_all(wm);
}

void wm_screen_info(const struct wm *wm, struct ntos_screen_info *o)
{
    memset(o, 0, sizeof *o);
    o->width = wm->screen->width; o->height = wm->screen->height; o->dark = (uint32_t)wm_is_dark(wm); o->theme = wm->theme_code;
    o->work_x = wm->work.x; o->work_y = wm->work.y; o->work_w = wm->work.w; o->work_h = wm->work.h;
}

/* ------------------------------------------------------------------ window API */
int wm_create(struct wm *wm, const struct ntos_win_desc *d)
{
    if (wm->n >= WM_MAX_WINDOWS) return -NTOS_EMFILE;
    if (!d || d->width < 1 || d->height < 1 || d->width > 16384 || d->height > 16384) return -NTOS_EINVAL;
    if ((d->flags & NTOS_WIN_LOCK) && wm->lock) return -NTOS_EBUSY;
    struct wm_win *w = wm->be.alloc(wm->be.ctx, sizeof *w);
    if (!w) return -NTOS_ENOMEM;
    memset(w, 0, sizeof *w);
    w->flags = d->flags;
    bool dec = (d->flags & NTOS_WIN_DECORATED) != 0;
    int ow = d->width + (dec ? NTOS_WIN_CHROME_W : 0), oh = d->height + (dec ? NTOS_WIN_CHROME_H : 0);
    if (wm->be.alloc_surface(wm->be.ctx, d->width, d->height, &w->surf)) {
        wm->be.free(wm->be.ctx, w);
        return -NTOS_ENOMEM;
    }
    int x = d->x, y = d->y;
    if (d->x == NTOS_WIN_POS_AUTO || d->y == NTOS_WIN_POS_AUTO) {
        int step = 28, span = 8;
        x = wm->work.x + 40 + (wm->cascade % span) * step;
        y = wm->work.y + 30 + (wm->cascade % span) * step;
        wm->cascade++;
        if (x + ow > wm->work.x + wm->work.w) x = wm->work.x + wm->work.w - ow;
        if (y + oh > wm->work.y + wm->work.h) y = wm->work.y + wm->work.h - oh;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
    }
    w->r = ntos_rect_make(x, y, ow, oh);
    w->layer = (d->flags & NTOS_WIN_LOCK) ? LAYER_LOCK : (d->flags & NTOS_WIN_DESKTOP) ? LAYER_DESKTOP :
               (d->flags & NTOS_WIN_TOPMOST) ? LAYER_TOP : LAYER_NORMAL;
    if (d->title) {
        size_t i = 0;
        for (; i < sizeof w->title - 1 && d->title[i]; i++) w->title[i] = d->title[i];
        w->title[i] = 0;
    }
    w->id = wm->next_id++;
    int pos = wm->n;
    while (pos > 0 && wm->order[pos - 1]->layer > w->layer) pos--;
    memmove(&wm->order[pos + 1], &wm->order[pos], (size_t)(wm->n - pos) * sizeof w);
    wm->order[pos] = w;
    wm->n++;
    dmg_win(wm, w);
    if (d->flags & NTOS_WIN_LOCK) {                   /* drop any drag; the lock screen takes the focus */
        wm->g.mode = G_NONE; wm->g.w = NULL;
        focus_set(wm, w);
        wm->lock = w;
        update_hover(wm);
    } else if (!(d->flags & (NTOS_WIN_NOFOCUS | NTOS_WIN_DESKTOP))) focus_set(wm, w);
    return w->id;
}

void wm_destroy(struct wm *wm, int id)
{
    struct wm_win *w = find(wm, id);
    if (!w) return;
    dmg_win(wm, w);
    if (wm->g.w == w) { wm->g.mode = G_NONE; wm->g.w = NULL; }
    int i = 0;
    while (wm->order[i] != w) i++;
    memmove(&wm->order[i], &wm->order[i + 1], (size_t)(wm->n - i - 1) * sizeof w);
    wm->n--;
    if (wm->lock == w) wm->lock = NULL;
    if (wm->focus == w) {
        wm->focus = NULL;
        struct wm_win *nf = pick_focus(wm, w);
        if (nf) focus_set(wm, nf);
    }
    surf_free(wm, &w->surf);
    wm->be.free(wm->be.ctx, w);
    update_hover(wm);
}

int wm_surface(struct wm *wm, int id, struct ntos_surface *out)
{
    struct wm_win *w = find(wm, id);
    if (!w) return -NTOS_ENOENT;
    *out = w->surf;
    return 0;
}

int wm_present(struct wm *wm, int id, const struct ntos_rect *dirty, int n)
{
    struct wm_win *w = find(wm, id);
    if (!w) return -NTOS_ENOENT;
    if (!visible(w)) return 0;
    struct ntos_rect c = client_of(w), full = ntos_rect_make(0, 0, c.w, c.h);
    if (!dirty || n <= 0) { dmg_add(wm, ntos_rect_make(c.x, c.y, c.w, c.h)); return 0; }
    for (int i = 0; i < n; i++) {
        struct ntos_rect t;
        if (ntos_rect_intersect(&dirty[i], &full, &t))
            dmg_add(wm, ntos_rect_make(c.x + t.x, c.y + t.y, t.w, t.h));
    }
    return 0;
}

int wm_next_event(struct wm *wm, int id, struct ntos_event *ev)
{
    struct wm_win *w = find(wm, id);
    if (!w || w->qh == w->qt) return 0;
    *ev = w->q[w->qh];
    w->qh = (uint16_t)((w->qh + 1) % WM_EVENT_QUEUE);
    return 1;
}

int wm_set(struct wm *wm, int id, int prop, uint64_t v)
{
    struct wm_win *w = find(wm, id);
    if (!w) return -NTOS_ENOENT;
    switch (prop) {
    case NTOS_WINP_TITLE: {
        const char *s = (const char *)(uintptr_t)v;
        size_t i = 0;
        if (s) for (; i < sizeof w->title - 1 && s[i]; i++) w->title[i] = s[i];
        w->title[i] = 0;
        titlebar_damage(wm, w);
        return 0;
    }
    case NTOS_WINP_POS: {
        struct ntos_rect r = w->r;
        r.x = (int32_t)(uint32_t)(v & 0xFFFFFFFFu); r.y = (int32_t)(uint32_t)(v >> 32);
        r = clamp_pos(wm, r, w);
        if (w->maximized) return 0;
        dmg_win(wm, w); w->r = r; dmg_win(wm, w);
        return 0;
    }
    case NTOS_WINP_SIZE: {
        int cw = (int)(uint32_t)(v & 0xFFFFFFFFu), ch = (int)(uint32_t)(v >> 32);
        if (cw < 1 || ch < 1 || cw > 16384 || ch > 16384) return -NTOS_EINVAL;
        if (w->maximized) return 0;
        struct ntos_rect r = w->r;
        r.w = cw + (decorated(w) ? NTOS_WIN_CHROME_W : 0); r.h = ch + (decorated(w) ? NTOS_WIN_CHROME_H : 0);
        apply_outer(wm, w, r, false);
        return w->r.w == r.w && w->r.h == r.h ? 0 : -NTOS_ENOMEM;
    }
    case NTOS_WINP_FLAGS: {
        uint32_t nf = ((uint32_t)v & ~(uint32_t)NTOS_WIN_LOCK) | (w->flags & NTOS_WIN_LOCK);   /* lock: at create only */
        bool wasdec = decorated(w);
        struct ntos_rect c = client_of(w);
        dmg_win(wm, w);
        w->flags = nf;
        if (decorated(w) != wasdec) {                 /* keep the client where it is */
            if (decorated(w)) w->r = ntos_rect_make(c.x - 1, c.y - NTOS_TITLEBAR_H - 1, c.w + NTOS_WIN_CHROME_W, c.h + NTOS_WIN_CHROME_H);
            else w->r = c;
        }
        dmg_win(wm, w);
        return 0;
    }
    case NTOS_WINP_VISIBLE:
        if (v && w->hidden) { w->hidden = 0; dmg_win(wm, w); if (!w->minimized) post_simple(wm, w, NTOS_EV_VISIBLE, 0, 0, 1); }
        else if (!v && !w->hidden) {
            dmg_win(wm, w);
            w->hidden = 1;
            if (!w->minimized) post_simple(wm, w, NTOS_EV_VISIBLE, 0, 0, 0);
            if (wm->focus == w) { wm->focus = NULL; w->focused = 0; struct wm_win *n = pick_focus(wm, w); if (n) focus_set(wm, n); }
        }
        return 0;
    case NTOS_WINP_ICON:
        if (v > 255) return -NTOS_EINVAL;
        w->icon = (uint8_t)v;
        return 0;
    case NTOS_WINP_CURSOR:
        if (v > NTOS_CURSOR_RESIZE_V) return -NTOS_EINVAL;
        w->cursor = (uint8_t)v;
        update_hover(wm);
        return 0;
    }
    return -NTOS_EINVAL;
}

/* ------------------------------------------------------------------ shell calls */
static void fill_info(const struct wm_win *w, struct wm_win_info *o)
{
    memset(o, 0, sizeof *o);
    o->id = w->id; o->flags = w->flags; o->rect = w->r;
    o->state = (w->minimized ? WM_WIN_MINIMIZED : 0) | (w->maximized ? WM_WIN_MAXIMIZED : 0) |
               (w->focused ? WM_WIN_FOCUSED : 0) |
               ((decorated(w) && w->layer == LAYER_NORMAL && !(w->flags & NTOS_WIN_NOFOCUS) && !w->hidden) ? WM_WIN_TASKBAR : 0);
    o->state |= (uint32_t)w->icon << 16;                  /* NTOS_WINS_ICON(state) */
    memcpy(o->title, w->title, sizeof o->title - 1);
}

int wm_list(const struct wm *wm, struct wm_win_info *out, int max)
{
    int n = wm->n < max ? wm->n : max;
    for (int i = 0; i < n; i++) fill_info(wm->order[i], &out[i]);
    return n;
}

int wm_window_info(const struct wm *wm, int id, struct wm_win_info *out)
{
    struct wm_win *w = find(wm, id);
    if (!w) return -NTOS_ENOENT;
    fill_info(w, out);
    return 0;
}

void wm_activate(struct wm *wm, int id)
{
    struct wm_win *w = find(wm, id);
    if (!w || w->hidden) return;
    if (w->minimized) set_minimized(wm, w, false);
    if (focusable(w)) focus_set(wm, w);
}

void wm_minimize(struct wm *wm, int id)
{
    struct wm_win *w = find(wm, id);
    if (w && decorated(w)) set_minimized(wm, w, true);
}

void wm_request_close(struct wm *wm, int id)
{
    struct wm_win *w = find(wm, id);
    if (w) post_simple(wm, w, NTOS_EV_CLOSE, 0, 0, 0);
}
