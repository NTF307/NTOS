/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wm_host.h"
#include "../gui/widgets.h"

#define CANARY 2779096485u
#ifdef _WIN32
#include <windows.h>
static uint64_t real_ms(void) { return GetTickCount64(); }
#else
static uint64_t real_ms(void) { return 0; }
#endif

/* ------------------------------------------------------------------ backend */
static int be_alloc_surface(void *ctx, int w, int h, struct ntos_surface *out)
{
    (void)ctx;
    int stride = w + 3;                                    /* odd pitch + padding on purpose */
    size_t rows = (size_t)h + 2 * HOSTWM_GUARD, n = (size_t)stride * rows;
    uint32_t *mem = malloc(n * 4);
    if (!mem) return -1;
    for (size_t i = 0; i < n; i++) mem[i] = CANARY;
    uint32_t *px = mem + (size_t)HOSTWM_GUARD * stride;
    for (int y = 0; y < h; y++) memset(px + (size_t)y * stride, 0, (size_t)w * 4);
    out->pixels = px; out->width = w; out->height = h; out->stride = stride; out->reserved = 0;
    return 0;
}

static int check_guard(const struct ntos_surface *s)
{
    uint32_t *mem = s->pixels - (size_t)HOSTWM_GUARD * s->stride;
    size_t rows = (size_t)s->height + 2 * HOSTWM_GUARD;
    int bad = 0;
    for (size_t y = 0; y < rows; y++)
        for (int x = 0; x < s->stride; x++) {
            bool inside = y >= HOSTWM_GUARD && y < HOSTWM_GUARD + (size_t)s->height && x < s->width;
            if (!inside && mem[y * s->stride + x] != CANARY) bad = 1;
        }
    return bad;
}

static struct hostwm *g_cur;           /* for violation accounting in free */
static void be_free_surface(void *ctx, struct ntos_surface *s)
{
    struct hostwm *h = ctx;
    if (check_guard(s)) h->guard_violations++;
    free(s->pixels - (size_t)HOSTWM_GUARD * s->stride);
}
static void *be_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n); }
static void be_free(void *ctx, void *p) { (void)ctx; free(p); }
static void be_present(void *ctx, const struct ntos_rect *r, int n)
{
    struct hostwm *h = ctx;
    h->present_calls++; h->present_rects += n;
    for (int i = 0; i < n; i++) h->present_px += (long long)r[i].w * r[i].h;
}
static uint64_t be_now(void *ctx) { struct hostwm *h = ctx; return h->real_time ? real_ms() : h->now_ms; }

/* ------------------------------------------------------------------ shell env */
static void env_launch(void *ctx, const char *id)
{
    struct hostwm *h = ctx;
    h->launched++;
    strncpy(h->last_launch, id, sizeof h->last_launch - 1);
    static const struct { const char *id, *title; int kind, w, ch; } t[] = {
        { "files", "Files", FA_PANEL, 520, 360 }, { "notes", "Notes", FA_TEXT, 480, 320 },
        { "terminal", "Terminal", FA_TEXT, 560, 340 }, { "imageview", "Image viewer", FA_ANIM, 420, 300 },
        { "settings", "Settings", FA_PANEL, 560, 420 } };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++)
        if (!strcmp(t[i].id, id))
            hostwm_app(h, t[i].kind, t[i].title, NTOS_WIN_POS_AUTO, NTOS_WIN_POS_AUTO, t[i].w, t[i].ch,
                       NTOS_WIN_DECORATED | NTOS_WIN_RESIZABLE);
}

static void env_time(void *ctx, struct shell_time *t)
{
    struct hostwm *h = ctx;
    *t = h->clock;
}

