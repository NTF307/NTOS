/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Window manager tests: scripted scenarios (drag, resize, focus, minimise, maximise, close, layers,
 * keyboard, shell) asserting state and pixels, plus a randomised fuzz that checks the damage
 * tracking is exact (incremental result == full recomposite), nothing is written out of bounds,
 * and nothing crashes. Also the timing benchmark. */
#include <ntos/syscall.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wm_host.h"
#include "../gui/widgets.h"

static int g_pass, g_fail;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define SW 1024
#define SH 768
#define BAR_Y (SH - NTOS_TASKBAR_H)

static uint32_t rng = 987654321u;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

static struct wm_win_info info(struct hostwm *h, int id)
{
    struct wm_win_info wi;
    memset(&wi, 0, sizeof wi);
    if (wm_window_info(h->wm, id, &wi)) wi.id = 0;
    return wi;
}

static uint32_t px(struct hostwm *h, int x, int y) { return h->screen.pixels[(size_t)y * h->screen.stride + x]; }

static uint32_t surf_px(struct hostwm *h, int id, int x, int y)
{
    struct ntos_surface s;
    if (wm_surface(h->wm, id, &s)) return 0;
    return s.pixels[(size_t)y * s.stride + x];
}

static int index_of(struct hostwm *h, int id)
{
    struct wm_win_info l[WM_MAX_WINDOWS];
    int n = wm_list(h->wm, l, WM_MAX_WINDOWS);
    for (int i = 0; i < n; i++) if (l[i].id == id) return i;
    return -1;
}

static void settle(struct hostwm *h) { h->now_ms += 700; for (int i = 0; i < 3; i++) hostwm_step(h); }

static struct fakeapp *mk(struct hostwm *h, int kind, const char *t, int x, int y, int w, int ch, uint32_t f)
{
    struct fakeapp *a = hostwm_app(h, kind, t, x, y, w, ch, f);
    settle(h);
    return a;
}

#define RZ (NTOS_WIN_DECORATED | NTOS_WIN_RESIZABLE)

static void drag(struct hostwm *h, int x0, int y0, int x1, int y1)
{
    hostwm_mouse(h, x0, y0);
    hostwm_button(h, NTOS_BTN_LEFT, 1);
    for (int i = 1; i <= 8; i++) { hostwm_mouse(h, x0 + (x1 - x0) * i / 8, y0 + (y1 - y0) * i / 8); hostwm_step(h); }
    hostwm_button(h, NTOS_BTN_LEFT, 0);
    settle(h);
}

/* ------------------------------------------------------------------ scenarios */
static void test_basic_focus_drag(void)
{
    struct hostwm h;
    CHECK(hostwm_init(&h, SW, SH, &ntos_theme_light, 1) == 0);
    settle(&h);
    struct fakeapp *a = mk(&h, FA_PANEL, "Alpha", 100, 80, 400, 300, RZ);
    struct fakeapp *b = mk(&h, FA_TEXT, "Beta", 300, 150, 400, 300, RZ);
    CHECK(a && b && a->id != b->id);
    CHECK(wm_focus_id(h.wm) == b->id);
    CHECK(b->focused == 1 && a->focused == 0);
    /* z-order: wallpaper < Alpha < Beta < taskbar */
    CHECK(index_of(&h, a->id) < index_of(&h, b->id) && index_of(&h, b->id) < index_of(&h, h.sh.bar));
    CHECK(index_of(&h, h.sh.wall) == 0);
    /* pixels: Beta's client shows Beta's surface, wallpaper shows wallpaper */
    struct wm_win_info bi = info(&h, b->id);
    CHECK(px(&h, bi.rect.x + 20, bi.rect.y + NTOS_TITLEBAR_H + 20) == surf_px(&h, b->id, 19, 19));
    CHECK(px(&h, 900, 100) == surf_px(&h, h.sh.wall, 900, 100));
    CHECK(hostwm_verify_full(&h) == 0);

    /* click Alpha's title: focus + raise */
    struct wm_win_info ai = info(&h, a->id);
    hostwm_click(&h, ai.rect.x + 60, ai.rect.y + 15);
    settle(&h);
    CHECK(wm_focus_id(h.wm) == a->id && a->focused == 1 && b->focused == 0);
    CHECK(index_of(&h, a->id) > index_of(&h, b->id));
    CHECK(a->nfocus_ev >= 1 && b->nfocus_ev >= 2);
    CHECK(hostwm_verify_full(&h) == 0);

    /* drag Alpha by (+50,+40) */
    ai = info(&h, a->id);
    drag(&h, ai.rect.x + 60, ai.rect.y + 15, ai.rect.x + 110, ai.rect.y + 55);
    struct wm_win_info a2 = info(&h, a->id);
    CHECK(a2.rect.x == ai.rect.x + 50 && a2.rect.y == ai.rect.y + 40);
    CHECK(a2.rect.w == ai.rect.w && a2.rect.h == ai.rect.h);
    CHECK(px(&h, ai.rect.x + 5, ai.rect.y + 5) == surf_px(&h, h.sh.wall, ai.rect.x + 5, ai.rect.y + 5));   /* vacated */
    CHECK(hostwm_verify_full(&h) == 0);
    CHECK(wm_cursor_shape(h.wm) == NTOS_CURSOR_ARROW);

    /* move window far off screen: title bar stays reachable */
    drag(&h, a2.rect.x + 60, a2.rect.y + 15, 5000, -3000);
    struct wm_win_info a3 = info(&h, a->id);
    CHECK(a3.rect.y >= 0 && a3.rect.x < SW - 40);
    CHECK(hostwm_verify_full(&h) == 0 && hostwm_guards_ok(&h));
    hostwm_shutdown(&h);
}

