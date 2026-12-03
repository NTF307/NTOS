/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS GUI software renderer. Freestanding, integer-only, no allocation.
 *
 * Everything draws through a graphics context (struct ntos_gc) = target surface +
 * clip rectangle. All primitives clip against gc->clip, which is always kept inside
 * the surface. For dirty-rect repaints: set the clip to the dirty rect and redraw
 * the scene; nothing outside it is touched.
 *
 * Colours are straight-alpha ARGB8888 (0xAARRGGBB); alpha < 255 blends.
 */
#ifndef NTOS_GUI_DRAW_H
#define NTOS_GUI_DRAW_H

#include <ntos/gfx.h>

struct ntos_gc {
    struct ntos_surface *surf;
    struct ntos_rect     clip;
};

/* ---- colour helpers ---- */
/* channel masks (kept symbolic so no colour-like hex literal lives outside theme.h) */
#define NTOS_M_RGB    ((1u << 24) - 1)
#define NTOS_M_ALPHA  (255u << 24)
#define NTOS_M_RB     ((255u << 16) | 255u)
#define NTOS_M_G      (255u << 8)
#define NTOS_ARGB(a, r, g, b) \
    ((uint32_t)(a) << 24 | (uint32_t)(r) << 16 | (uint32_t)(g) << 8 | (uint32_t)(b))
static inline uint32_t ntos_alpha_of(ntos_color c) { return c >> 24; }
/* Replace the alpha channel / scale it by a/255. */
static inline ntos_color ntos_with_alpha(ntos_color c, uint32_t a) { return (c & NTOS_M_RGB) | a << 24; }
static inline ntos_color ntos_scale_alpha(ntos_color c, uint32_t a)
{
    return (c & NTOS_M_RGB) | ((c >> 24) * a / 255) << 24;
}

/* Blend colour s (its alpha is ignored) over d with effective alpha a (0..255).
 * Exact at a=0 and a=255. Handles non-opaque destinations (straight alpha). */
static inline uint32_t ntos_blend(uint32_t d, uint32_t s, uint32_t a)
{
    if (a >= 255)
        return s | NTOS_M_ALPHA;
    if (a == 0)
        return d;
    uint32_t da = d >> 24;
    if (da != 255) {
        /* general straight-alpha "over" */
        uint32_t oa = a + (da * (255 - a) + 127) / 255;
        if (oa == 0) return 0;
        uint32_t wd = da * (255 - a) / 255, out = oa << 24;
        for (int sh = 0; sh < 24; sh += 8)
            out |= (((s >> sh & 255) * a + (d >> sh & 255) * wd) / oa) << sh;
        return out;
    }
    uint32_t k = a + (a >> 7), nk = 256 - k;
    uint32_t rb = (((s & NTOS_M_RB) * k + (d & NTOS_M_RB) * nk) >> 8) & NTOS_M_RB;
    uint32_t g  = (((s & NTOS_M_G) * k + (d & NTOS_M_G) * nk) >> 8) & NTOS_M_G;
    return NTOS_M_ALPHA | rb | g;
}

/* Linear interpolation between colours, t in 0..256. Interpolates all four channels. */
uint32_t ntos_lerp_color(uint32_t c0, uint32_t c1, uint32_t t);

/* ---- rectangles ---- */
static inline struct ntos_rect ntos_rect_make(int x, int y, int w, int h)
{ struct ntos_rect r = { x, y, w, h }; return r; }
bool ntos_rect_intersect(const struct ntos_rect *a, const struct ntos_rect *b, struct ntos_rect *out);
struct ntos_rect ntos_rect_union(const struct ntos_rect *a, const struct ntos_rect *b);
static inline bool ntos_rect_empty(const struct ntos_rect *r) { return r->w <= 0 || r->h <= 0; }
static inline bool ntos_rect_contains(const struct ntos_rect *r, int x, int y)
{ return x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h; }
static inline struct ntos_rect ntos_rect_inset(struct ntos_rect r, int d)
{ r.x += d; r.y += d; r.w -= 2 * d; r.h -= 2 * d; return r; }

/* ---- context ---- */
void ntos_gc_init(struct ntos_gc *gc, struct ntos_surface *surf);       /* clip = whole surface */
void ntos_gc_set_clip(struct ntos_gc *gc, const struct ntos_rect *r);   /* clamped to surface */
/* Intersect with the current clip; returns the previous clip for ntos_gc_restore_clip(). */
struct ntos_rect ntos_gc_push_clip(struct ntos_gc *gc, const struct ntos_rect *r);
static inline void ntos_gc_restore_clip(struct ntos_gc *gc, struct ntos_rect old) { gc->clip = old; }