/* ------------------------------------------------------------------ lifecycle */
int hostwm_init(struct hostwm *h, int w, int hh, const struct ntos_theme *th, int with_shell)
{
    memset(h, 0, sizeof *h);
    g_cur = h;
    int stride = w + 5;
    size_t rows = (size_t)hh + 2 * HOSTWM_GUARD, n = (size_t)stride * rows;
    h->screen_mem = malloc(n * 4);
    for (size_t i = 0; i < n; i++) h->screen_mem[i] = CANARY;
    h->screen.pixels = h->screen_mem + (size_t)HOSTWM_GUARD * stride;
    h->screen.width = w; h->screen.height = hh; h->screen.stride = stride;
    for (int y = 0; y < hh; y++) memset(h->screen.pixels + (size_t)y * stride, 0, (size_t)w * 4);
    h->now_ms = 1000;
    h->clock = (struct shell_time){ 10, 42, 4, 3, 11 };
    struct wm_backend be = { h, be_alloc_surface, be_free_surface, be_alloc, be_free, be_present, be_now, NULL };
    h->wm = wm_init(&be, &h->screen);
    if (!h->wm) return -1;
    wm_set_theme(h->wm, th);
    wm_client_direct(&h->cl, h->wm);
    if (with_shell) {
        struct shell_env env = { h, env_launch, env_time };
        if (shell_init(&h->sh, &h->cl, &env, th)) return -2;
    }
    return 0;
}

void hostwm_shutdown(struct hostwm *h)
{
    wm_shutdown(h->wm);
    h->wm = NULL;
    free(h->screen_mem);
}

int hostwm_guards_ok(struct hostwm *h)
{
    int stride = h->screen.stride;
    size_t rows = (size_t)h->screen.height + 2 * HOSTWM_GUARD;
    for (size_t y = 0; y < rows; y++)
        for (int x = 0; x < stride; x++) {
            bool inside = y >= HOSTWM_GUARD && y < HOSTWM_GUARD + (size_t)h->screen.height && x < h->screen.width;
            if (!inside && h->screen_mem[y * stride + x] != CANARY) return 0;
        }
    return h->guard_violations == 0;
}

/* ------------------------------------------------------------------ fake clients */
static void fa_panel(struct fakeapp *a, struct ntos_gc *gc, const struct ntos_theme *th, int w, int ch)
{
    const struct ntos_font *h1 = ntos_font_get(NTOS_FONT_HEADING), *b = ntos_font_get(NTOS_FONT_BODY),
                           *cap = ntos_font_get(NTOS_FONT_CAPTION);
    static const char *items[] = { "Documents", "Pictures", "Music", "Downloads", "Projects" };
    struct ntos_rect all = ntos_rect_make(0, 0, w, ch);
    ntos_fill_rect(gc, &all, th->bg);
    int x = NTOS_SPACE_M, y = NTOS_SPACE_M;
    ntos_font_draw(gc, h1, x, y, "Overview", -1, th->text);
    y += ntos_font_line(h1);
    ntos_font_draw(gc, cap, x, y, a->focused ? "This window has focus." : "Click to focus this window.", -1, th->text_dim);
    y += ntos_font_line(cap) + NTOS_SPACE_M;
    struct ntos_rect lr = ntos_rect_make(x, y, w / 2 - 2 * x, ch - y - NTOS_SPACE_M);
    if (lr.w > 60 && lr.h > 40) ntos_ui_list(gc, th, &lr, items, 5, 1, -1, 0);
    int rx = w / 2, rw = w - rx - NTOS_SPACE_M;
    if (rw > 80) {
        struct ntos_rect tf = ntos_rect_make(rx, y, rw, NTOS_CTRL_H);
        ntos_ui_textfield(gc, th, &tf, "report.txt", "", 6, a->focused ? NTOS_UI_FOCUS : 0);
        struct ntos_rect pr = ntos_rect_make(rx, y + 48, rw, NTOS_PROGRESS_H);
        ntos_ui_progress(gc, th, &pr, 40 + a->ticks % 50, 100);
        struct ntos_rect b1 = ntos_rect_make(rx, y + 72, 90, NTOS_CTRL_H);
        ntos_ui_button(gc, th, &b1, "Open", NTOS_UI_DEFAULT);
    }
}

static void fa_text(struct fakeapp *a, struct ntos_gc *gc, const struct ntos_theme *th, int w, int ch)
{
    const struct ntos_font *m = ntos_font_get(NTOS_FONT_CODE);
    struct ntos_rect all = ntos_rect_make(0, 0, w, ch);
    ntos_fill_rect(gc, &all, th->surface);
    ntos_font_draw(gc, m, 10, 10, "$ type here (keys are routed to the focused window)", -1, th->text_dim);
    ntos_font_draw(gc, m, 10, 10 + ntos_font_line(m), a->text, a->len, th->text);
    int cx = 10 + ntos_font_width(m, a->text, a->len);
    if (a->focused) ntos_vline(gc, cx, 10 + ntos_font_line(m), ntos_font_height(m), th->accent);
}

