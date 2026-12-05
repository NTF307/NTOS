/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS GUI theme: the ONLY place colours and visual metrics live.
 *
 * Look (docs/BRAND.md): calm and warm. LIGHT is the splash look: cream paper, ink text, deep-red
 * accent. DARK is the icon-tile look: near-black built on the brand ink, cream text, red accents.
 * Soft warm shadows, rounded corners, generous spacing. Both palettes share the same metrics.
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
    ntos_color link;                       /* red used as small text: AA contrast on surface */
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
    /* brand (docs/BRAND.md): fixed colours for logo, wordmark and splash */
    ntos_color brand_cream, brand_ink, brand_red, brand_deep_red;
    ntos_color track;                          /* progress track, separators */
    ntos_color splash_bg;
    ntos_color wordmark_nt, wordmark_os;       /* "NT" and "OS" of the wordmark */
    ntos_color tile_fox, tile_nose;            /* icon tile: fox and nose */
    ntos_color count[8];                       /* the numbers 1-8 in games (Mines), distinct and readable on surface_alt */
    int is_dark;
};

extern const struct ntos_theme ntos_theme_light, ntos_theme_dark;   /* the brand-red accent (NTOS_ACCENT_RED) */

/* Accent colours (Settings > Appearance). Only the accent fields differ; the brand colours (logo, wordmark,
 * splash, danger) stay red in every variant. */
enum { NTOS_ACCENT_RED, NTOS_ACCENT_BLUE, NTOS_ACCENT_GREEN, NTOS_ACCENT_PURPLE, NTOS_ACCENT_ORANGE,
       NTOS_ACCENT_TEAL, NTOS_ACCENT_GRAPHITE, NTOS_ACCENT_COUNT };
extern const char *const ntos_accent_names[NTOS_ACCENT_COUNT];      /* "red", "blue", ... (saved in desktop.conf) */
/* Paint: the colours you paint with (picture content, the same in every theme). 0 black, 1 white (a new canvas). */
#define NTOS_PAINT_COLORS 16
extern const ntos_color ntos_paint_palette[NTOS_PAINT_COLORS];
/* Terminal ANSI colours (SGR 30-37 / 90-97 and 40-47 / 100-107), one set per theme: [is_dark][index].
   "White" stays readable on the light theme and "black" on the dark one. */
extern const ntos_color ntos_term_palette[2][16];
const struct ntos_theme *ntos_theme_get(int dark, int accent);     /* out-of-range accent = red */
const struct ntos_theme *ntos_theme_for_code(uint32_t code);       /* NTOS_THEME_CODE value */

/* Desktop wallpaper styles (NTOS_THEME_WALL; drawn by gui/shell from the theme colours). */
enum { NTOS_WALL_SHAPES, NTOS_WALL_GRADIENT, NTOS_WALL_SOLID, NTOS_WALL_FOX, NTOS_WALL_PICTURE, NTOS_WALL_COUNT };   /* PICTURE: /etc/wallpaper.bin (gui/app/wallpaper.h) */
extern const char *const ntos_wall_names[NTOS_WALL_COUNT];          /* "Shapes", "Gradient", ... (UI labels) */

#ifdef NTOS_THEME_IMPL
/* brand constants shared by both themes */
#define BRAND_CREAM     0xFFF2EFEA
#define BRAND_INK       0xFF0B0B0C
#define BRAND_RED       0xFFB02228
#define BRAND_DEEP_RED  0xFF8F1A20
#define BRAND_FIELDS     .brand_cream = BRAND_CREAM, .brand_ink = BRAND_INK, .brand_red = BRAND_RED, .brand_deep_red = BRAND_DEEP_RED,     .tile_fox = BRAND_INK, .tile_nose = BRAND_CREAM