/* ---- dirty rectangles ---- */
#define NTOS_DIRTY_MAX 8
struct ntos_dirty { struct ntos_rect r[NTOS_DIRTY_MAX + 1]; int n; };   /* +1 scratch slot */
void ntos_dirty_clear(struct ntos_dirty *d);
/* Adds r, merging with overlapping rects; if the list is full, merges the cheapest pair. */
void ntos_dirty_add(struct ntos_dirty *d, const struct ntos_rect *r);

/* ---- primitives (all clipped; alpha-aware) ---- */
void ntos_put_pixel(struct ntos_gc *gc, int x, int y, ntos_color c);
void ntos_fill_rect(struct ntos_gc *gc, const struct ntos_rect *r, ntos_color c);
void ntos_hline(struct ntos_gc *gc, int x, int y, int len, ntos_color c);
void ntos_vline(struct ntos_gc *gc, int x, int y, int len, ntos_color c);
void ntos_rect_outline(struct ntos_gc *gc, const struct ntos_rect *r, ntos_color c);   /* 1 px */
void ntos_line(struct ntos_gc *gc, int x0, int y0, int x1, int y1, ntos_color c);      /* Bresenham */
void ntos_line_aa(struct ntos_gc *gc, int x0, int y0, int x1, int y1, ntos_color c);   /* Wu, 1 px wide */
void ntos_gradient_v(struct ntos_gc *gc, const struct ntos_rect *r, ntos_color top, ntos_color bottom);
void ntos_gradient_h(struct ntos_gc *gc, const struct ntos_rect *r, ntos_color left, ntos_color right);

/* Anti-aliased rounded rectangle: fill inside, 1 px border on the outer edge.
 * Either colour with alpha 0 is skipped. radius is clamped to min(w,h)/2. */
void ntos_round_rect(struct ntos_gc *gc, const struct ntos_rect *r, int radius,
                     ntos_color fill, ntos_color border);
/* Only the top (or bottom) corners rounded: for title bars and tab strips. */
void ntos_round_rect_top(struct ntos_gc *gc, const struct ntos_rect *r, int radius, ntos_color fill);

/* Soft drop shadow of box r offset by (dx,dy), blurred over `blur` px each side
 * (separable smoothstep falloff, no buffers). color alpha = peak opacity.
 * Pixels inside `exclude` (usually the window itself) are skipped; may be NULL. */
void ntos_shadow(struct ntos_gc *gc, const struct ntos_rect *r, int blur, int dx, int dy,
                 ntos_color color, const struct ntos_rect *exclude);

/* ---- polygons ---- */
/* Several closed contours, points as int16 x,y pairs; filled with the even-odd rule. */
struct ntos_poly { const int16_t *pts; const uint16_t *counts; int ncontours; };
/* Anti-aliased fill. Design units map to the screen as  x_px = (tx + px * scale16 / 256) / 256,
 * i.e. tx is the screen offset in 1/256 px and scale16 is 16.16 fixed pixels per design unit.
 * 16 sub-scanlines with exact horizontal coverage; at most NTOS_POLY_MAX_PTS points in total. */
#define NTOS_POLY_MAX_PTS 320
void ntos_fill_polygon(struct ntos_gc *gc, const struct ntos_poly *poly, int32_t tx, int32_t ty,
                       int32_t scale16, ntos_color c);

/* ---- surfaces ---- */
/* Copy src (or sub-rect sr, NULL = all) to (x,y), ignoring alpha. */
void ntos_blit(struct ntos_gc *gc, int x, int y, const struct ntos_surface *src, const struct ntos_rect *sr);
/* Same but blends using the source's alpha scaled by opacity (0..255). */
void ntos_blit_alpha(struct ntos_gc *gc, int x, int y, const struct ntos_surface *src,
                     const struct ntos_rect *sr, uint32_t opacity);
/* Nearest-neighbour scale of sr (NULL = all of src) into dst rect, alpha-blended. */
void ntos_blit_scaled(struct ntos_gc *gc, const struct ntos_rect *dst, const struct ntos_surface *src,
                      const struct ntos_rect *sr);

#endif
