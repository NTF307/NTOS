/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS window manager + compositor core. Portable and freestanding: no floats, no
 * libc beyond <string.h>, no allocation of its own (memory comes from struct wm_backend).
 * The kernel wraps the window calls behind SYS_WIN_*; the embedder drives wm_input()/wm_tick().
 *
 * THREADING: there is NO locking in here. Every call (window API, input, tick) must be
 * made under one lock owned by the embedder.
 *
 * Geometry. A window's x,y,w,h is its OUTER rectangle (the thing you drag). Decorated windows
 * have a 1 px border and a title bar around the client area (NTOS_WIN_CHROME_W/H extra);
 * undecorated windows are all client. struct ntos_win_desc.width/height and the surface are
 * always the CLIENT size. NTOS_WINP_POS sets the outer top-left.
 *
 * Mouse events are delivered to the window under the pointer (or the window that captured
 * the pointer by a button press) with x,y relative to the CLIENT area. There is no leave
 * event in gfx.h: when the pointer leaves a window it gets one NTOS_EV_MOUSE_MOVE with
 * x = y = -1 (outside the client area).  Alt+F4 sends NTOS_EV_CLOSE to the focused window.
 */
#ifndef NTOS_GUI_WM_H
#define NTOS_GUI_WM_H

#include <ntos/gfx.h>
#include "../theme.h"

#define WM_MAX_WINDOWS 64
#define WM_EVENT_QUEUE 256

/* ---- what the embedder provides ---- */
struct wm_backend {
    void *ctx;
    /* window pixel buffers; must return zeroed (transparent) memory, stride >= width */
    int       (*alloc_surface)(void *ctx, int w, int h, struct ntos_surface *out);   /* 0 = ok */
    void      (*free_surface)(void *ctx, struct ntos_surface *s);
    /* small objects (window records, the wm itself) */
    void     *(*alloc)(void *ctx, size_t n);
    void      (*free)(void *ctx, void *p);
    /* screen back buffer regions that changed; the embedder copies them to the display */
    void      (*present)(void *ctx, const struct ntos_rect *rects, int n);
    uint64_t  (*now_ms)(void *ctx);
    /* optional: an event was queued for window `id` (wake a blocked wm_next_event caller) */
    void      (*event_posted)(void *ctx, int id);
    /* optional: the double-click time the user chose (Settings > Mouse); NULL = 400 ms */
    int       (*dblclick_ms)(void *ctx);
};

struct wm;

/* ---- embedder side ---- */
struct wm *wm_init(const struct wm_backend *be, struct ntos_surface *screen);   /* NULL on failure */
void wm_shutdown(struct wm *wm);                    /* destroys all windows, frees the wm */
void wm_set_theme(struct wm *wm, const struct ntos_theme *th);   /* redraws everything */
void wm_set_work_area(struct wm *wm, const struct ntos_rect *r); /* maximise target (screen minus taskbar) */
/* The screen surface was replaced by one of another size (live mode change): desktop windows are resized to it
 * (NTOS_EV_RESIZE), maximised windows to the work area (the full screen until the shell sets a new one), the rest
 * kept reachable; everything is redrawn. */
void wm_screen_changed(struct wm *wm);

#define WM_RAW_MOUSE_ABS 1     /* x,y absolute screen position */
#define WM_RAW_MOUSE_REL 2     /* x,y deltas */
#define WM_RAW_KEY       3
struct wm_raw {
    uint32_t kind;
    int32_t  x, y;
    uint8_t  buttons;          /* mouse: bit0 left, bit1 right, bit2 middle (current state) */
    int8_t   wheel;            /* mouse: +up / -down */
    uint8_t  down;             /* key: 1 press, 0 release */
    uint8_t  pad;
    uint32_t key;              /* HID usage (page 7) */
    uint32_t codepoint;        /* Unicode or 0 */
    uint16_t mods;             /* NTOS_MOD_* */
};
void wm_input(struct wm *wm, const struct wm_raw *in);

/* Composite everything that is damaged (and move the cursor), then call backend present().
 * Returns the number of rects presented (0 = nothing to do). */
int  wm_tick(struct wm *wm);
bool wm_needs_tick(const struct wm *wm);
void wm_damage_all(struct wm *wm);
void wm_cursor_pos(const struct wm *wm, int *x, int *y);

/* ---- client side: mirrors gfx.h / SYS_WIN_*; return -NTOS_Exxx on failure ---- */
int  wm_create(struct wm *wm, const struct ntos_win_desc *desc);       /* -> id > 0 */
void wm_destroy(struct wm *wm, int id);
int  wm_surface(struct wm *wm, int id, struct ntos_surface *out);
int  wm_present(struct wm *wm, int id, const struct ntos_rect *dirty, int n);   /* client coords; n=0: all */
int  wm_next_event(struct wm *wm, int id, struct ntos_event *ev);      /* 1 = event, 0 = none (non-blocking) */
int  wm_set(struct wm *wm, int id, int prop, uint64_t value);
void wm_screen_info(const struct wm *wm, struct ntos_screen_info *out);

/* ---- privileged (shell) calls ---- */
#define WM_WIN_MINIMIZED 0x1
#define WM_WIN_MAXIMIZED 0x2
#define WM_WIN_FOCUSED   0x4
#define WM_WIN_TASKBAR   0x8      /* normal decorated window that belongs on a taskbar */
struct wm_win_info {
    int32_t  id;
    uint32_t flags;               /* NTOS_WIN_* */
    uint32_t state;               /* WM_WIN_* */
    struct ntos_rect rect;        /* outer */
    char     title[48];
};
int  wm_post_desktop(struct wm *wm, const struct ntos_event *ev);         /* queue an event for the desktop shell window; -ENOENT if none */
int  wm_list(const struct wm *wm, struct wm_win_info *out, int max);   /* bottom -> top; returns count */
void wm_activate(struct wm *wm, int id);        /* restore if minimised, raise, focus */
void wm_minimize(struct wm *wm, int id);
void wm_request_close(struct wm *wm, int id);   /* sends NTOS_EV_CLOSE */

/* ---- introspection (tests) ---- */
int  wm_focus_id(const struct wm *wm);          /* 0 = none */
int  wm_window_info(const struct wm *wm, int id, struct wm_win_info *out);   /* 0 ok, -NTOS_ENOENT */
int  wm_cursor_shape(const struct wm *wm);      /* enum ntos_cursor or WM_CURSOR_* */
#define WM_CURSOR_RESIZE_NWSE 6
#define WM_CURSOR_RESIZE_NESW 7
int  wm_pending_damage(const struct wm *wm);
/* The theme of the whole system (NTOS_THEME_CODE: light/dark, accent, wallpaper style): sets the chrome theme
 * and posts NTOS_EV_REDRAW to every window. Clients read it back (ntos_wm_client.get_theme) when repainting.
 * wm_set_dark changes only light/dark. */
void wm_set_theme_code(struct wm *wm, uint32_t code);
uint32_t wm_theme_code(const struct wm *wm);
void wm_set_dark(struct wm *wm, int dark);
int  wm_is_dark(const struct wm *wm);

#endif
