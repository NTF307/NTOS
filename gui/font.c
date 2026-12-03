/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "font.h"

const struct ntos_font *ntos_font_get(enum ntos_font_id id)
{
    switch (id) {
    case NTOS_FONT_UI_SMALL: return &ntos_font_ui_12;
    case NTOS_FONT_UI_LARGE: return &ntos_font_ui_20;
    case NTOS_FONT_UI_BOLD:  return &ntos_font_ui_b14;
    case NTOS_FONT_MONO:     return &ntos_font_mono_13;
    default:                 return &ntos_font_ui_14;
    }
}

uint32_t ntos_utf8_next(const char **sp, const char *end)
{
    const uint8_t *s = (const uint8_t *)*sp;
    if ((const char *)s >= end || !*s)
        return 0;
    uint32_t c = *s;
    int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC2 && c < 0xE0 ? 1 : 0;
    if (c >= 0xF8) n = 0;
    if (n && c >= 0xC0) {
        uint32_t cp = c & (0x3F >> n);
        int i;
        for (i = 1; i <= n; i++) {
            if ((const char *)(s + i) >= end || (s[i] & 0xC0) != 0x80)
                break;
            cp = cp << 6 | (s[i] & 0x3F);
        }
        if (i > n) { *sp = (const char *)(s + n + 1); return cp; }
    }
    *sp = (const char *)(s + 1);
    return c;   /* Latin-1 fallback */
}

static const struct ntos_glyph *glyph(const struct ntos_font *f, uint32_t cp)
{
    if (cp < NTOS_FONT_FIRST || cp > NTOS_FONT_LAST)
        cp = '?';
    return (const struct ntos_glyph *)f->glyphs + (cp - NTOS_FONT_FIRST);
}

int ntos_font_adv8(const struct ntos_font *f, uint32_t cp)
{
    return glyph(f, cp)->adv;
}

static const char *str_end(const char *s, int len)
{
    return len < 0 ? (const char *)(uintptr_t)-1 : s + len;
}

int ntos_font_width(const struct ntos_font *f, const char *s, int len)
{
    const char *end = str_end(s, len);
    int w8 = 0;
    uint32_t cp;
    while ((cp = ntos_utf8_next(&s, end)) != 0)
        w8 += glyph(f, cp)->adv;
    return (w8 + 4) >> 3;
}

int ntos_font_fit(const struct ntos_font *f, const char *s, int len, int max_w)
{
    const char *start = s, *end = str_end(s, len);
    int w8 = 0, limit = max_w * 8 + 4;
    uint32_t cp;
    for (;;) {
        const char *prev = s;
        if (!(cp = ntos_utf8_next(&s, end)))
            return (int)(s - start);
        w8 += glyph(f, cp)->adv;
        if (w8 > limit)
            return (int)(prev - start);
    }
}

static void draw_glyph(struct ntos_gc *gc, const struct ntos_font *f,
                       const struct ntos_glyph *g, int x, int y, ntos_color color)
{
    int gx = x + g->bx, gy = y + f->ascent - g->by;
    int x0 = 0, y0 = 0, x1 = g->w, y1 = g->h;
    const struct ntos_rect *c = &gc->clip;
    if (gx + x1 <= c->x || gy + y1 <= c->y || gx >= c->x + c->w || gy >= c->y + c->h)
        return;
    if (gx < c->x) x0 = c->x - gx;
    if (gy < c->y) y0 = c->y - gy;
    if (gx + x1 > c->x + c->w) x1 = c->x + c->w - gx;
    if (gy + y1 > c->y + c->h) y1 = c->y + c->h - gy;
    int rb = (g->w + 1) >> 1;
    int ca = color >> 24;
    const uint8_t *bm = f->bitmaps + g->off;
    struct ntos_surface *s = gc->surf;
    for (int j = y0; j < y1; j++) {
        uint32_t *d = s->pixels + (size_t)(gy + j) * s->stride + gx;
        const uint8_t *row = bm + j * rb;
        for (int i = x0; i < x1; i++) {
            int v = row[i >> 1];
            v = (i & 1) ? v & 15 : v >> 4;
            if (!v) continue;
            int a = v * 17;
            if (ca != 255) a = a * ca / 255;
            d[i] = ntos_blend(d[i], color, a);
        }
    }
}

int ntos_font_draw(struct ntos_gc *gc, const struct ntos_font *f, int x, int y,
                   const char *s, int len, ntos_color color)
{
    const char *end = str_end(s, len);
    int pen8 = x * 8, x0 = x;
    uint32_t cp;
    /* whole line above/below/right of clip: nothing to do */
    if (y + f->ascent + f->descent <= gc->clip.y || y >= gc->clip.y + gc->clip.h)
        return ntos_font_width(f, s, len);
    while ((cp = ntos_utf8_next(&s, end)) != 0) {
        const struct ntos_glyph *g = glyph(f, cp);
        if (g->w)
            draw_glyph(gc, f, g, (pen8 + 4) >> 3, y, color);
        pen8 += g->adv;
    }
    return ((pen8 + 4) >> 3) - x0;
}

int ntos_font_draw_ellipsis(struct ntos_gc *gc, const struct ntos_font *f, int x, int y,
                            const char *s, int len, int max_w, ntos_color color)
{
    if (len < 0) len = (int)strlen(s);
    if (ntos_font_width(f, s, len) <= max_w)
        return ntos_font_draw(gc, f, x, y, s, len, color);
    int dots = ntos_font_width(f, "...", 3);
    int n = ntos_font_fit(f, s, len, max_w - dots);
    int w = ntos_font_draw(gc, f, x, y, s, n, color);
    return w + ntos_font_draw(gc, f, x + w, y, "...", 3, color);
}

int ntos_font_width_spaced(const struct ntos_font *f, const char *s, int len, int track8)
{
    const char *end = str_end(s, len);
    int w8 = 0, n = 0;
    uint32_t cp;
    while ((cp = ntos_utf8_next(&s, end)) != 0) { w8 += glyph(f, cp)->adv; n++; }
    if (n > 1) w8 += (n - 1) * track8;
    return (w8 + 4) >> 3;
}

int ntos_font_draw_spaced(struct ntos_gc *gc, const struct ntos_font *f, int x, int y,
                          const char *s, int len, int track8, ntos_color color)
{
    const char *end = str_end(s, len);
    int pen8 = x * 8;
    uint32_t cp;
    while ((cp = ntos_utf8_next(&s, end)) != 0) {
        const struct ntos_glyph *g = glyph(f, cp);
        if (g->w) draw_glyph(gc, f, g, (pen8 + 4) >> 3, y, color);
        pen8 += g->adv + track8;
    }
    return ((pen8 + 4) >> 3) - x;
}