#define LIGHT_BASE \
    .name = "light", .is_dark = 0, \
    BRAND_FIELDS, \
    .desktop_top = 0xFFE4DDD1,      .desktop_bottom = 0xFFF1EDE6, \
    .bg = BRAND_CREAM,              .surface = 0xFFFBF9F6,      .surface_alt = 0xFFE9E4DC, \
    .border = 0xFFD2CCC2, \
    .text = BRAND_INK,              .text_dim = 0xFF55555A,     .text_disabled = 0xFF9C978F, \
    .title_active = 0xFFFBF9F6,     .title_inactive = 0xFFECE8E1, \
    .title_text_active = BRAND_INK, .title_text_inactive = 0xFF8E8A83, \
    .shadow = 0x5A2A1A14,           .shadow_inactive = 0x2E2A1A14, \
    .danger = BRAND_RED,            .danger_text = BRAND_CREAM, \
    .btn = 0xFFFBF9F6,              .btn_hover = 0xFFF0ECE5,    .btn_press = 0xFFE3DED5, \
    .taskbar = 0xE8F2EFEA,          .taskbar_border = 0x331A1410, \
    .taskbar_hover = 0x141A1410,    .taskbar_active = 0x261A1410, \
    .cursor_fill = 0xFFFBF9F6,      .cursor_edge = BRAND_INK, \
    .menu_bg = 0xF6FBF9F6,          .menu_border = 0xFFD2CCC2, \
    .track = 0xFFD9D4CC,            .splash_bg = BRAND_CREAM, \
    .wordmark_nt = BRAND_INK,       .wordmark_os = BRAND_DEEP_RED,     .count = { 0xFF1F5FAD, 0xFF2E7D32, 0xFFB02228, 0xFF3B2A8F, 0xFF8F1A20, 0xFF00695C, BRAND_INK, 0xFF55555A }

#define DARK_BASE \
    .name = "dark", .is_dark = 1, \
    BRAND_FIELDS, \
    .desktop_top = BRAND_INK, \
    .bg = 0xFF151516,               .surface = 0xFF1D1D1F,      .surface_alt = 0xFF262628, \
    .border = 0xFF34322F, \
    .text = BRAND_CREAM,            .text_dim = 0xFFA9A59D,     .text_disabled = 0xFF635F59, \
    .title_active = 0xFF1E1E20,     .title_inactive = 0xFF171718, \
    .title_text_active = BRAND_CREAM, .title_text_inactive = 0xFF78746E, \
    .shadow = 0xA6000000,           .shadow_inactive = 0x70000000, \
    .danger = BRAND_RED,            .danger_text = BRAND_CREAM, \
    .btn = 0xFF262628,              .btn_hover = 0xFF303033,    .btn_press = 0xFF1B1B1D, \
    .taskbar = 0xE80F0F10,          .taskbar_border = 0x33F2EFEA, \
    .taskbar_hover = 0x18F2EFEA,    .taskbar_active = 0x2AF2EFEA, \
    .cursor_fill = BRAND_CREAM,     .cursor_edge = BRAND_INK, \
    .menu_bg = 0xF61D1D1F,          .menu_border = 0xFF34322F, \
    .track = 0xFF2E2D2B,            .splash_bg = BRAND_INK, \
    .wordmark_nt = BRAND_CREAM,     .wordmark_os = BRAND_RED,     .count = { 0xFF7FB2F0, 0xFF7BC67E, 0xFFF07B7F, 0xFFB4A7F5, 0xFFE8A07A, 0xFF6FD3C5, BRAND_CREAM, 0xFFA9A59D }

/* accent, hover, press, soft (selected rows, tints), link (accent as small text: AA on the surfaces) */
#define ACC(a, h, p, s, l) .accent = a, .accent_hover = h, .accent_press = p, .accent_text = BRAND_CREAM, .accent_soft = s, .link = l
#define L_RED      ACC(BRAND_DEEP_RED, 0xFFA32027, 0xFF741519, 0xFFEBD8D0, BRAND_DEEP_RED)
/* dark variants also tint the bottom of the desktop gradient with their accent */
#define DK(a, h, p, s, l, d) ACC(a, h, p, s, l), .desktop_bottom = d
#define D_RED      DK(BRAND_RED,      0xFFC92B32, BRAND_DEEP_RED, 0xFF3A1C1F, 0xFFE5656B, 0xFF2B1013)
#define L_BLUE     ACC(0xFF1F5FAF, 0xFF2A6CC0, 0xFF174A8A, 0xFFD6E0EE, 0xFF1F5FAF)
#define D_BLUE     DK(0xFF2F6FC4, 0xFF3D7FD6, 0xFF2459A0, 0xFF1A2638, 0xFF6FA3E8, 0xFF0F1A2C)
#define L_GREEN    ACC(0xFF2E7D4F, 0xFF378F5C, 0xFF22603C, 0xFFD5E6D9, 0xFF2A7148)
#define D_GREEN    DK(0xFF2F8A55, 0xFF39A063, 0xFF246C43, 0xFF1A2E22, 0xFF62C48A, 0xFF0F2318)
#define L_PURPLE   ACC(0xFF6A3FA0, 0xFF7A4DB3, 0xFF52307D, 0xFFE2D8EE, 0xFF6A3FA0)
#define D_PURPLE   DK(0xFF7A4DBA, 0xFF8A5DCC, 0xFF603C94, 0xFF2A2036, 0xFFAE8BE6, 0xFF1D1230)
#define L_ORANGE   ACC(0xFFB4530F, 0xFFC45F16, 0xFF8C400B, 0xFFF1DCC8, 0xFFA64C0D)
#define D_ORANGE   DK(0xFFC2601A, 0xFFD46E24, 0xFF9C4C12, 0xFF36241A, 0xFFF0995A, 0xFF2B1A0D)
#define L_TEAL     ACC(0xFF1F7A80, 0xFF268B92, 0xFF175E63, 0xFFD2E6E6, 0xFF1C6F74)
#define D_TEAL     DK(0xFF228890, 0xFF2A9AA3, 0xFF1A6C72, 0xFF173032, 0xFF5CC4CB, 0xFF0D2426)
#define L_GRAPHITE ACC(0xFF4A4A50, 0xFF5A5A61, 0xFF38383D, 0xFFDEDBD6, 0xFF4A4A50)
#define D_GRAPHITE DK(0xFF55555C, 0xFF66666E, 0xFF434348, 0xFF2A2A2D, 0xFFB8B4AD, 0xFF1C1C1F)