static void fa_anim(struct fakeapp *a, struct ntos_gc *gc, const struct ntos_theme *th, int w, int ch)
{
    struct ntos_rect all = ntos_rect_make(0, 0, w, ch);
    ntos_gradient_v(gc, &all, th->surface_alt, th->surface);
    struct ntos_rect ball = ntos_rect_make(a->bx, a->by, 28, 28);
    ntos_shadow(gc, &ball, 8, 0, 4, th->shadow, &ball);
    ntos_round_rect(gc, &ball, 14, th->accent, 0);
}

void fakeapp_draw(struct fakeapp *a)
{
    struct hostwm *h = a->h;
    struct ntos_surface s;
    if (a->closed || h->cl.surface(h->cl.ctx, a->id, &s)) return;
    struct ntos_gc gc;
    ntos_gc_init(&gc, &s);
    a->w = s.width; a->ch = s.height;
    const struct ntos_theme *th = h->sh.th ? h->sh.th : &ntos_theme_light;
    if (a->kind == FA_PANEL) fa_panel(a, &gc, th, s.width, s.height);
    else if (a->kind == FA_TEXT) fa_text(a, &gc, th, s.width, s.height);
    else fa_anim(a, &gc, th, s.width, s.height);
    a->draws++;
    h->cl.present(h->cl.ctx, a->id, NULL, 0);
}

struct fakeapp *hostwm_app(struct hostwm *h, int kind, const char *title, int x, int y, int cw, int ch, uint32_t flags)
{
    if (h->napps >= HOSTWM_MAX_APPS) return NULL;
    struct fakeapp *a = &h->apps[h->napps];
    memset(a, 0, sizeof *a);
    struct ntos_win_desc d = { title, x, y, cw, ch, flags, 0 };
    a->id = h->cl.create(h->cl.ctx, &d);
    if (a->id <= 0) return NULL;
    h->napps++;
    a->h = h; a->kind = kind; a->bx = 20; a->by = 20; a->vx = 3; a->vy = 2;
    fakeapp_draw(a);
    return a;
}

struct fakeapp *hostwm_app_by_id(struct hostwm *h, int id)
{
    for (int i = 0; i < h->napps; i++) if (h->apps[i].id == id) return &h->apps[i];
    return NULL;
}

static void fakeapp_poll(struct fakeapp *a)
{
    struct hostwm *h = a->h;
    struct ntos_event e;
    int redraw = 0;
    while (!a->closed && h->cl.next_event(h->cl.ctx, a->id, &e)) {
        switch (e.type) {
        case NTOS_EV_CLOSE: a->ncloses++; h->cl.destroy(h->cl.ctx, a->id); a->closed = 1; break;
        case NTOS_EV_RESIZE: a->nresizes++; a->last_resize_w = (uint32_t)e.x; a->last_resize_h = (uint32_t)e.y; redraw = 1; break;
        case NTOS_EV_FOCUS: a->nfocus_ev++; a->focused = e.button; redraw = 1; break;
        case NTOS_EV_KEY_DOWN:
            a->nkeys++;
            if (e.codepoint && a->len < (int)sizeof a->text - 1) { a->text[a->len++] = (char)e.codepoint; redraw = 1; }
            else if (e.key == 0x2A && a->len) { a->len--; redraw = 1; }
            break;
        default: break;
        }
    }
    if (a->closed) return;
    if (a->kind == FA_ANIM) {                         /* bouncing ball: two small dirty rects per frame */
        struct ntos_surface s;
        if (h->cl.surface(h->cl.ctx, a->id, &s)) return;
        struct ntos_rect old = ntos_rect_make(a->bx - 10, a->by - 10, 48, 52);
        a->bx += a->vx; a->by += a->vy;
        if (a->bx < 0 || a->bx > s.width - 28) { a->vx = -a->vx; a->bx += 2 * a->vx; }
        if (a->by < 0 || a->by > s.height - 28) { a->vy = -a->vy; a->by += 2 * a->vy; }
        struct ntos_gc gc; ntos_gc_init(&gc, &s);
        const struct ntos_theme *th = h->sh.th ? h->sh.th : &ntos_theme_light;
        struct ntos_rect nw = ntos_rect_make(a->bx - 10, a->by - 10, 48, 52);
        struct ntos_rect dirty[2] = { old, nw };
        for (int i = 0; i < 2; i++) {
            struct ntos_rect old_clip = ntos_gc_push_clip(&gc, &dirty[i]);
            fa_anim(a, &gc, th, s.width, s.height);
            ntos_gc_restore_clip(&gc, old_clip);
        }
        h->cl.present(h->cl.ctx, a->id, dirty, 2);
        a->draws++;
    }
    a->ticks++;
    if (redraw) fakeapp_draw(a);
}

