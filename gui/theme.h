/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS GUI theme: the ONLY place colours and visual metrics live.
 *
 * Look: calm and quiet. Neutral base, one indigo accent, soft shadows, rounded
 * corners, generous spacing. Two palettes (light, dark) share the same metrics.
 * Colours are 0xAARRGGBB. The two palette tables are defined once, in gui/theme.c.
 */
#ifndef NTOS_GUI_THEME_H
#define NTOS_GUI_THEME_H

#include <ntos/gfx.h>
#include "font.h"

/* ---- metrics (px), shared by both themes ---- */
#define NTOS_SPACE_XS        4      /* hairline gaps */
#define NTOS_SPACE_S         8      /* between related controls */
#define NTOS_SPACE_M        12      /* padding inside panels */
#define NTOS_SPACE_L        20      /* between groups, window margins */

#define NTOS_WIN_RADIUS     10      /* window corner radius */
#define NTOS_CTRL_RADIUS     6      /* buttons, fields, list */
#define NTOS_TITLEBAR_H     38
#define NTOS_TITLE_BTN       28     /* close/min/max hit box (square) */
#define NTOS_SHADOW_BLUR    26
#define NTOS_SHADOW_DY      10
#define NTOS_SHADOW_BLUR_INACTIVE 16
#define NTOS_SHADOW_DY_INACTIVE    5
#define NTOS_CTRL_H         32      /* button / text field height */
#define NTOS_ROW_H          30      /* list row height */
#define NTOS_TASKBAR_H      52
#define NTOS_TASKBAR_RADIUS  0
#define NTOS_START_BTN_W    44
#define NTOS_CHECK_SIZE     18
#define NTOS_PROGRESS_H      6
#define NTOS_SCROLL_W       10
#define NTOS_MENU_ITEM_H    34
#define NTOS_MENU_PAD        8

/* ---- font roles (sizes live in fontdata; this maps role -> font) ---- */
#define NTOS_FONT_BODY      NTOS_FONT_UI          /* 14 px */
#define NTOS_FONT_CAPTION   NTOS_FONT_UI_SMALL    /* 12 px */
#define NTOS_FONT_HEADING   NTOS_FONT_UI_LARGE    /* 20 px */
#define NTOS_FONT_TITLE     NTOS_FONT_UI_BOLD     /* 14 px semibold */
#define NTOS_FONT_CODE      NTOS_FONT_MONO        /* 13 px monospace */

struct ntos_theme {
    const char *name;
    /* wallpaper fallback (vertical gradient) */
    ntos_color desktop_top, desktop_bottom;
    /* surfaces */
    ntos_color bg;            /* window client background */
    ntos_color surface;       /* raised: fields, list, cards */
    ntos_color surface_alt;   /* hover rows, zebra, tracks */
    ntos_color border;
    /* text */
    ntos_color text, text_dim, text_disabled;
    /* accent */
    ntos_color accent, accent_hover, accent_press, accent_text, accent_soft;
    /* window chrome */
    ntos_color title_active, title_inactive, title_text_active, title_text_inactive;
    ntos_color shadow, shadow_inactive;
    ntos_color danger, danger_text;
    /* buttons */
    ntos_color btn, btn_hover, btn_press;
    /* taskbar */
    ntos_color taskbar, taskbar_border, taskbar_hover, taskbar_active;
    /* mouse cursor */
    ntos_color cursor_fill, cursor_edge;
    /* popup menus */
    ntos_color menu_bg, menu_border;
};

extern const struct ntos_theme ntos_theme_light, ntos_theme_dark;

#ifdef NTOS_THEME_IMPL
const struct ntos_theme ntos_theme_light = {
    .name = "light",
    .desktop_top = 0xFFB9D3F2,      .desktop_bottom = 0xFFE8D9EE,
    .bg = 0xFFF6F7F9,               .surface = 0xFFFFFFFF,      .surface_alt = 0xFFECEEF2,
    .border = 0xFFD3D8E0,
    .text = 0xFF1E2430,             .text_dim = 0xFF667085,     .text_disabled = 0xFFA4ABB8,
    .accent = 0xFF4F6BED,           .accent_hover = 0xFF6580F5, .accent_press = 0xFF3F57CC,
    .accent_text = 0xFFFFFFFF,      .accent_soft = 0xFFE2E7FD,
    .title_active = 0xFFFFFFFF,     .title_inactive = 0xFFF0F1F4,
    .title_text_active = 0xFF1E2430, .title_text_inactive = 0xFF9AA1AF,
    .shadow = 0x5A0F1830,           .shadow_inactive = 0x330F1830,
    .danger = 0xFFE5484D,           .danger_text = 0xFFFFFFFF,
    .btn = 0xFFFFFFFF,              .btn_hover = 0xFFF1F3F7,    .btn_press = 0xFFE4E7ED,
    .taskbar = 0xE6FAFBFD,          .taskbar_border = 0x26000000,
    .taskbar_hover = 0x14000000,    .taskbar_active = 0x24000000,
    .cursor_fill = 0xFFFFFFFF,      .cursor_edge = 0xFF1E2430,
    .menu_bg = 0xF5FFFFFF,          .menu_border = 0xFFD3D8E0,
};
const struct ntos_theme ntos_theme_dark = {
    .name = "dark",
    .desktop_top = 0xFF12172B,      .desktop_bottom = 0xFF2D2346,
    .bg = 0xFF1D2028,               .surface = 0xFF262A34,      .surface_alt = 0xFF2D323E,
    .border = 0xFF3A404E,
    .text = 0xFFE7E9EE,             .text_dim = 0xFF9199A8,     .text_disabled = 0xFF5F6675,
    .accent = 0xFF5F78F0,           .accent_hover = 0xFF7A90F8, .accent_press = 0xFF4A60D0,
    .accent_text = 0xFFFFFFFF,      .accent_soft = 0xFF2B3566,
    .title_active = 0xFF292D38,     .title_inactive = 0xFF22252D,
    .title_text_active = 0xFFE7E9EE, .title_text_inactive = 0xFF727A89,
    .shadow = 0x99000000,           .shadow_inactive = 0x66000000,
    .danger = 0xFFE5484D,           .danger_text = 0xFFFFFFFF,
    .btn = 0xFF303544,              .btn_hover = 0xFF394058,    .btn_press = 0xFF272B38,
    .taskbar = 0xE61A1D26,          .taskbar_border = 0x33FFFFFF,
    .taskbar_hover = 0x1AFFFFFF,    .taskbar_active = 0x2EFFFFFF,
    .cursor_fill = 0xFFFFFFFF,      .cursor_edge = 0xFF0B0D12,
    .menu_bg = 0xF5262A34,          .menu_border = 0xFF3A404E,
};
#endif

#endif
