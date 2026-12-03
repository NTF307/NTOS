/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "logo.h"

/* SVG coordinates from assets/branding; the polygon spans x 85..315, y 85..330 */
static const int16_t fox_pts[] = {
    95, 85, 165, 150, 235, 150, 305, 85, 315, 215, 200, 330, 85, 215,    /* head */
    135, 205, 180, 217, 165, 235,                                        /* left eye (hole) */
    265, 205, 220, 217, 235, 235 };                                      /* right eye (hole) */
static const uint16_t fox_cnt[] = { 7, 3, 3 };
static const int16_t nose_pts[] = { 176, 306, 200, 292, 224, 306, 200, 330 };
static const uint16_t nose_cnt[] = { 4 };
static const struct ntos_poly fox = { fox_pts, fox_cnt, 3 }, nose = { nose_pts, nose_cnt, 1 };

int ntos_logo_width(int height) { return (height * NTOS_LOGO_W + NTOS_LOGO_H / 2) / NTOS_LOGO_H; }

static void fox_at(struct ntos_gc *gc, int x, int y, int32_t scale16, int vbx, int vby,
                   ntos_color head, ntos_color nose_c)
{
    int32_t tx = x * 256 - (int32_t)(((int64_t)vbx * scale16) >> 8);
    int32_t ty = y * 256 - (int32_t)(((int64_t)vby * scale16) >> 8);
    ntos_fill_polygon(gc, &fox, tx, ty, scale16, head);
    ntos_fill_polygon(gc, &nose, tx, ty, scale16, nose_c);
}

void ntos_logo_draw(struct ntos_gc *gc, const struct ntos_theme *th, int variant, int x, int y, int height)
{
    int32_t s = (int32_t)(((int64_t)height << 16) / NTOS_LOGO_H);
    if (variant == NTOS_LOGO_DARK) fox_at(gc, x, y, s, 85, 85, th->brand_red, th->brand_cream);
    else fox_at(gc, x, y, s, 85, 85, th->brand_ink, th->brand_red);
}

void ntos_logo_tile(struct ntos_gc *gc, const struct ntos_theme *th, int x, int y, int size, ntos_color tile)
{
    struct ntos_rect r = ntos_rect_make(x, y, size, size);
    ntos_round_rect(gc, &r, size * 80 / 360, tile ? tile : th->brand_deep_red, 0);
    int32_t s = (int32_t)(((int64_t)size << 16) / 360);         /* tile viewBox: 20 20 360 360 */
    fox_at(gc, x, y, s, 20, 20, th->tile_fox, th->tile_nose);
}

int ntos_wordmark_width(int cap) { return (ntos_wm_width * cap + ntos_wm_cap / 2) / ntos_wm_cap; }

int ntos_wordmark_draw(struct ntos_gc *gc, const struct ntos_theme *th, int x, int y, int cap)
{
    int32_t s = (int32_t)(((int64_t)cap << 16) / ntos_wm_cap);
    ntos_fill_polygon(gc, &ntos_wm_nt, x * 256, y * 256, s, th->wordmark_nt);
    ntos_fill_polygon(gc, &ntos_wm_os, x * 256, y * 256, s, th->wordmark_os);
    return ntos_wordmark_width(cap);
}