static void test_resize(void)
{
    struct hostwm h;
    hostwm_init(&h, SW, SH, &ntos_theme_light, 1);
    settle(&h);
    struct fakeapp *c = mk(&h, FA_PANEL, "Resizable", 200, 120, 300, 200, RZ);
    struct fakeapp *d = mk(&h, FA_PANEL, "Fixed", 600, 120, 250, 200, NTOS_WIN_DECORATED);
    struct wm_win_info ci = info(&h, c->id);
    /* cursor shapes on edges and corners */
    hostwm_mouse(&h, ci.rect.x + ci.rect.w - 2, ci.rect.y + ci.rect.h - 2); hostwm_step(&h);
    CHECK(wm_cursor_shape(h.wm) == WM_CURSOR_RESIZE_NWSE);
    hostwm_mouse(&h, ci.rect.x + 1, ci.rect.y + ci.rect.h / 2); hostwm_step(&h);
    CHECK(wm_cursor_shape(h.wm) == NTOS_CURSOR_RESIZE_H);
    hostwm_mouse(&h, ci.rect.x + ci.rect.w / 2, ci.rect.y + ci.rect.h - 1); hostwm_step(&h);
    CHECK(wm_cursor_shape(h.wm) == NTOS_CURSOR_RESIZE_V);
    hostwm_mouse(&h, ci.rect.x + ci.rect.w - 2, ci.rect.y + 1); hostwm_step(&h);
    CHECK(wm_cursor_shape(h.wm) == WM_CURSOR_RESIZE_NESW);
    hostwm_mouse(&h, ci.rect.x + 100, ci.rect.y + 100); hostwm_step(&h);
    CHECK(wm_cursor_shape(h.wm) == NTOS_CURSOR_ARROW);
    /* the hit zone extends over the shadow, 3 px outside */
    hostwm_mouse(&h, ci.rect.x + ci.rect.w + 2, ci.rect.y + ci.rect.h / 2); hostwm_step(&h);
    CHECK(wm_cursor_shape(h.wm) == NTOS_CURSOR_RESIZE_H);

    /* drag the bottom-right corner by (+60,+40) */
    drag(&h, ci.rect.x + ci.rect.w - 2, ci.rect.y + ci.rect.h - 2, ci.rect.x + ci.rect.w + 58, ci.rect.y + ci.rect.h + 38);
    struct wm_win_info c2 = info(&h, c->id);
    CHECK(c2.rect.w == ci.rect.w + 60 && c2.rect.h == ci.rect.h + 40 && c2.rect.x == ci.rect.x);
    struct ntos_surface s; wm_surface(h.wm, c->id, &s);
    CHECK(s.width == c2.rect.w - NTOS_WIN_CHROME_W && s.height == c2.rect.h - NTOS_WIN_CHROME_H);
    CHECK(c->nresizes >= 1 && (int)c->last_resize_w == s.width && (int)c->last_resize_h == s.height);
    CHECK(hostwm_verify_full(&h) == 0);
    /* top-left drag moves the origin */
    c2 = info(&h, c->id);
    drag(&h, c2.rect.x + 1, c2.rect.y + 1, c2.rect.x - 29, c2.rect.y - 19);
    struct wm_win_info c3 = info(&h, c->id);
    CHECK(c3.rect.x == c2.rect.x - 30 && c3.rect.y == c2.rect.y - 20 && c3.rect.w == c2.rect.w + 30 && c3.rect.h == c2.rect.h + 20);
    /* minimum size */
    drag(&h, c3.rect.x + c3.rect.w - 2, c3.rect.y + c3.rect.h - 2, c3.rect.x - 400, c3.rect.y - 400);
    struct wm_win_info c4 = info(&h, c->id);
    CHECK(c4.rect.w >= 100 && c4.rect.w <= 160 && c4.rect.h >= NTOS_TITLEBAR_H + 40 && c4.rect.h <= NTOS_TITLEBAR_H + 80);
    CHECK(hostwm_verify_full(&h) == 0);

    /* non-resizable: no edge cursor, no resize */
    struct wm_win_info di = info(&h, d->id);
    hostwm_mouse(&h, di.rect.x + di.rect.w - 2, di.rect.y + di.rect.h - 2); hostwm_step(&h);
    CHECK(wm_cursor_shape(h.wm) == NTOS_CURSOR_ARROW);
    drag(&h, di.rect.x + di.rect.w - 2, di.rect.y + di.rect.h - 2, di.rect.x + di.rect.w + 40, di.rect.y + di.rect.h + 40);
    struct wm_win_info d2 = info(&h, d->id);
    CHECK(d2.rect.w == di.rect.w && d2.rect.h == di.rect.h);
    CHECK(hostwm_verify_full(&h) == 0 && hostwm_guards_ok(&h));
    hostwm_shutdown(&h);
}

