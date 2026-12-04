/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include <ntos/types.h>
#include "font.h"

/* ---- font atlas: linked-in fallback and/or a blob mapped at run time (format: docs in font.h) ---- */
#define NTOS_FONT_NFONTS 5          /* blob font ids: 0 ui_12, 1 ui_14, 2 ui_20, 3 ui_b14, 4 mono_13 */
static struct ntos_font g_rt[NTOS_FONT_NFONTS];
static int g_rt_ok;

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | rd16(p + 2) << 16; }

static uint32_t crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

int ntos_font_init(const void *atlas, size_t len)
{
    const uint8_t *b = atlas;
    struct ntos_font f[NTOS_FONT_NFONTS];
    if (!b || ((uintptr_t)b & 3) || len < NTOS_FNT_HDR + NTOS_FONT_NFONTS * NTOS_FNT_DIRENT) return -NTOS_EINVAL;
    if (memcmp(b, "NTFN", 4) || rd16(b + 4) != NTOS_FNT_VERSION || rd16(b + 6) != NTOS_FNT_HDR) return -NTOS_EINVAL;
    if (rd32(b + 8) != len || rd16(b + 16) != NTOS_FONT_NFONTS) return -NTOS_EINVAL;
    if (rd16(b + 18) != NTOS_FONT_FIRST || rd16(b + 20) != NTOS_FONT_LAST || rd32(b + 24) != NTOS_FNT_HDR) return -NTOS_EINVAL;
    if (crc32(b + NTOS_FNT_HDR, len - NTOS_FNT_HDR) != rd32(b + 12)) return -NTOS_EINVAL;
    uint32_t tab_len = NTOS_FONT_NGLYPHS * (uint32_t)sizeof(struct ntos_glyph);
    for (int i = 0; i < NTOS_FONT_NFONTS; i++) {
        const uint8_t *d = b + NTOS_FNT_HDR + i * NTOS_FNT_DIRENT;
        uint32_t to = rd32(d + 4), tl = rd32(d + 8), bo = rd32(d + 12), bl = rd32(d + 16);
        if (d[0] != i || tl != tab_len || (to & 3) || (bo & 3)) return -NTOS_EINVAL;
        if (to < NTOS_FNT_HDR || to > len || tl > len - to || bo > len || bl > len - bo || bl > 65536) return -NTOS_EINVAL;
        f[i].ascent = d[1]; f[i].descent = d[2]; f[i].mono = d[3];
        f[i].glyphs = b + to; f[i].bitmaps = b + bo;
        /* every glyph's bitmap must lie inside the font's bitmap area */
        const struct ntos_glyph *g = (const struct ntos_glyph *)(b + to);
        for (uint32_t k = 0; k < tab_len / sizeof *g; k++)
            if (g[k].w && (uint32_t)g[k].off + (uint32_t)g[k].h * (((uint32_t)g[k].w + 1) >> 1) > bl) return -NTOS_EINVAL;
    }
    memcpy(g_rt, f, sizeof f);
    g_rt_ok = 1;
    return 0;
}

#ifdef NTOS_FONT_NO_BUILTIN
/* provided by lib/u: maps /sys/fonts/ui.fnt and calls ntos_font_init() */
extern int ntos_font_load_shared(void) __attribute__((weak));
#endif

const struct ntos_font *ntos_font_get(enum ntos_font_id id)
{
    int i = id == NTOS_FONT_UI_SMALL ? 0 : id == NTOS_FONT_UI_LARGE ? 2 : id == NTOS_FONT_UI_BOLD ? 3 : id == NTOS_FONT_MONO ? 4 : 1;
    if (g_rt_ok) return &g_rt[i];
#ifndef NTOS_FONT_NO_BUILTIN
    static const struct ntos_font *const b[NTOS_FONT_NFONTS] = {
        &ntos_font_ui_12, &ntos_font_ui_14, &ntos_font_ui_20, &ntos_font_ui_b14, &ntos_font_mono_13 };
    return b[i];
#else
    if (!ntos_font_load_shared || ntos_font_load_shared() != 0) return 0;      /* first use: map the shared atlas */
    return &g_rt[i];
#endif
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

const uint16_t ntos_font_extra[NTOS_FONT_NEXTRA] = { 0x20AC, 0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2026 };

const struct ntos_glyph *ntos_font_glyph(const struct ntos_font *f, uint32_t cp)
{
    const struct ntos_glyph *t = f->glyphs;
    if (cp >= NTOS_FONT_FIRST && cp <= NTOS_FONT_LAST)
        return t + (cp - NTOS_FONT_FIRST);
    if (cp >= 0x2013 && cp <= 0x20AC)
        for (unsigned i = 0; i < NTOS_FONT_NEXTRA; i++)
            if (ntos_font_extra[i] == cp)
                return t + (NTOS_FONT_LAST - NTOS_FONT_FIRST + 1) + i;
    return t + ('?' - NTOS_FONT_FIRST);
}

#define glyph ntos_font_glyph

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
