/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS graphics + window protocol. FROZEN interface.
 *
 * Model: the compositor runs inside the kernel (like KolibriOS, for size).
 * Each window owns a shared pixel surface mapped into the app's address space;
 * the app draws into it (via the gui/ toolkit or directly) and calls
 * SYS_WIN_PRESENT with dirty rects. The compositor draws decorations
 * (title bar, borders, shadows) itself, so surfaces hold client area only.
 *
 * Canonical pixel format everywhere above the display driver:
 *   32-bit ARGB8888, little-endian uint32: 0xAARRGGBB.
 *   Alpha is straight (not premultiplied) in toolkit APIs; surfaces presented
 *   to the compositor are opaque unless NTOS_WIN_TRANSPARENT is set.
 */
#ifndef NTOS_GFX_H
#define NTOS_GFX_H

#include <ntos/types.h>

typedef uint32_t ntos_color;   /* 0xAARRGGBB */

struct ntos_rect {
    int32_t x, y;
    int32_t w, h;
};

struct ntos_surface {
    uint32_t   *pixels;    /* ARGB8888 */
    int32_t     width;
    int32_t     height;
    int32_t     stride;    /* in pixels, >= width */
    int32_t     reserved;
};

/* window flags */
#define NTOS_WIN_DECORATED   0x1   /* compositor draws title bar + border */
#define NTOS_WIN_RESIZABLE   0x2
#define NTOS_WIN_TRANSPARENT 0x4   /* use surface alpha */
#define NTOS_WIN_TOPMOST     0x8   /* panels, menus, notifications */
#define NTOS_WIN_NOFOCUS     0x10
#define NTOS_WIN_DESKTOP     0x20  /* the desktop/wallpaper layer */
#define NTOS_WIN_LOCK        0x40  /* lock screen (desktop process only, one at a time): above every window, gets
                                      every key and click, keeps the focus, Alt+F4 does not close it */

struct ntos_win_desc {
    const char *title;
    int32_t     x, y;        /* NTOS_WIN_POS_AUTO to let the compositor place it */
    int32_t     width, height;  /* client area */
    uint32_t    flags;
    uint32_t    reserved;
};
#define NTOS_WIN_POS_AUTO  (-0x7FFFFFFF)

/* SYS_WIN_SET properties */
enum {
    NTOS_WINP_TITLE = 1,   /* value = (uint64)(const char *) */
    NTOS_WINP_POS,         /* value = (uint64)(x & 0xFFFFFFFF) | (uint64)y << 32 */
    NTOS_WINP_SIZE,        /* value = w | h << 32; surface is re-mapped, re-query it */
    NTOS_WINP_FLAGS,
    NTOS_WINP_VISIBLE,
    NTOS_WINP_CURSOR,      /* enum ntos_cursor */
    NTOS_WINP_THEME,       /* win = 0 (global): theme code (NTOS_THEME_CODE: dark, accent, wallpaper); redraws all */
    NTOS_WINP_ICON,        /* taskbar icon id 1..255 (gui/icons.h enum ntos_icon), 0 = none */
};

/* NTOS_WINP_THEME value / ntos_screen_info.theme: bit 0 = dark, bits 8-15 = accent colour (0 = brand red,
 * gui/theme.h NTOS_ACCENT_*), bits 16-23 = desktop wallpaper style (0 = default; gui/shell). */
#define NTOS_THEME_CODE(dark, accent, wall) ((uint32_t)((dark) ? 1 : 0) | ((uint32_t)(accent) & 0xFF) << 8 | ((uint32_t)(wall) & 0xFF) << 16)
#define NTOS_THEME_IS_DARK(c)  ((c) & 1u)
#define NTOS_THEME_ACCENT(c)   (((c) >> 8) & 0xFFu)
#define NTOS_THEME_WALL(c)     (((c) >> 16) & 0xFFu)
#define NTOS_THEME_MASK        0x00FFFF01u

enum ntos_cursor { NTOS_CURSOR_ARROW, NTOS_CURSOR_IBEAM, NTOS_CURSOR_HAND,
                   NTOS_CURSOR_WAIT, NTOS_CURSOR_RESIZE_H, NTOS_CURSOR_RESIZE_V };