static void test_buttons_states(void)
{
    struct hostwm h;
    hostwm_init(&h, SW, SH, &ntos_theme_light, 1);
    settle(&h);
    struct fakeapp *a = mk(&h, FA_PANEL, "Alpha", 100, 80, 400, 300, RZ);
    struct fakeapp *b = mk(&h, FA_PANEL, "Beta", 400, 200, 400, 300, RZ);
    struct wm_win_info bi = info(&h, b->id);
    struct ntos_rect cb, mb, xb;
    ntos_ui_titlebar_buttons(&bi.rect, &cb, &mb, &xb);

    /* hover highlight on the close button repaints the title bar */
    uint32_t before = px(&h, cb.x + 3, cb.y + 3);
    hostwm_mouse(&h, cb.x + 10, cb.y + 10); hostwm_step(&h);
    CHECK(px(&h, cb.x + 3, cb.y + 3) != before);
    CHECK(hostwm_verify_full(&h) == 0);

    /* minimise Beta: focus moves to Alpha, Beta's area shows the desktop again */
    hostwm_click(&h, mb.x + 10, mb.y + 10); settle(&h);
    bi = info(&h, b->id);
    CHECK(bi.state & WM_WIN_MINIMIZED);
    CHECK(wm_focus_id(h.wm) == a->id);
    CHECK(px(&h, 780, 480) == surf_px(&h, h.sh.wall, 780, 480));
    CHECK(hostwm_verify_full(&h) == 0);

    /* restore it from the taskbar */
    int k = -1;
    for (int i = 0; i < h.sh.ntask; i++) if (h.sh.task[i].id == b->id) k = i;
    CHECK(k >= 0);
    if (k >= 0) {
        struct ntos_rect r = h.sh.task[k].r;
        hostwm_click(&h, r.x + r.w / 2, BAR_Y + r.y + r.h / 2); settle(&h);
        bi = info(&h, b->id);
        CHECK(!(bi.state & WM_WIN_MINIMIZED) && (bi.state & WM_WIN_FOCUSED) && wm_focus_id(h.wm) == b->id);
        /* click again while focused: minimise */
        hostwm_click(&h, r.x + r.w / 2, BAR_Y + r.y + r.h / 2); settle(&h);
        CHECK(info(&h, b->id).state & WM_WIN_MINIMIZED);
        hostwm_click(&h, r.x + r.w / 2, BAR_Y + r.y + r.h / 2); settle(&h);
        CHECK(!(info(&h, b->id).state & WM_WIN_MINIMIZED));
    }
    CHECK(hostwm_verify_full(&h) == 0);

    /* maximise via button: fills the work area (screen minus taskbar), restores exactly */
    bi = info(&h, b->id);
    ntos_ui_titlebar_buttons(&bi.rect, &cb, &mb, &xb);
    struct ntos_rect before_rect = bi.rect;
    hostwm_click(&h, xb.x + 10, xb.y + 10); settle(&h);
    struct wm_win_info m = info(&h, b->id);
    CHECK((m.state & WM_WIN_MAXIMIZED) && m.rect.x == 0 && m.rect.y == 0 && m.rect.w == SW && m.rect.h == BAR_Y);
    CHECK(b->nresizes >= 1 && (int)b->last_resize_w == SW - NTOS_WIN_CHROME_W);
    CHECK(hostwm_verify_full(&h) == 0);
    /* a maximised window cannot be dragged */
    drag(&h, 300, 15, 400, 90);
    CHECK(info(&h, b->id).rect.x == 0 && info(&h, b->id).rect.y == 0);
    ntos_ui_titlebar_buttons(&m.rect, &cb, &mb, &xb);
    hostwm_click(&h, xb.x + 10, xb.y + 10); settle(&h);
    m = info(&h, b->id);
    CHECK(!(m.state & WM_WIN_MAXIMIZED) && m.rect.x == before_rect.x && m.rect.y == before_rect.y &&
          m.rect.w == before_rect.w && m.rect.h == before_rect.h);
    CHECK(hostwm_verify_full(&h) == 0);

    /* double click on the title bar toggles maximise (fake clock) */
    hostwm_mouse(&h, m.rect.x + 80, m.rect.y + 15);
    h.now_ms += 1000;
    hostwm_button(&h, NTOS_BTN_LEFT, 1); hostwm_button(&h, NTOS_BTN_LEFT, 0);
    h.now_ms += 150;
    hostwm_button(&h, NTOS_BTN_LEFT, 1); hostwm_button(&h, NTOS_BTN_LEFT, 0);
    settle(&h);
    CHECK(info(&h, b->id).state & WM_WIN_MAXIMIZED);
    hostwm_mouse(&h, 80, 15);
    h.now_ms += 2000;
    hostwm_button(&h, NTOS_BTN_LEFT, 1); hostwm_button(&h, NTOS_BTN_LEFT, 0);
    h.now_ms += 900;                                        /* too slow: not a double click */
    hostwm_button(&h, NTOS_BTN_LEFT, 1); hostwm_button(&h, NTOS_BTN_LEFT, 0);
    settle(&h);
    CHECK(info(&h, b->id).state & WM_WIN_MAXIMIZED);

    /* close button: app is asked, decides, window goes away */
    m = info(&h, b->id);
    ntos_ui_titlebar_buttons(&m.rect, &cb, &mb, &xb);
    hostwm_click(&h, cb.x + 10, cb.y + 10); settle(&h);
    CHECK(b->ncloses == 1 && b->closed);
    CHECK(info(&h, b->id).id == 0);
    CHECK(wm_focus_id(h.wm) == a->id);
    CHECK(hostwm_verify_full(&h) == 0 && hostwm_guards_ok(&h));
    hostwm_shutdown(&h);
}