/* ------------------------------------------------------------------ stepping + input */
int hostwm_step(struct hostwm *h)
{
    for (int i = 0; i < h->napps; i++) if (!h->apps[i].closed) fakeapp_poll(&h->apps[i]);
    if (h->sh.bar) shell_poll(&h->sh);
    return wm_tick(h->wm);
}

static uint8_t g_buttons;
static void send_mouse(struct hostwm *h, int x, int y, int wheel)
{
    struct wm_raw r;
    memset(&r, 0, sizeof r);
    r.kind = WM_RAW_MOUSE_ABS; r.x = x; r.y = y; r.buttons = g_buttons; r.wheel = (int8_t)wheel;
    wm_input(h->wm, &r);
}

void hostwm_mouse(struct hostwm *h, int x, int y) { send_mouse(h, x, y, 0); }

void hostwm_button(struct hostwm *h, int button, int down)
{
    int x, y;
    wm_cursor_pos(h->wm, &x, &y);
    if (down) g_buttons |= (uint8_t)(1u << (button - 1)); else g_buttons &= (uint8_t)~(1u << (button - 1));
    send_mouse(h, x, y, 0);
}

void hostwm_click(struct hostwm *h, int x, int y)
{
    hostwm_mouse(h, x, y);
    hostwm_button(h, NTOS_BTN_LEFT, 1);
    hostwm_button(h, NTOS_BTN_LEFT, 0);
}

void hostwm_wheel(struct hostwm *h, int w)
{
    int x, y;
    wm_cursor_pos(h->wm, &x, &y);
    send_mouse(h, x, y, w);
}

void hostwm_key(struct hostwm *h, uint32_t key, uint32_t cp, uint16_t mods, int down)
{
    struct wm_raw r;
    memset(&r, 0, sizeof r);
    r.kind = WM_RAW_KEY; r.key = key; r.codepoint = cp; r.mods = mods; r.down = (uint8_t)down;
    wm_input(h->wm, &r);
}

void hostwm_set_theme(struct hostwm *h, const struct ntos_theme *th)
{
    wm_set_theme(h->wm, th);
    if (h->sh.bar) shell_set_theme(&h->sh, th);
    for (int i = 0; i < h->napps; i++) fakeapp_draw(&h->apps[i]);
}

/* ------------------------------------------------------------------ verification */
long long hostwm_verify_full(struct hostwm *h)
{
    int w = h->screen.width, hh = h->screen.height;
    uint32_t *snap = malloc((size_t)w * hh * 4);
    for (int y = 0; y < hh; y++) memcpy(snap + (size_t)y * w, h->screen.pixels + (size_t)y * h->screen.stride, (size_t)w * 4);
    while (wm_needs_tick(h->wm)) wm_tick(h->wm);          /* flush anything pending first */
    long long diff = 0;
    for (int y = 0; y < hh; y++)
        for (int x = 0; x < w; x++)
            if (snap[(size_t)y * w + x] != h->screen.pixels[(size_t)y * h->screen.stride + x]) diff++;
    /* full recomposite (cursor is restored, windows redrawn, cursor redrawn) */
    wm_damage_all(h->wm);
    wm_tick(h->wm);
    long long d2 = 0;
    for (int y = 0; y < hh; y++)
        for (int x = 0; x < w; x++)
            if (snap[(size_t)y * w + x] != h->screen.pixels[(size_t)y * h->screen.stride + x]) d2++;
    free(snap);
    (void)diff;
    return d2;
}
