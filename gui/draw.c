/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "draw.h"

/* ------------------------------------------------------------------ helpers */

uint32_t ntos_lerp_color(uint32_t c0, uint32_t c1, uint32_t t)
{
    uint32_t out = 0;
    if (t > 256) t = 256;
    for (int sh = 0; sh < 32; sh += 8) {
        uint32_t a = c0 >> sh & 255, b = c1 >> sh & 255;
        out |= ((a * (256 - t) + b * t + 128) >> 8 & 255) << sh;
    }
    return out;
}

bool ntos_rect_intersect(const struct ntos_rect *a, const struct ntos_rect *b, struct ntos_rect *out)
{
    int x0 = a->x > b->x ? a->x : b->x;
    int y0 = a->y > b->y ? a->y : b->y;
    int x1 = a->x + a->w < b->x + b->w ? a->x + a->w : b->x + b->w;
    int y1 = a->y + a->h < b->y + b->h ? a->y + a->h : b->y + b->h;
    if (x1 <= x0 || y1 <= y0) {
        out->x = out->y = out->w = out->h = 0;
        return false;
    }
    out->x = x0; out->y = y0; out->w = x1 - x0; out->h = y1 - y0;
    return true;
}

struct ntos_rect ntos_rect_union(const struct ntos_rect *a, const struct ntos_rect *b)
{
    if (ntos_rect_empty(a)) return *b;
    if (ntos_rect_empty(b)) return *a;
    int x0 = a->x < b->x ? a->x : b->x, y0 = a->y < b->y ? a->y : b->y;
    int x1 = a->x + a->w > b->x + b->w ? a->x + a->w : b->x + b->w;
    int y1 = a->y + a->h > b->y + b->h ? a->y + a->h : b->y + b->h;
    return ntos_rect_make(x0, y0, x1 - x0, y1 - y0);
}

void ntos_gc_init(struct ntos_gc *gc, struct ntos_surface *surf)
{
    gc->surf = surf;
    gc->clip = ntos_rect_make(0, 0, surf->width, surf->height);
}

void ntos_gc_set_clip(struct ntos_gc *gc, const struct ntos_rect *r)
{
    struct ntos_rect full = ntos_rect_make(0, 0, gc->surf->width, gc->surf->height);
    ntos_rect_intersect(r, &full, &gc->clip);
}

struct ntos_rect ntos_gc_push_clip(struct ntos_gc *gc, const struct ntos_rect *r)
{
    struct ntos_rect old = gc->clip;
    ntos_rect_intersect(&old, r, &gc->clip);
    return old;
}

/* ------------------------------------------------------------------ dirty list */

void ntos_dirty_clear(struct ntos_dirty *d) { d->n = 0; }

void ntos_dirty_add(struct ntos_dirty *d, const struct ntos_rect *rin)
{
    struct ntos_rect r = *rin;
    if (ntos_rect_empty(&r))
        return;
    /* absorb everything that overlaps or touches r */
    for (int i = 0; i < d->n; ) {
        struct ntos_rect t;
        struct ntos_rect g = ntos_rect_make(d->r[i].x - 1, d->r[i].y - 1, d->r[i].w + 2, d->r[i].h + 2);
        if (ntos_rect_intersect(&g, &r, &t)) {
            r = ntos_rect_union(&r, &d->r[i]);
            d->r[i] = d->r[--d->n];
            i = 0;
        } else {
            i++;
        }
    }
    if (d->n == NTOS_DIRTY_MAX) {
        /* merge the pair whose union wastes the least area */
        int bi = 0, bj = 0;
        long long best = (long long)(~0ULL >> 1);
        d->r[d->n] = r;
        for (int i = 0; i <= d->n; i++)
            for (int j = i + 1; j <= d->n; j++) {
                struct ntos_rect u = ntos_rect_union(&d->r[i], &d->r[j]);
                long long waste = (long long)u.w * u.h - (long long)d->r[i].w * d->r[i].h - (long long)d->r[j].w * d->r[j].h;
                if (waste < best) { best = waste; bi = i; bj = j; }
            }
        d->r[bi] = ntos_rect_union(&d->r[bi], &d->r[bj]);
        d->r[bj] = d->r[d->n];
        return;
    }
    d->r[d->n++] = r;
}

/* ------------------------------------------------------------------ primitives */

static inline uint32_t *px_at(struct ntos_gc *gc, int x, int y)
{
    return gc->surf->pixels + (size_t)y * gc->surf->stride + x;
}