static void test_layers_keys(void)
{
    struct hostwm h;
    hostwm_init(&h, SW, SH, &ntos_theme_light, 1);
    settle(&h);
    struct fakeapp *toast = mk(&h, FA_PANEL, "Toast", 700, 560, 220, 100, NTOS_WIN_TOPMOST | NTOS_WIN_NOFOCUS);
    struct fakeapp *a = mk(&h, FA_TEXT, "Alpha", 600, 400, 400, 300, RZ);
    struct fakeapp *b = mk(&h, FA_TEXT, "Beta", 100, 100, 400, 300, RZ);
    CHECK(index_of(&h, toast->id) > index_of(&h, a->id) && index_of(&h, toast->id) > index_of(&h, b->id));
    CHECK(wm_focus_id(h.wm) == b->id && toast->nfocus_ev == 0);

    /* clicking a NOFOCUS window delivers the click but keeps focus; it stays on top of Alpha */
    hostwm_click(&h, 800, 600); settle(&h);
    CHECK(toast->ndown == 1 && wm_focus_id(h.wm) == b->id);
    struct wm_win_info ai = info(&h, a->id);
    hostwm_click(&h, ai.rect.x + 50, ai.rect.y + 15); settle(&h);
    CHECK(wm_focus_id(h.wm) == a->id);
    CHECK(index_of(&h, toast->id) > index_of(&h, a->id));
    CHECK(px(&h, 800, 600) == surf_px(&h, toast->id, 800 - 700, 600 - 560));
    /* pointer left the toast: it was told (-1,-1) */
    CHECK(toast->nleave >= 1);

    /* keyboard goes to the focused window only */
    hostwm_key(&h, 0x0B, 0, 0, 1); hostwm_key(&h, 0, 'h', 0, 1); hostwm_key(&h, 0, 'i', 0, 1);
    settle(&h);
    CHECK(a->len == 2 && memcmp(a->text, "hi", 2) == 0 && b->len == 0 && b->nkeys == 0);
    CHECK(hostwm_verify_full(&h) == 0);
    hostwm_key(&h, 0x2A, 0, 0, 1); settle(&h);
    CHECK(a->len == 1);

    /* click the desktop: nobody has focus, keys are dropped */
    hostwm_click(&h, 30, 30); settle(&h);
    CHECK(wm_focus_id(h.wm) == 0 && a->focused == 0);
    int k0 = a->nkeys;
    hostwm_key(&h, 0, 'x', 0, 1); settle(&h);
    CHECK(a->nkeys == k0);
    /* Alt+F4 closes the focused window (after clicking it) */
    ai = info(&h, a->id);
    hostwm_click(&h, ai.rect.x + 50, ai.rect.y + 15); settle(&h);
    hostwm_key(&h, 0x3D, 0, NTOS_MOD_ALT, 1); settle(&h);
    CHECK(a->ncloses == 1 && info(&h, a->id).id == 0);
    CHECK(wm_focus_id(h.wm) == b->id);
    /* wheel goes to the window under the pointer */
    hostwm_mouse(&h, 200, 200); hostwm_wheel(&h, 1); settle(&h);
    CHECK(hostwm_verify_full(&h) == 0 && hostwm_guards_ok(&h));
    hostwm_shutdown(&h);
}

static void test_cursor_save_under(void)
{
    struct hostwm h;
    hostwm_init(&h, SW, SH, &ntos_theme_light, 1);
    settle(&h);
    mk(&h, FA_PANEL, "A", 100, 100, 500, 300, RZ);
    mk(&h, FA_TEXT, "B", 300, 200, 500, 300, RZ);
    hostwm_mouse(&h, 400, 300); settle(&h);
    uint32_t *snap = malloc((size_t)SW * SH * 4);
    for (int y = 0; y < SH; y++) memcpy(snap + (size_t)y * SW, h.screen.pixels + (size_t)y * h.screen.stride, SW * 4);
    for (int i = 0; i < 400; i++) {
        hostwm_mouse(&h, (int)(rnd() % SW), (int)(rnd() % SH));
        if (i % 3 == 0) hostwm_step(&h);
    }
    hostwm_mouse(&h, 400, 300); settle(&h);
    long long diff = 0;
    for (int y = 0; y < SH; y++)
        for (int x = 0; x < SW; x++)
            if (snap[(size_t)y * SW + x] != px(&h, x, y)) diff++;
    CHECK(diff == 0);                                           /* cursor left no residue anywhere */
    /* a mouse-only frame presents just the old and new cursor rectangles */
    int calls = h.present_calls; long long pxs = h.present_px;
    hostwm_mouse(&h, 420, 310);
    int n = hostwm_step(&h);
    CHECK(n == 2 && h.present_calls == calls + 1 && h.present_px - pxs < 2 * 20 * 20);
    CHECK(hostwm_verify_full(&h) == 0);
    free(snap);
    hostwm_shutdown(&h);
}

