/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS GUI fonts: pre-rasterised 4 bpp coverage atlases (see tools/mkfont.py). */
#ifndef NTOS_GUI_FONT_H
#define NTOS_GUI_FONT_H

#include <ntos/gfx.h>
#include "draw.h"

#define NTOS_FONT_FIRST 0x20
#define NTOS_FONT_LAST  0xFF
/* Beyond Latin-1 every face also has a few typographic glyphs, stored right after the U+0020..U+00FF table in this order:
 * U+20AC euro, U+2013 en dash, U+2014 em dash, U+2018/2019 single and U+201C/201D double curly quotes, U+2022 bullet,
 * U+2026 ellipsis. Anything else above U+00FF draws as '?'. */
#define NTOS_FONT_NEXTRA 9
#define NTOS_FONT_NGLYPHS (NTOS_FONT_LAST - NTOS_FONT_FIRST + 1 + NTOS_FONT_NEXTRA)
extern const uint16_t ntos_font_extra[NTOS_FONT_NEXTRA];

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

/* Font atlas blob (".fnt", written by `tools/mkfont.py --blob out.fnt`), all little-endian, 4-byte aligned:
 *   header (32 B): "NTFN", u16 version=2, u16 header_size=32, u32 total_len, u32 crc32 (zlib) of bytes
 *     [32,total_len), u16 nfonts=5, u16 first_cp=0x20, u16 last_cp=0xFF, u16 flags=0, u32 dir_off=32, u32 0
 *   directory (nfonts x 24 B): u8 id (0 ui_12, 1 ui_14, 2 ui_20, 3 ui_b14, 4 mono_13), u8 ascent, u8 descent,
 *     u8 mono, u32 glyph_table_off, u32 glyph_table_len, u32 bitmap_off, u32 bitmap_len, u32 0
 *   glyph table: NTOS_FONT_NGLYPHS (last-first+1, then NTOS_FONT_NEXTRA) x 8 B = struct ntos_glyph; bitmaps: 4 bpp coverage, high nibble first,
 *     each row ceil(w/2) bytes; glyph.off is relative to the font's bitmap_off.
 * Call ntos_font_init() once at startup (blob must stay mapped and 4-byte aligned). Returns 0 or -NTOS_EINVAL
 * (magic, version, length, CRC or bounds check failed; the previous fonts stay in use).
 * Without NTOS_FONT_NO_BUILTIN the linked-in gui/fontdata.c is the fallback; with it, fontdata.c is not
 * needed and ntos_font_get() returns NULL until ntos_font_init() succeeded. */
#define NTOS_FNT_VERSION 2
#define NTOS_FNT_HDR     32
#define NTOS_FNT_DIRENT  24
int ntos_font_init(const void *atlas, size_t len);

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
 * Code points > U+00FF render as '?' except the NTOS_FONT_NEXTRA ones above. len < 0 means NUL-terminated. */

/* Decode next code point, advance *s. Returns 0 at end (s[0]==0 or end >= limit). */
uint32_t ntos_utf8_next(const char **s, const char *end);

/* The glyph record for a code point ('?' when the face has none). */
const struct ntos_glyph *ntos_font_glyph(const struct ntos_font *f, uint32_t cp);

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