static inline bool in_clip(const struct ntos_gc *gc, int x, int y)
{
    return x >= gc->clip.x && y >= gc->clip.y && x < gc->clip.x + gc->clip.w && y < gc->clip.y + gc->clip.h;
}

/* plot with explicit coverage (0..255) multiplied by colour alpha */
static inline void plot_cov(struct ntos_gc *gc, int x, int y, ntos_color c, uint32_t cov)
{
    if (!in_clip(gc, x, y))
        return;
    uint32_t a = (c >> 24) * cov / 255;
    if (a) {
        uint32_t *p = px_at(gc, x, y);
        *p = ntos_blend(*p, c, a);
    }
}

void ntos_put_pixel(struct ntos_gc *gc, int x, int y, ntos_color c)
{
    plot_cov(gc, x, y, c, 255);
}

void ntos_fill_rect(struct ntos_gc *gc, const struct ntos_rect *r, ntos_color c)
{
    struct ntos_rect t;
    uint32_t a = c >> 24;
    if (!a || !ntos_rect_intersect(r, &gc->clip, &t))
        return;
    for (int y = 0; y < t.h; y++) {
        uint32_t *p = px_at(gc, t.x, t.y + y);
        if (a == 255) {
            for (int x = 0; x < t.w; x++) p[x] = c;
        } else {
            for (int x = 0; x < t.w; x++) p[x] = ntos_blend(p[x], c, a);
        }
    }
}

void ntos_hline(struct ntos_gc *gc, int x, int y, int len, ntos_color c)
{
    struct ntos_rect r = ntos_rect_make(x, y, len, 1);
    ntos_fill_rect(gc, &r, c);
}

void ntos_vline(struct ntos_gc *gc, int x, int y, int len, ntos_color c)
{
    struct ntos_rect r = ntos_rect_make(x, y, 1, len);
    ntos_fill_rect(gc, &r, c);
}

void ntos_rect_outline(struct ntos_gc *gc, const struct ntos_rect *r, ntos_color c)
{
    if (ntos_rect_empty(r)) return;
    ntos_hline(gc, r->x, r->y, r->w, c);
    if (r->h > 1) ntos_hline(gc, r->x, r->y + r->h - 1, r->w, c);
    if (r->h > 2) {
        ntos_vline(gc, r->x, r->y + 1, r->h - 2, c);
        if (r->w > 1) ntos_vline(gc, r->x + r->w - 1, r->y + 1, r->h - 2, c);
    }
}