static void test_shell(void)
{
    struct hostwm h;
    hostwm_init(&h, SW, SH, &ntos_theme_light, 1);
    settle(&h);
    struct ntos_screen_info si;
    wm_screen_info(h.wm, &si);
    CHECK(si.width == SW && si.height == SH && si.work_h == BAR_Y);
    struct fakeapp *a = mk(&h, FA_PANEL, "Alpha", 100, 80, 400, 300, RZ);
    /* translucent taskbar: screen pixel is a blend, not the raw (non-opaque) surface pixel */
    CHECK((surf_px(&h, h.sh.bar, 600, 10) >> 24) != 255 && (px(&h, 600, BAR_Y + 10) >> 24) == 255);
    CHECK(h.sh.ntask == 1 && h.sh.task[0].id == a->id);

    /* start menu: open, pick Text Editor */
    int sx = NTOS_SPACE_M + NTOS_START_BTN_W / 2, sy = BAR_Y + NTOS_TASKBAR_H / 2;
    hostwm_click(&h, sx, sy); settle(&h);
    CHECK(h.sh.menu != 0);
    struct wm_win_info mi = info(&h, h.sh.menu);
    CHECK(mi.id && index_of(&h, h.sh.menu) > index_of(&h, a->id));
    CHECK(hostwm_verify_full(&h) == 0);
    hostwm_click(&h, sx, sy); settle(&h);                       /* start button again: closes */
    CHECK(h.sh.menu == 0);
    hostwm_click(&h, sx, sy); settle(&h);
    mi = info(&h, h.sh.menu);
    int item_y = mi.rect.y + 18 + NTOS_MENU_PAD + 2 * NTOS_MENU_ITEM_H + 12;      /* third entry: Text Editor (Browser is first) */
    hostwm_click(&h, mi.rect.x + 18 + 80, item_y); settle(&h);
    CHECK(h.sh.menu == 0 && h.launched == 1 && !strcmp(h.last_launch, "editor"));
    CHECK(h.nreal == 1 && wm_focus_id(h.wm) == h.real[0]->win);
    CHECK(h.sh.ntask == 2);

    /* Esc closes the menu; clicking elsewhere closes it too */
    hostwm_click(&h, sx, sy); settle(&h);
    CHECK(h.sh.menu != 0);
    hostwm_key(&h, 0x29, 0, 0, 1); settle(&h);
    CHECK(h.sh.menu == 0);
    hostwm_click(&h, sx, sy); settle(&h);
    CHECK(h.sh.menu != 0);
    hostwm_click(&h, 900, 100); settle(&h);                     /* desktop */
    CHECK(h.sh.menu == 0);

    /* About via the menu; its close button destroys it */
    hostwm_click(&h, sx, sy); settle(&h);
    mi = info(&h, h.sh.menu);
    item_y = mi.rect.y + 18 + NTOS_MENU_PAD + (shell_app_count - 2) * NTOS_MENU_ITEM_H + 12;               /* About: second to last */
    hostwm_click(&h, mi.rect.x + 18 + 80, item_y); settle(&h);
    CHECK(h.sh.menu == 0 && h.sh.about != 0);
    struct wm_win_info ab = info(&h, h.sh.about);
    CHECK(!strcmp(ab.title, "About NTOS") && (ab.state & WM_WIN_FOCUSED));
    CHECK(hostwm_verify_full(&h) == 0);
    hostwm_click(&h, ab.rect.x + ab.rect.w - 60, ab.rect.y + ab.rect.h - 40); settle(&h);
    CHECK(h.sh.about == 0);
    /* opening About twice reuses the window */
    shell_show_about(&h.sh); settle(&h);
    int ab1 = h.sh.about;
    shell_show_about(&h.sh); settle(&h);
    CHECK(h.sh.about == ab1);

    /* Shut Down...: the sheet opens; Esc and Cancel dismiss it and nothing is called */
    hostwm_click(&h, sx, sy); settle(&h);
    mi = info(&h, h.sh.menu);
    item_y = mi.rect.y + 18 + NTOS_MENU_PAD + (shell_app_count - 1) * NTOS_MENU_ITEM_H + 10 + 12;
    hostwm_click(&h, mi.rect.x + 18 + 80, item_y); settle(&h);
    CHECK(h.sh.menu == 0 && h.sh.power_win != 0);
    struct wm_win_info pw = info(&h, h.sh.power_win);
    CHECK(!strcmp(pw.title, "Shut down NTOS") && (pw.state & WM_WIN_FOCUSED));
    CHECK(hostwm_verify_full(&h) == 0);
    hostwm_key(&h, 0x29, 0, 0, 1); settle(&h);
    CHECK(h.sh.power_win == 0 && h.power_calls == 0);
    shell_show_power(&h.sh); settle(&h);
    pw = info(&h, h.sh.power_win);
    struct ntos_rect pc = ntos_ui_window_client(&pw.rect);
    int by = pc.y + 214 - NTOS_SPACE_L - NTOS_CTRL_H / 2, cx_cancel = pc.x + 460 - NTOS_SPACE_L - 48,
        cx_shut = pc.x + 460 - NTOS_SPACE_L - 96 - NTOS_SPACE_S - 104 - NTOS_SPACE_S - 116 / 2;
    hostwm_click(&h, cx_cancel, by); settle(&h);
    CHECK(h.sh.power_win == 0 && h.power_calls == 0);
    /* Enter on the default button (Shut down) with the keyboard; Tab moves the selection */
    shell_show_power(&h.sh); settle(&h);
    for (int i = 0; i < 4; i++) hostwm_key(&h, 0x2B, 0, 0, 1);                                                        /* wraps back to Shut down */
    settle(&h);
    CHECK(h.sh.power_sel == 0);
    hostwm_key(&h, 0x50, 0, 0, 1); settle(&h);                                                                        /* Left wraps to Lock (left edge) */
    CHECK(h.sh.power_sel == 3);
    hostwm_key(&h, 0x50, 0, 0, 1); settle(&h);                                                                        /* then Cancel */
    CHECK(h.sh.power_sel == 2);
    hostwm_key(&h, 0x28, 0, 0, 1); settle(&h);
    CHECK(h.sh.power_win == 0 && h.power_calls == 0);
    /* Shut down: the open editor is asked to close, then the power hook runs once with OFF */
    CHECK(h.nreal == 1);
    shell_show_power(&h.sh); settle(&h);
    CHECK(hostwm_verify_full(&h) == 0);
    pw = info(&h, h.sh.power_win);
    pc = ntos_ui_window_client(&pw.rect);
    cx_shut = pc.x + 460 - NTOS_SPACE_L - 96 - NTOS_SPACE_S - 104 - NTOS_SPACE_S - 116 / 2;
    by = pc.y + 214 - NTOS_SPACE_L - NTOS_CTRL_H / 2;
    hostwm_click(&h, cx_shut, by);
    for (int i = 0; i < 6 && !h.power_calls; i++) settle(&h);
    CHECK(h.nreal == 0 && h.power_calls == 1 && h.last_power == NTOS_POWER_OFF);
    CHECK(hostwm_verify_full(&h) == 0);
    for (int i = 0; i < 4; i++) settle(&h);
    CHECK(h.power_calls == 1);                                                          /* not called again */
    /* the machine stayed up (hook returned >= 0 in the test): a second request is ignored until the sheet is closed */
    shell_power(&h.sh, NTOS_POWER_RESTART); settle(&h);
    CHECK(h.power_calls == 1);
    shell_shutdown(&h.sh);
    hostwm_shutdown(&h);

    /* Restart with an app that ignores the close request: the 3 s timeout, then the hook, which fails here */
    hostwm_init(&h, SW, SH, &ntos_theme_light, 1);
    h.power_result = -5;
    struct app *ed = hostwm_launch_app(&h, "editor", NULL);                          /* unsaved text: it asks instead of closing */
    settle(&h);
    hostwm_type(&h, "unsaved"); settle(&h);
    CHECK(ed != NULL);
    shell_show_power(&h.sh); settle(&h);
    pw = info(&h, h.sh.power_win);
    pc = ntos_ui_window_client(&pw.rect);
    hostwm_click(&h, pc.x + 460 - NTOS_SPACE_L - 96 - NTOS_SPACE_S - 104 / 2, pc.y + 214 - NTOS_SPACE_L - NTOS_CTRL_H / 2); settle(&h);
    CHECK(h.nreal == 1 && h.power_calls == 0 && h.sh.power_action == 1 + NTOS_POWER_RESTART);       /* waiting */
    CHECK(hostwm_verify_full(&h) == 0);
    for (int i = 0; i < 6 && !h.power_calls; i++) settle(&h);
    CHECK(h.power_calls == 1 && h.last_power == NTOS_POWER_RESTART && h.sh.power_error == 1 && h.sh.power_action == 0);
    CHECK(hostwm_verify_full(&h) == 0);
    pw = info(&h, h.sh.power_win);
    pc = ntos_ui_window_client(&pw.rect);
    hostwm_click(&h, pc.x + 460 - NTOS_SPACE_L - 48, pc.y + 214 - NTOS_SPACE_L - NTOS_CTRL_H / 2); settle(&h);  /* Close */
    CHECK(h.sh.power_win == 0 && h.sh.power_error == 0);
    hostwm_shutdown(&h);
    hostwm_init(&h, SW, SH, &ntos_theme_light, 1);
    settle(&h);
    /* clock */
    h.clock.min = 43; settle(&h);
    CHECK(h.sh.drawn_time.min == 43);

    /* theme switch repaints everything consistently */
    uint32_t light_px = px(&h, 900, 100);
    hostwm_set_theme(&h, &ntos_theme_dark); settle(&h);
    CHECK(px(&h, 900, 100) != light_px);
    CHECK(hostwm_verify_full(&h) == 0);
    hostwm_set_theme(&h, &ntos_theme_light); settle(&h);
    CHECK(px(&h, 900, 100) == light_px);
    CHECK(hostwm_guards_ok(&h));
    hostwm_shutdown(&h);
}

