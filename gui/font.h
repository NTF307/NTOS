/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS GUI fonts: pre-rasterised 4 bpp coverage atlases (see tools/mkfont.py). */
#ifndef NTOS_GUI_FONT_H
#define NTOS_GUI_FONT_H

#include <ntos/gfx.h>
#include "draw.h"

#define NTOS_FONT_FIRST 0x20
#define NTOS_FONT_LAST  0xFF

struct ntos_glyph {
    uint16_t off;      /* byte offset into bitmap data */
    uint8_t  w, h;     /* bitmap size in px (0 = blank glyph) */
    int8_t   bx;       /* left bearing */
    uint8_t  by;       /* rows from glyph top to baseline */
    uint8_t  adv;      /* advance, 1/8 px */
    uint8_t  pad;
};

struct ntos_font {
    uint8_t  ascent;   /* px above baseline */
    uint8_t  descent;  /* px below baseline */
    uint8_t  mono;
    const void *glyphs;   /* (struct ntos_glyph[])  NTOS_FONT_LAST-NTOS_FONT_FIRST+1 entries */
    const uint8_t           *bitmaps;
};

extern const struct ntos_font ntos_font_ui_12, ntos_font_ui_14, ntos_font_ui_20,
                              ntos_font_ui_b14, ntos_font_mono_13;

/* Logical font ids (the theme maps roles to these). */
enum ntos_font_id {
    NTOS_FONT_UI_SMALL, NTOS_FONT_UI, NTOS_FONT_UI_LARGE, NTOS_FONT_UI_BOLD,
    NTOS_FONT_MONO, NTOS_FONT_COUNT
};
const struct ntos_font *ntos_font_get(enum ntos_font_id id);

static inline int ntos_font_height(const struct ntos_font *f) { return f->ascent + f->descent; }
/* Recommended line pitch (a little more than height). */
static inline int ntos_font_line(const struct ntos_font *f) { return f->ascent + f->descent + 2; }

/* Text is UTF-8; bytes that aren't valid UTF-8 are taken as Latin-1.
 * Code points > U+00FF render as '?'. len < 0 means NUL-terminated. */

/* Decode next code point, advance *s. Returns 0 at end (s[0]==0 or end >= limit). */
uint32_t ntos_utf8_next(const char **s, const char *end);

/* Advance of one code point in 1/8 px. */
int ntos_font_adv8(const struct ntos_font *f, uint32_t cp);
/* Width of a string in whole px. */
int ntos_font_width(const struct ntos_font *f, const char *s, int len);
/* Letter-spaced text: track8 = extra advance after every glyph, in 1/8 px. */
int ntos_font_width_spaced(const struct ntos_font *f, const char *s, int len, int track8);
int ntos_font_draw_spaced(struct ntos_gc *gc, const struct ntos_font *f, int x, int y,
                          const char *s, int len, int track8, ntos_color color);
/* How many bytes of s fit in max_w px (never splits a UTF-8 sequence). */
int ntos_font_fit(const struct ntos_font *f, const char *s, int len, int max_w);

/* Draw with the top of the line box at y (baseline = y + ascent). Returns advance in px.
 * color alpha scales glyph coverage. Clipped by gc. */
int ntos_font_draw(struct ntos_gc *gc, const struct ntos_font *f, int x, int y,
                   const char *s, int len, ntos_color color);
/* Draw truncated with "..." if wider than max_w. */
int ntos_font_draw_ellipsis(struct ntos_gc *gc, const struct ntos_font *f, int x, int y,
                            const char *s, int len, int max_w, ntos_color color);

#endif