/* events */
enum ntos_event_type {
    NTOS_EV_NONE = 0,
    NTOS_EV_KEY_DOWN,      /* key, mods, codepoint (0 if non-printing) */
    NTOS_EV_KEY_UP,
    NTOS_EV_MOUSE_MOVE,    /* x, y relative to client area */
    NTOS_EV_MOUSE_DOWN,    /* button */
    NTOS_EV_MOUSE_UP,
    NTOS_EV_MOUSE_WHEEL,   /* wheel: +up / -down */
    NTOS_EV_RESIZE,        /* x=width y=height: re-query surface, redraw */
    NTOS_EV_CLOSE,         /* user clicked close */
    NTOS_EV_FOCUS,         /* button = 1 gained, 0 lost */
    NTOS_EV_REDRAW,        /* compositor lost contents, present everything */
    NTOS_EV_TIMER,
    NTOS_EV_MEDIA,         /* desktop shell only: a removable medium came or went. button = NTOS_MEDIA_INSERTED / _REMOVED / _EJECTED,
                              key = media id (SYS_MEDIA_LIST; the entry of a removed medium stays listed with NTOS_MEDIA_GONE for ~30 s). window = -1.
                              An entry with NTOS_MEDIA_BOOT: REMOVED/EJECTED = "NTOS disk removed, saves are waiting"
                              (SYS_PERSIST_STATUS.pending), INSERTED = "NTOS disk is back" (a new entry id), EJECT_FAILED = its eject was
                              cancelled or gave up (key = the NTOS disk's entry id, BUSY cleared, /disk still mounted) */
    NTOS_EV_VISIBLE,       /* button = 1 shown again (restored / unhidden), 0 minimised or hidden: apps that animate pause while 0 */
};

#define NTOS_MOD_SHIFT 0x1
#define NTOS_MOD_CTRL  0x2
#define NTOS_MOD_ALT   0x4
#define NTOS_MOD_SUPER 0x8

#define NTOS_BTN_LEFT   1
#define NTOS_BTN_RIGHT  2
#define NTOS_BTN_MIDDLE 3
#define NTOS_BTN_BACK   4      /* side buttons ("browser back / forward") */
#define NTOS_BTN_FORWARD 5

/* Media keys arrive as ordinary key events (ntos_event.key). Volume uses the keyboard-page usages; the transport
 * keys (from the USB consumer page, PS/2 E0 codes) use otherwise-unused codes of the keyboard page. */
#define NTOS_KEY_MUTE      0x7F
#define NTOS_KEY_VOLUP     0x80
#define NTOS_KEY_VOLDOWN   0x81
#define NTOS_KEY_PLAYPAUSE 0xE8
#define NTOS_KEY_STOP      0xE9
#define NTOS_KEY_PREV      0xEA
#define NTOS_KEY_NEXT      0xEB
#define NTOS_KEY_PRINTSCREEN 0x46   /* always sent to the desktop window (screenshot), whatever has the focus */
#define NTOS_KEY_POWER     0x66     /* power button (ACPI fixed event, PS/2 E0 5E, USB keyboard page 0x66): always sent to the desktop */
#define NTOS_KEY_SLEEP     0xEC     /* sleep button (ACPI fixed event, PS/2 E0 5F, USB consumer/system sleep): always sent to the desktop */

struct ntos_event {
    uint32_t type;         /* enum ntos_event_type */
    int32_t  window;
    int32_t  x, y;
    uint32_t key;          /* USB HID keyboard usage ID (page 0x07), e.g. 0x04 = A */
    uint32_t codepoint;    /* Unicode, for text input */
    uint16_t mods;
    uint8_t  button;
    int8_t   wheel;
    uint32_t reserved;
};

/* SYS_WIN_LIST entry (privileged, shell only). Layout matches gui/wm's
 * struct wm_win_info so the kernel can copy it straight through. */
#define NTOS_WINS_MINIMIZED 0x1
#define NTOS_WINS_MAXIMIZED 0x2
#define NTOS_WINS_FOCUSED   0x4
#define NTOS_WINS_TASKBAR   0x8   /* normal decorated window that belongs on a taskbar */
#define NTOS_WINS_ICON(state) (((state) >> 16) & 0xFF)   /* NTOS_WINP_ICON value, in bits 16..23 */

struct ntos_win_info {
    int32_t  id;
    uint32_t flags;               /* NTOS_WIN_* */
    uint32_t state;               /* NTOS_WINS_* */
    struct ntos_rect rect;        /* outer rect incl. decorations */
    char     title[48];
};

#define NTOS_TIMEOUT_INFINITE 0xFFFFFFFFFFFFFFFFull   /* for SYS_WIN_EVENT etc. */

/* SYS_DISPLAY_MODES */
struct ntos_display_mode { uint16_t width, height; };
#define NTOS_DISPLAY_MODES_MAX 32

struct ntos_screen_info {
    int32_t width, height;
    int32_t work_x, work_y, work_w, work_h;   /* minus taskbar */
    uint32_t dark;                            /* current theme: 1 = dark (NTOS_WINP_THEME) */
    uint32_t theme;                           /* full theme code (NTOS_THEME_CODE): dark, accent, wallpaper */
};

#endif