/* ------------------------------------------------------------------ randomised fuzz */
static void fuzz(uint32_t seed, int steps)
{
    struct hostwm h;
    rng = seed;
    hostwm_init(&h, SW, SH, rnd() & 1 ? &ntos_theme_dark : &ntos_theme_light, 1);
    settle(&h);
    int bad_verify = 0, verifies = 0;
    for (int i = 0; i < steps; i++) {
        switch (rnd() % 24) {
        case 0: case 1: case 2: case 3: case 4: case 5:
            hostwm_mouse(&h, (int)(rnd() % (SW + 40)) - 20, (int)(rnd() % (SH + 40)) - 20); break;
        case 6: case 7: hostwm_button(&h, 1 + (int)(rnd() % 3), 1); break;
        case 8: case 9: case 10: hostwm_button(&h, 1 + (int)(rnd() % 3), 0); break;
        case 11: hostwm_wheel(&h, (int)(rnd() % 3) - 1); break;
        case 12: hostwm_key(&h, rnd() % 0x80, (rnd() & 1) ? 32 + rnd() % 90 : 0, (uint16_t)(rnd() % 16), (int)(rnd() & 1)); break;
        case 13: {                                                  /* create */
            uint32_t flags[] = { RZ, NTOS_WIN_DECORATED, 0, NTOS_WIN_TOPMOST | NTOS_WIN_NOFOCUS, NTOS_WIN_TRANSPARENT | NTOS_WIN_TOPMOST,
                                 RZ | NTOS_WIN_TRANSPARENT, NTOS_WIN_NOFOCUS };
            int x = (rnd() & 3) ? (int)(rnd() % SW) - 100 : NTOS_WIN_POS_AUTO, y = (rnd() & 3) ? (int)(rnd() % SH) - 100 : NTOS_WIN_POS_AUTO;
            hostwm_app(&h, (int)(rnd() % 3), "Fuzz window with a long title to exercise truncation", x, y,
                       1 + (int)(rnd() % 700), 1 + (int)(rnd() % 500), flags[rnd() % 7]);
            break;
        }
        case 14: if (h.napps) { struct fakeapp *a = &h.apps[rnd() % h.napps]; if (!a->closed) { h.cl.destroy(h.cl.ctx, a->id); a->closed = 1; } } break;
        case 15: if (h.napps) {
            struct fakeapp *a = &h.apps[rnd() % h.napps];
            if (!a->closed) {
                int prop = 1 + (int)(rnd() % 6);
                uint64_t v = 0;
                if (prop == NTOS_WINP_POS) v = (uint64_t)(uint32_t)((int)(rnd() % 3000) - 1000) | (uint64_t)(uint32_t)((int)(rnd() % 2000) - 700) << 32;
                else if (prop == NTOS_WINP_SIZE) v = (uint64_t)(rnd() % 900) | (uint64_t)(rnd() % 700) << 32;
                else if (prop == NTOS_WINP_FLAGS) v = (rnd() & 1 ? NTOS_WIN_DECORATED : 0) | (rnd() & 1 ? NTOS_WIN_RESIZABLE : 0) | (rnd() & 1 ? NTOS_WIN_TRANSPARENT : 0);
                else if (prop == NTOS_WINP_VISIBLE) v = rnd() & 1;
                else if (prop == NTOS_WINP_CURSOR) v = rnd() % 8;
                else v = (uint64_t)(uintptr_t)"New title";
                h.cl.set(h.cl.ctx, a->id, prop, v);
                fakeapp_draw(a);
            }
        } break;
        case 16: if (h.napps) {                                     /* wild present rects */
            struct fakeapp *a = &h.apps[rnd() % h.napps];
            struct ntos_rect r[3] = { { (int)(rnd() % 900) - 300, (int)(rnd() % 700) - 300, (int)(rnd() % 1200) - 100, (int)(rnd() % 900) - 100 },
                                      { 0, 0, 1 << 20, 1 << 20 }, { -50, -50, 20, 20 } };
            if (!a->closed) h.cl.present(h.cl.ctx, a->id, r, 1 + (int)(rnd() % 3));
        } break;
        case 17: if (h.napps) { struct fakeapp *a = &h.apps[rnd() % h.napps]; if (!a->closed) wm_activate(h.wm, a->id); } break;
        case 18: if (h.napps) { struct fakeapp *a = &h.apps[rnd() % h.napps]; if (!a->closed) wm_minimize(h.wm, a->id); } break;
        case 19: if (h.sh.bar) shell_toggle_menu(&h.sh); break;
        case 20: if (h.sh.bar && (rnd() % 4 == 0)) shell_show_about(&h.sh); break;
        case 21: if (rnd() % 8 == 0) hostwm_set_theme(&h, rnd() & 1 ? &ntos_theme_dark : &ntos_theme_light); break;
        case 22: h.clock.min = (int)(rnd() % 60); break;
        default: hostwm_step(&h); break;
        }
        if (i % 17 == 0) hostwm_step(&h);
        if (i % 200 == 199) {
            verifies++;
            if (hostwm_verify_full(&h)) bad_verify++;
            if (!hostwm_guards_ok(&h)) { CHECK(0); break; }
        }
    }
    CHECK(bad_verify == 0);
    if (bad_verify) printf("  fuzz seed %u: %d of %d verifications differ\n", seed, bad_verify, verifies);
    CHECK(hostwm_guards_ok(&h));
    hostwm_shutdown(&h);
    CHECK(1);
}