const struct ntos_theme ntos_theme_light = { LIGHT_BASE, L_RED };
const struct ntos_theme ntos_theme_dark = { DARK_BASE, D_RED };
static const struct ntos_theme k_variants[2][NTOS_ACCENT_COUNT - 1] = {
    { { LIGHT_BASE, L_BLUE }, { LIGHT_BASE, L_GREEN }, { LIGHT_BASE, L_PURPLE }, { LIGHT_BASE, L_ORANGE },
      { LIGHT_BASE, L_TEAL }, { LIGHT_BASE, L_GRAPHITE } },
    { { DARK_BASE, D_BLUE }, { DARK_BASE, D_GREEN }, { DARK_BASE, D_PURPLE }, { DARK_BASE, D_ORANGE },
      { DARK_BASE, D_TEAL }, { DARK_BASE, D_GRAPHITE } },
};
const char *const ntos_accent_names[NTOS_ACCENT_COUNT] = { "red", "blue", "green", "purple", "orange", "teal", "graphite" };
const ntos_color ntos_paint_palette[NTOS_PAINT_COLORS] = {
    0xFF000000, 0xFFFFFFFF, 0xFF7F7F7F, 0xFFC3C3C3, 0xFF8B1A1A, 0xFFE53935, 0xFFF57C00, 0xFFFDD835,
    0xFF2E7D32, 0xFF7CB342, 0xFF00897B, 0xFF4FC3F7, 0xFF1E3A8A, 0xFF3949AB, 0xFF8E24AA, 0xFFF48FB1,
};
const ntos_color ntos_term_palette[2][16] = {
    { 0xFF1F1F1F, 0xFFC62828, 0xFF2E7D32, 0xFF9E7C00, 0xFF1565C0, 0xFF8E24AA, 0xFF00838F, 0xFF7A7A7A,     /* light */
      0xFF5F5F5F, 0xFFE53935, 0xFF43A047, 0xFFB58900, 0xFF1E88E5, 0xFFAB47BC, 0xFF0097A7, 0xFF9E9E9E },
    { 0xFF4A4A4A, 0xFFEF5350, 0xFF66BB6A, 0xFFFDD835, 0xFF64B5F6, 0xFFCE93D8, 0xFF4DD0E1, 0xFFD0D0D0,     /* dark */
      0xFF8A8A8A, 0xFFFF8A80, 0xFFB9F6CA, 0xFFFFFF8D, 0xFF82B1FF, 0xFFEA80FC, 0xFF84FFFF, 0xFFFFFFFF },
};
const char *const ntos_wall_names[NTOS_WALL_COUNT] = { "Shapes", "Gradient", "Plain", "Fox", "Picture" };

const struct ntos_theme *ntos_theme_get(int dark, int accent)
{
    if (accent <= 0 || accent >= NTOS_ACCENT_COUNT) return dark ? &ntos_theme_dark : &ntos_theme_light;
    return &k_variants[dark ? 1 : 0][accent - 1];
}

const struct ntos_theme *ntos_theme_for_code(uint32_t code)
{
    return ntos_theme_get((int)NTOS_THEME_IS_DARK(code), (int)NTOS_THEME_ACCENT(code));
}
#endif

#endif