void ntos_line(struct ntos_gc *gc, int x0, int y0, int x1, int y1, ntos_color c)
{
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;   /* dy <= 0 */
    int err = dx + dy;
    for (;;) {
        plot_cov(gc, x0, y0, c, 255);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void ntos_line_aa(struct ntos_gc *gc, int x0, int y0, int x1, int y1, ntos_color c)
{
    /* Xiaolin Wu, 16.16 fixed point. Endpoints are pixel centres. */
    bool steep = (y1 > y0 ? y1 - y0 : y0 - y1) > (x1 > x0 ? x1 - x0 : x0 - x1);
    int t;
    if (steep) { t = x0; x0 = y0; y0 = t; t = x1; x1 = y1; y1 = t; }
    if (x0 > x1) { t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
    int dx = x1 - x0, dy = y1 - y0;
    long grad = dx ? ((long)dy * 65536) / dx : 0;
    long y = (long)y0 * 65536;
    for (int x = x0; x <= x1; x++, y += grad) {
        int yi = (int)(y >> 16);
        if (y < 0 && (y & 0xFFFF)) yi = (int)((y >> 16));   /* arithmetic shift = floor */
        uint32_t f = (uint32_t)(y & 0xFFFF) >> 8;           /* 0..255 */
        if (steep) {
            plot_cov(gc, yi, x, c, 255 - f);
            plot_cov(gc, yi + 1, x, c, f);
        } else {
            plot_cov(gc, x, yi, c, 255 - f);
            plot_cov(gc, x, yi + 1, c, f);
        }
    }
}

void ntos_gradient_v(struct ntos_gc *gc, const struct ntos_rect *r, ntos_color top, ntos_color bottom)
{
    struct ntos_rect t;
    if (!ntos_rect_intersect(r, &gc->clip, &t)) return;
    int den = r->h > 1 ? r->h - 1 : 1;
    for (int y = t.y; y < t.y + t.h; y++) {
        struct ntos_rect row = ntos_rect_make(t.x, y, t.w, 1);
        ntos_fill_rect(gc, &row, ntos_lerp_color(top, bottom, (uint32_t)((y - r->y) * 256 / den)));
    }
}

void ntos_gradient_h(struct ntos_gc *gc, const struct ntos_rect *r, ntos_color left, ntos_color right)
{
    struct ntos_rect t;
    if (!ntos_rect_intersect(r, &gc->clip, &t)) return;
    int den = r->w > 1 ? r->w - 1 : 1;
    for (int x = t.x; x < t.x + t.w; x++) {
        struct ntos_rect col = ntos_rect_make(x, t.y, 1, t.h);
        ntos_fill_rect(gc, &col, ntos_lerp_color(left, right, (uint32_t)((x - r->x) * 256 / den)));
    }
}

/* ------------------------------------------------------------------ rounded rects */

static uint32_t isqrt32(uint32_t v)
{
    uint32_t r = 0, bit = 1u << 30;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

/* Coverage (0..64) of a pixel at (dx,dy) 1/64-px offset from the circle centre. */
static inline int circle_cov(int d64, int radius64)
{
    int v = radius64 - d64 + 32;
    return v < 0 ? 0 : v > 64 ? 64 : v;
}

/* Paint one corner pixel. (i,j) = distance in px from the arc centre to the pixel's
 * near edge on each axis (0 = the pixel adjacent to the centre line). */
static void corner_px(struct ntos_gc *gc, int px, int py, int ox, int oy, int r,
                      ntos_color fill, ntos_color border, bool hasF, bool hasB)
{
    /* ox,oy: pixel-centre offset from arc centre in 1/64 px */
    int d = (int)isqrt32((uint32_t)(ox * ox + oy * oy));
    int co = circle_cov(d, r * 64);
    if (!co || !in_clip(gc, px, py))
        return;
    int ci = hasB ? circle_cov(d, (r - 1) * 64) : co;
    uint32_t wf = hasF ? (uint32_t)ci * (fill >> 24) : 0;
    uint32_t wb = hasB ? (uint32_t)(co - ci) * (border >> 24) : 0;
    uint32_t wt = wf + wb;
    if (!wt) return;
    uint32_t col;
    if (!wb) col = fill;
    else if (!wf) col = border;
    else col = ntos_lerp_color(border, fill, wf * 256 / wt);
    uint32_t a = wt / 64;
    if (a > 255) a = 255;
    uint32_t *p = px_at(gc, px, py);
    *p = ntos_blend(*p, col, a);
}

static void rr_core(struct ntos_gc *gc, const struct ntos_rect *rc, int r, bool round_top,
                    bool round_bot, ntos_color fill, ntos_color border)
{
    struct ntos_rect t;
    if (ntos_rect_empty(rc) || !ntos_rect_intersect(rc, &gc->clip, &t))
        return;
    bool hasF = (fill >> 24) != 0, hasB = (border >> 24) != 0;
    int x = rc->x, y = rc->y, w = rc->w, h = rc->h;
    int rt = round_top ? r : 0, rb = round_bot ? r : 0;
    struct ntos_rect q;

    /* straight edges and interior, split in three horizontal zones */
    /* top zone: rows [y, y+rt), columns [x+rt, x+w-rt) ; corners handled below */
    for (int zone = 0; zone < 3; zone++) {
        int zy, zh, inset;
        if (zone == 0)      { zy = y;           zh = rt;                 inset = rt; }
        else if (zone == 1) { zy = y + rt;      zh = h - rt - rb;        inset = 0;  }
        else                { zy = y + h - rb;  zh = rb;                 inset = rb; }
        if (zh <= 0) continue;
        int zx = x + inset, zw = w - 2 * inset;
        if (zw <= 0) continue;
        for (int row = 0; row < zh; row++) {
            int yy = zy + row;
            if (yy < gc->clip.y || yy >= gc->clip.y + gc->clip.h) continue;
            bool edge_row = hasB && (yy == y || yy == y + h - 1);
            if (edge_row) {
                q = ntos_rect_make(zx, yy, zw, 1);
                ntos_fill_rect(gc, &q, border);
            } else if (hasB && inset == 0) {
                q = ntos_rect_make(zx, yy, 1, 1);
                ntos_fill_rect(gc, &q, border);
                q = ntos_rect_make(zx + zw - 1, yy, 1, 1);
                ntos_fill_rect(gc, &q, border);
                q = ntos_rect_make(zx + 1, yy, zw - 2, 1);
                if (hasF) ntos_fill_rect(gc, &q, fill);
            } else if (hasF) {
                q = ntos_rect_make(zx, yy, zw, 1);
                ntos_fill_rect(gc, &q, fill);
            }
        }
    }
    /* straight vertical border segments inside rounded zones: left/right columns of
     * rows covered by corner blocks are handled by corner_px (they are part of the arc). */

    /* corners */
    for (int c = 0; c < 4; c++) {
        bool top = c < 2, left = (c & 1) == 0;
        int rr = top ? rt : rb;
        if (rr <= 0) continue;
        int bx = left ? x : x + w - rr;
        int by = top ? y : y + h - rr;
        if (bx + rr <= gc->clip.x || bx >= gc->clip.x + gc->clip.w ||
            by + rr <= gc->clip.y || by >= gc->clip.y + gc->clip.h)
            continue;
        for (int j = 0; j < rr; j++)
            for (int i = 0; i < rr; i++) {
                int ox = left ? (rr - i) * 64 - 32 : i * 64 + 32;
                int oy = top ? (rr - j) * 64 - 32 : j * 64 + 32;
                corner_px(gc, bx + i, by + j, ox, oy, rr, fill, border, hasF, hasB);
            }
    }
}

void ntos_round_rect(struct ntos_gc *gc, const struct ntos_rect *rc, int radius,
                     ntos_color fill, ntos_color border)
{
    int m = (rc->w < rc->h ? rc->w : rc->h) / 2;
    if (radius > m) radius = m;
    if (radius < 0) radius = 0;
    rr_core(gc, rc, radius, true, true, fill, border);
}

void ntos_round_rect_top(struct ntos_gc *gc, const struct ntos_rect *rc, int radius, ntos_color fill)
{
    int m = (rc->w < rc->h ? rc->w : rc->h) / 2;
    if (radius > m) radius = m;
    rr_core(gc, rc, radius < 0 ? 0 : radius, true, false, fill, 0);
}

/* ------------------------------------------------------------------ shadow */

/* smoothstep ramp: signed distance t (in 1/2 px) from the edge, inside positive */
static inline uint32_t ramp(int t2, int blur, uint32_t inv)
{
    int v = t2 + 2 * blur;
    if (v <= 0) return 0;
    if (v >= 4 * blur) return 256;
    uint32_t s = ((uint32_t)v * inv) >> 16;          /* 0..256 */
    return (s * s * (768 - 2 * s)) >> 16;            /* 0..256 */
}

void ntos_shadow(struct ntos_gc *gc, const struct ntos_rect *r, int blur, int dx, int dy,
                 ntos_color color, const struct ntos_rect *exclude)
{
    uint32_t A = color >> 24;
    if (!A || blur <= 0 || ntos_rect_empty(r)) {
        if (A && blur <= 0 && !ntos_rect_empty(r)) {
            struct ntos_rect b = ntos_rect_make(r->x + dx, r->y + dy, r->w, r->h);
            ntos_fill_rect(gc, &b, color);
        }
        return;
    }
    int x0 = r->x + dx, y0 = r->y + dy, x1 = x0 + r->w, y1 = y0 + r->h;
    struct ntos_rect ext = ntos_rect_make(x0 - blur, y0 - blur, r->w + 2 * blur, r->h + 2 * blur), t;
    if (!ntos_rect_intersect(&ext, &gc->clip, &t))
        return;
    uint32_t inv = (256u << 16) / (4 * blur);
    int lo = x0 + blur, hi = x1 - blur;   /* columns in [lo,hi) have full horizontal weight */
    for (int y = t.y; y < t.y + t.h; y++) {
        uint32_t ey = ramp(2 * (y - y0) + 1, blur, inv) * ramp(2 * (y1 - y) - 1, blur, inv) >> 8;
        if (!ey) continue;
        uint32_t ay = A * ey;                       /* peak alpha * 256 */
        int xa = t.x, xb = t.x + t.w;
        int seg[2][2] = { { xa, xb }, { 0, 0 } };
        if (exclude && y >= exclude->y && y < exclude->y + exclude->h) {
            int e0 = exclude->x, e1 = exclude->x + exclude->w;
            seg[0][1] = e0 < xb ? e0 : xb;
            seg[1][0] = e1 > xa ? e1 : xa; seg[1][1] = xb;
        }
        uint32_t *row = px_at(gc, 0, y);
        for (int s = 0; s < 2; s++)
            for (int x = seg[s][0]; x < seg[s][1]; x++) {
                uint32_t ex = 256;
                if (!(lo < hi && x >= lo && x < hi))
                    ex = ramp(2 * (x - x0) + 1, blur, inv) * ramp(2 * (x1 - x) - 1, blur, inv) >> 8;
                uint32_t a = (ay * ex) >> 16;
                if (a) row[x] = ntos_blend(row[x], color, a > 255 ? 255 : a);
            }
    }
}

/* ------------------------------------------------------------------ polygons */

#define POLY_SUB   16                 /* sub-scanlines per pixel row */
#define POLY_CHUNK 1024               /* pixels per accumulation pass */
#define POLY_XINGS 64

void ntos_fill_polygon(struct ntos_gc *gc, const struct ntos_poly *poly, int32_t tx, int32_t ty,
                       int32_t scale16, ntos_color c)
{
    int32_t px[NTOS_POLY_MAX_PTS], py[NTOS_POLY_MAX_PTS];     /* transformed, 24.8 */
    uint16_t cnt[64];
    int n = 0, total = 0;
    uint32_t ca = c >> 24;
    if (!ca || poly->ncontours > 64) return;
    for (int i = 0; i < poly->ncontours; i++) {
        cnt[i] = poly->counts[i];
        total += cnt[i];
    }
    if (total > NTOS_POLY_MAX_PTS) return;
    int32_t minx = 0x7FFFFFFF, miny = 0x7FFFFFFF, maxx = -0x7FFFFFFF, maxy = -0x7FFFFFFF;
    for (; n < total; n++) {
        px[n] = tx + (int32_t)(((int64_t)poly->pts[2 * n] * scale16) >> 8);
        py[n] = ty + (int32_t)(((int64_t)poly->pts[2 * n + 1] * scale16) >> 8);
        if (px[n] < minx) minx = px[n];
        if (px[n] > maxx) maxx = px[n];
        if (py[n] < miny) miny = py[n];
        if (py[n] > maxy) maxy = py[n];
    }
    if (!total) return;
    struct ntos_rect bb = ntos_rect_make(minx >> 8, miny >> 8, (maxx >> 8) - (minx >> 8) + 1, (maxy >> 8) - (miny >> 8) + 1), t;
    if (!ntos_rect_intersect(&bb, &gc->clip, &t)) return;

    for (int cx0 = t.x; cx0 < t.x + t.w; cx0 += POLY_CHUNK) {
        int cw = t.x + t.w - cx0 < POLY_CHUNK ? t.x + t.w - cx0 : POLY_CHUNK;
        int32_t lo = cx0 * 256, hi = (cx0 + cw) * 256;
        uint16_t acc[POLY_CHUNK];
        for (int y = t.y; y < t.y + t.h; y++) {
            memset(acc, 0, (size_t)cw * sizeof acc[0]);
            int any = 0;
            for (int k = 0; k < POLY_SUB; k++) {
                int32_t ys = y * 256 + k * (256 / POLY_SUB) + (256 / POLY_SUB) / 2;
                int32_t xs[POLY_XINGS];
                int nx = 0, base = 0;
                for (int ci = 0; ci < poly->ncontours; ci++) {
                    for (int i = 0; i < cnt[ci]; i++) {
                        int a = base + i, b = base + (i + 1 == cnt[ci] ? 0 : i + 1);
                        int32_t y0 = py[a], y1 = py[b];
                        if (y0 == y1 || (ys < (y0 < y1 ? y0 : y1)) || ys >= (y0 < y1 ? y1 : y0)) continue;
                        if (nx < POLY_XINGS)
                            xs[nx++] = px[a] + (int32_t)(((int64_t)(ys - y0) * (px[b] - px[a])) / (y1 - y0));
                    }
                    base += cnt[ci];
                }
                for (int i = 1; i < nx; i++) {                       /* insertion sort */
                    int32_t v = xs[i]; int j = i - 1;
                    while (j >= 0 && xs[j] > v) { xs[j + 1] = xs[j]; j--; }
                    xs[j + 1] = v;
                }
                for (int i = 0; i + 1 < nx; i += 2) {                /* even-odd spans */
                    int32_t xa = xs[i] < lo ? lo : xs[i], xb = xs[i + 1] > hi ? hi : xs[i + 1];
                    if (xb <= xa) continue;
                    any = 1;
                    xa -= lo; xb -= lo;
                    int ia = xa >> 8, ib = xb >> 8;
                    if (ia == ib) { acc[ia] = (uint16_t)(acc[ia] + (xb - xa)); continue; }
                    acc[ia] = (uint16_t)(acc[ia] + 256 - (xa & 255));
                    for (int p = ia + 1; p < ib; p++) acc[p] = (uint16_t)(acc[p] + 256);
                    if (ib < cw) acc[ib] = (uint16_t)(acc[ib] + (xb & 255));
                }
            }
            if (!any) continue;
            uint32_t *row = px_at(gc, cx0, y);
            for (int x = 0; x < cw; x++) {
                if (!acc[x]) continue;
                uint32_t a = acc[x] >= 256 * POLY_SUB ? 255 : (uint32_t)acc[x] * 255 / (256 * POLY_SUB);
                a = a * ca / 255;
                if (a) row[x] = ntos_blend(row[x], c, a);
            }
        }
    }
}

/* ------------------------------------------------------------------ blits */

static bool blit_clip(struct ntos_gc *gc, int *x, int *y, const struct ntos_surface *src,
                      const struct ntos_rect *sr, struct ntos_rect *s)
{
    struct ntos_rect full = ntos_rect_make(0, 0, src->width, src->height);
    if (sr) { if (!ntos_rect_intersect(sr, &full, s)) return false; } else *s = full;
    /* position of s's origin in the destination (account for sr clipped on the left/top) */
    int dx = *x + (s->x - (sr ? sr->x : 0)), dy = *y + (s->y - (sr ? sr->y : 0));
    struct ntos_rect d = ntos_rect_make(dx, dy, s->w, s->h), c;
    if (!ntos_rect_intersect(&d, &gc->clip, &c)) return false;
    s->x += c.x - dx; s->y += c.y - dy; s->w = c.w; s->h = c.h;
    *x = c.x; *y = c.y;
    return true;
}

void ntos_blit(struct ntos_gc *gc, int x, int y, const struct ntos_surface *src, const struct ntos_rect *sr)
{
    struct ntos_rect s;
    if (!blit_clip(gc, &x, &y, src, sr, &s)) return;
    for (int j = 0; j < s.h; j++) {
        const uint32_t *sp = src->pixels + (size_t)(s.y + j) * src->stride + s.x;
        uint32_t *dp = px_at(gc, x, y + j);
        /* overlap-safe when src and dst are the same surface (scroll) */
        memmove(dp, sp, (size_t)s.w * 4);
    }
}

void ntos_blit_alpha(struct ntos_gc *gc, int x, int y, const struct ntos_surface *src,
                     const struct ntos_rect *sr, uint32_t opacity)
{
    struct ntos_rect s;
    if (opacity > 255) opacity = 255;
    if (!opacity || !blit_clip(gc, &x, &y, src, sr, &s)) return;
    for (int j = 0; j < s.h; j++) {
        const uint32_t *sp = src->pixels + (size_t)(s.y + j) * src->stride + s.x;
        uint32_t *dp = px_at(gc, x, y + j);
        for (int i = 0; i < s.w; i++) {
            uint32_t a = sp[i] >> 24;
            if (opacity != 255) a = a * opacity / 255;
            if (a) dp[i] = ntos_blend(dp[i], sp[i], a);
        }
    }
}

void ntos_blit_scaled(struct ntos_gc *gc, const struct ntos_rect *dst, const struct ntos_surface *src,
                      const struct ntos_rect *srin)
{
    struct ntos_rect full = ntos_rect_make(0, 0, src->width, src->height), sr, c;
    if (ntos_rect_empty(dst) || !ntos_rect_intersect(srin ? srin : &full, &full, &sr) ||
        !ntos_rect_intersect(dst, &gc->clip, &c))
        return;
    uint32_t fx = ((uint32_t)sr.w << 16) / (uint32_t)dst->w, fy = ((uint32_t)sr.h << 16) / (uint32_t)dst->h;
    for (int y = c.y; y < c.y + c.h; y++) {
        int sy = sr.y + (int)((((uint32_t)(y - dst->y) * 2 + 1) * fy) >> 17);
        const uint32_t *sp = src->pixels + (size_t)sy * src->stride;
        uint32_t *dp = px_at(gc, 0, y);
        for (int x = c.x; x < c.x + c.w; x++) {
            uint32_t p = sp[sr.x + (int)((((uint32_t)(x - dst->x) * 2 + 1) * fx) >> 17)];
            uint32_t a = p >> 24;
            dp[x] = a == 255 ? p : ntos_blend(dp[x], p, a);
        }
    }
}