/* ------------------------------------------------------------------ benchmark */
static void fill_scene(struct hostwm *h)
{
    mk(h, FA_PANEL, "Files", 60, 60, 640, 420, RZ);
    mk(h, FA_TEXT, "Terminal", 180, 130, 600, 380, RZ);
    mk(h, FA_ANIM, "Player", 420, 90, 520, 400, RZ);
    mk(h, FA_PANEL, "Settings", 120, 220, 560, 360, RZ);
    mk(h, FA_TEXT, "Notes", 300, 260, 640, 400, RZ);
}

static double bench_avg(const char *what, int iters, void (*frame)(struct hostwm *, int), struct hostwm *h, double *maxv)
{
    double sum = 0, mx = 0;
    long long px0 = h->present_px;
    for (int i = 0; i < iters; i++) {
        double t0 = host_time_us();
        frame(h, i);
        double dt = host_time_us() - t0;
        sum += dt; if (dt > mx) mx = dt;
    }
    printf("  %-50s avg %7.3f ms  max %7.3f ms  %8lld px/frame\n", what, sum / iters / 1000, mx / 1000,
           (h->present_px - px0) / iters);
    if (maxv) *maxv = mx;
    return sum / iters / 1000;
}

static void f_full(struct hostwm *h, int i) { (void)i; wm_damage_all(h->wm); wm_tick(h->wm); }
static void f_mouse(struct hostwm *h, int i) { hostwm_mouse(h, 500 + (i * 7) % 300, 300 + (i * 5) % 200); wm_tick(h->wm); }
static int g_drag_x0, g_drag_y0;
static void f_drag(struct hostwm *h, int i)
{
    int dx = (i % 2 ? -1 : 1) * (i % 40) * 3;
    hostwm_mouse(h, g_drag_x0 + dx, g_drag_y0 + (i % 30));
    wm_tick(h->wm);
}
static void f_present(struct hostwm *h, int i)
{
    (void)i;
    for (int k = 0; k < h->napps; k++) if (h->apps[k].kind == FA_ANIM && !h->apps[k].closed) {
        struct ntos_event e;
        while (wm_next_event(h->wm, h->apps[k].id, &e)) {}
        struct ntos_surface s; wm_surface(h->wm, h->apps[k].id, &s);
        struct fakeapp *a = &h->apps[k];
        struct ntos_rect old = ntos_rect_make(a->bx - 10, a->by - 10, 48, 52);
        a->bx += a->vx; a->by += a->vy;
        if (a->bx < 0 || a->bx > s.width - 28) { a->vx = -a->vx; a->bx += 2 * a->vx; }
        if (a->by < 0 || a->by > s.height - 28) { a->vy = -a->vy; a->by += 2 * a->vy; }
        struct ntos_rect nw = ntos_rect_make(a->bx - 10, a->by - 10, 48, 52), d[2] = { old, nw };
        wm_present(h->wm, a->id, d, 2);
    }
    wm_tick(h->wm);
}
static void f_resize(struct hostwm *h, int i)
{
    hostwm_mouse(h, g_drag_x0 + (i % 60), g_drag_y0 + (i % 40));
    wm_tick(h->wm);
}

int test_wm_bench(void)
{
    struct hostwm h;
    hostwm_init(&h, SW, SH, &ntos_theme_light, 1);
    settle(&h);
    fill_scene(&h);
    settle(&h);
    printf("window manager timings, 1024x768, shell + 5 windows (host build, -O2):\n");
    double mx, worst_drag = 0;
    bench_avg("full-screen composite (damage all)", 60, f_full, &h, &mx);
    bench_avg("mouse move frame (cursor only)", 2000, f_mouse, &h, &mx);
    /* drag the front window (Notes, 640x400) by its title bar */
    struct wm_win_info top = info(&h, h.apps[4].id);
    g_drag_x0 = top.rect.x + 200; g_drag_y0 = top.rect.y + 15;
    hostwm_mouse(&h, g_drag_x0, g_drag_y0); wm_tick(h.wm);
    hostwm_button(&h, NTOS_BTN_LEFT, 1);
    bench_avg("window drag frame (640x400 window moving)", 400, f_drag, &h, &mx);
    worst_drag = mx;
    hostwm_button(&h, NTOS_BTN_LEFT, 0); settle(&h);
    /* drag the big back window (Files 640x420) which is mostly covered */
    struct wm_win_info back = info(&h, h.apps[0].id);
    g_drag_x0 = back.rect.x + 30; g_drag_y0 = back.rect.y + 15;
    hostwm_mouse(&h, g_drag_x0, g_drag_y0); wm_tick(h.wm);
    hostwm_button(&h, NTOS_BTN_LEFT, 1);
    bench_avg("window drag frame (back window, raises on press)", 400, f_drag, &h, &mx);
    if (mx > worst_drag) worst_drag = mx;
    hostwm_button(&h, NTOS_BTN_LEFT, 0); settle(&h);
    /* resize drag */
    struct wm_win_info rz = info(&h, h.apps[4].id);
    g_drag_x0 = rz.rect.x + rz.rect.w - 2; g_drag_y0 = rz.rect.y + rz.rect.h - 2; (void)0;
    hostwm_mouse(&h, g_drag_x0, g_drag_y0); wm_tick(h.wm);
    hostwm_button(&h, NTOS_BTN_LEFT, 1);
    bench_avg("window resize frame (corner drag, realloc)", 200, f_resize, &h, &mx);
    hostwm_button(&h, NTOS_BTN_LEFT, 0); settle(&h);
    bench_avg("client present frame (animating window)", 1000, f_present, &h, &mx);
    printf("  worst drag frame: %.3f ms (target < 8 ms)\n", worst_drag / 1000);
    int ok = worst_drag / 1000 < 8.0;
    hostwm_shutdown(&h);
    return ok ? 0 : 1;
}

int test_wm_run(void)
{
    test_basic_focus_drag();
    test_resize();
    test_buttons_states();
    test_layers_keys();
    test_cursor_save_under();
    test_shell();
    for (uint32_t seed = 1; seed <= 6; seed++) fuzz(seed * 2654435761u + 12345u, 4000);
    printf("wm: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
