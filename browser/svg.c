/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "svg.h"
#include "gradient.h"
#include "css.h"
#include "mem.h"
#include "../gui/font.h"
#include <stdio.h>
#include <string.h>

typedef int32_t fx;                                      /* 16.16 */
struct xf { int64_t a, b, c, d, e, f; };                 /* affine: X = a x + c y + e, Y = b x + d y + f (16.16) */
struct pt { int32_t x, y; };
struct paint { uint32_t fill, stroke, cur; fx sw; int op, fop, sop; const struct b_node *fg, *sg; };    /* colours 0 = none; opacities 0..255; fg: the gradient element fill="url(#id)" names */

#define MAXPTS 1024
#define MAXSUB 48
static struct pt pts[MAXPTS];
static struct { int first, n, closed; } subs[MAXSUB];
static int npts, nsubs;

/* Work limits for one b_svg_paint call: a hostile file (a million paths, a <use> chain that fans out, huge gradient rects) draws what fits and no more. */
#define SVG_MAX_ELEMS 6000
#define SVG_MAX_POLYS 12000
#define SVG_MAX_PIXELS (16 << 20)                                 /* polygon bounding-box pixels filled, summed */
static int elem_budget = SVG_MAX_ELEMS, poly_budget = SVG_MAX_POLYS, px_budget = SVG_MAX_PIXELS;           /* shared by every SVG of one b_paint pass */

void b_svg_frame_begin(void) { elem_budget = SVG_MAX_ELEMS; poly_budget = SVG_MAX_POLYS; px_budget = SVG_MAX_PIXELS; }

static int isqrt64(uint64_t v)
{
    uint64_t r = 0, bit = 1ull << 62;
    while (bit > v) bit >>= 2;
    while (bit) { if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; } else r >>= 1; bit >>= 2; }
    return (int)r;
}

/* ---- numbers and attributes ---------------------------------------------------------------------------------- */
static const char *skipws(const char *p) { while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n' || *p == '\r') p++; return p; }

static int pnum(const char **pp, fx *out)
{
    const char *p = skipws(*pp);
    int neg = 0;
    int64_t v = 0, f = 0, fd = 1;
    if (*p == '-' || *p == '+') neg = *p++ == '-';
    if (!((*p >= '0' && *p <= '9') || *p == '.')) return 0;
    while (*p >= '0' && *p <= '9') { if (v < 30000) v = v * 10 + (*p - '0'); p++; }
    if (*p == '.') { p++; while (*p >= '0' && *p <= '9') { if (fd < 100000) { f = f * 10 + (*p - '0'); fd *= 10; } p++; } }
    int64_t r = (v << 16) + (f << 16) / fd;
    if (*p == 'e' && (p[1] == '-' || (p[1] >= '0' && p[1] <= '9'))) {            /* e-5 style exponents: tiny numbers */
        int en = p[1] == '-'; p += 1 + en;
        int ev = 0;
        while (*p >= '0' && *p <= '9') { if (ev < 1000) ev = ev * 10 + (*p - '0'); p++; }
        for (; ev > 0 && ev < 8; ev--) r = en ? r / 10 : r * 10;
    }
    *out = (fx)(neg ? -r : r);
    *pp = p;
    return 1;
}
static fx plen(const char *s, fx def)                                            /* "12", "12px", "50%" (the % sign is ignored) */
{
    fx v;
    const char *p = s;
    return s && pnum(&p, &v) ? v : def;
}

/* attribute or style="name:value" declaration */
static const char *prop(const struct b_node *n, const char *name, char *buf, size_t cap)
{
    const char *st = b_attr(n, "style");
    size_t nl = strlen(name);
    for (; st && *st; st++) {
        if ((st == b_attr(n, "style") || st[-1] == ';' || st[-1] == ' ') && !strncmp(st, name, nl)) {
            const char *q = st + nl;
            while (*q == ' ') q++;
            if (*q != ':') continue;
            q++;
            while (*q == ' ') q++;
            size_t k = 0;
            while (q[k] && q[k] != ';' && k + 1 < cap) { buf[k] = q[k]; k++; }
            while (k && buf[k - 1] == ' ') k--;
            buf[k] = 0;
            return buf;
        }
    }
    return b_attr(n, name);
}

static int color_of(const char *v, const struct paint *ps, uint32_t *out)       /* returns 1 if the property was understood */
{
    if (!v) return 0;
    if (b_strneq_ci(v, "none", 4) || b_strneq_ci(v, "transparent", 11)) { *out = 0; return 1; }
    if (b_strneq_ci(v, "currentcolor", 12)) { *out = ps->cur; return 1; }
    if (b_strneq_ci(v, "url(", 4)) { *out = 0; return 1; }
    return b_parse_color(v, strlen(v), out) ? (*out ? 1 : 1) : 0;
}

static const struct b_node *svg_root;
static const struct b_node *find_id(const struct b_node *n, const char *id);

static void read_paint(const struct b_node *n, struct paint *ps)
{
    char buf[80];
    const char *v;
    uint32_t c;
    if ((v = prop(n, "fill", buf, sizeof buf))) {
        if (!strncmp(v, "url(#", 5)) {                                            /* a gradient in <defs> */
            char id[40];
            size_t k = 0;
            for (const char *q = v + 5; *q && *q != ')' && *q != '\'' && *q != '"' && k + 1 < sizeof id; q++) id[k++] = *q;
            id[k] = 0;
            const struct b_node *g = svg_root ? find_id(svg_root, id) : 0;
            if (g && g->name && (!strcmp(g->name, "lineargradient") || !strcmp(g->name, "radialgradient"))) { ps->fg = g; ps->fill = NTOS_ARGB(255, 0, 0, 0); }
            else { ps->fg = 0; ps->fill = 0; }
        } else if (color_of(v, ps, &c)) { ps->fill = c; ps->fg = 0; }
    }
    if ((v = prop(n, "stroke", buf, sizeof buf))) {
        if (!strncmp(v, "url(#", 5)) {
            char id[40];
            size_t k = 0;
            for (const char *q = v + 5; *q && *q != ')' && *q != 39 && *q != '"' && k + 1 < sizeof id; q++) id[k++] = *q;
            id[k] = 0;
            const struct b_node *g = svg_root ? find_id(svg_root, id) : 0;
            if (g && g->name && (!strcmp(g->name, "lineargradient") || !strcmp(g->name, "radialgradient"))) { ps->sg = g; ps->stroke = NTOS_ARGB(255, 0, 0, 0); }
            else { ps->sg = 0; ps->stroke = 0; }
        } else if (color_of(v, ps, &c)) { ps->stroke = c; ps->sg = 0; }
    }
    if ((v = prop(n, "stroke-width", buf, sizeof buf))) ps->sw = plen(v, ps->sw);
    if ((v = prop(n, "opacity", buf, sizeof buf))) { fx o = plen(v, 65536); ps->op = ps->op * (o < 0 ? 0 : o > 65536 ? 256 : (o >> 8)) >> 8; }
    if ((v = prop(n, "fill-opacity", buf, sizeof buf))) { fx o = plen(v, 65536); ps->fop = o < 0 ? 0 : o > 65536 ? 255 : (o >> 8); if (ps->fop > 255) ps->fop = 255; }
    if ((v = prop(n, "stroke-opacity", buf, sizeof buf))) { fx o = plen(v, 65536); ps->sop = o < 0 ? 0 : o > 65536 ? 255 : (o >> 8); if (ps->sop > 255) ps->sop = 255; }
}
static uint32_t with_op(uint32_t c, int a, int b)
{
    uint32_t al = (c >> 24) * (uint32_t)a / 255 * (uint32_t)b / 255;
    return (c & 0xffffffu) | al << 24;
}

/* ---- point buffer --------------------------------------------------------------------------------------------- */
static void sub_new(void)
{
    if (nsubs >= MAXSUB) return;
    subs[nsubs].first = npts; subs[nsubs].n = 0; subs[nsubs].closed = 0;
    nsubs++;
}
static void add_dev(int64_t x, int64_t y)
{
    if (!nsubs || npts >= MAXPTS) return;
    if (x > 2000 * 65536) x = 2000 * 65536;
    if (x < -2000 * 65536) x = -2000 * 65536;
    if (y > 2000 * 65536) y = 2000 * 65536;
    if (y < -2000 * 65536) y = -2000 * 65536;
    pts[npts].x = (int32_t)x; pts[npts].y = (int32_t)y;
    npts++; subs[nsubs - 1].n++;
}
static void add_user(const struct xf *t, fx x, fx y) { add_dev((((int64_t)x * t->a + (int64_t)y * t->c) >> 16) + t->e, (((int64_t)x * t->b + (int64_t)y * t->d) >> 16) + t->f); }
static int64_t xf_scale(const struct xf *t) { int64_t det = t->a * t->d - t->b * t->c; return isqrt64((uint64_t)(det < 0 ? -det : det)); }

static void ellipse(const struct xf *t, fx cx, fx cy, fx rx, fx ry)
{
    int64_t dr = (int64_t)(rx > ry ? rx : ry) * xf_scale(t) >> 16;
    int step = dr > 20 * 65536 ? 9 : 15;
    sub_new();
    for (int a = 0; a < 360; a += step)
        add_user(t, cx + (fx)((int64_t)rx * b_icos(a) >> 10), cy + (fx)((int64_t)ry * b_isin(a) >> 10));
    subs[nsubs - 1].closed = 1;
}

static void rrect(const struct xf *t, fx x, fx y, fx w, fx h, fx rx, fx ry)
{
    sub_new();
    if (rx > w / 2) rx = w / 2;
    if (ry > h / 2) ry = h / 2;
    if (rx <= 0 || ry <= 0) {
        add_user(t, x, y); add_user(t, x + w, y); add_user(t, x + w, y + h); add_user(t, x, y + h);
    } else {
        for (int q = 0; q < 4; q++) {                                    /* clockwise: top-left, top-right, bottom-right, bottom-left */
            int right = q == 1 || q == 2, bottom = q >= 2;
            fx ccx = right ? x + w - rx : x + rx, ccy = bottom ? y + h - ry : y + ry;
            for (int a = 0; a <= 90; a += 30) {
                int ang = 180 + 90 * q + a;
                add_user(t, ccx + (fx)((int64_t)rx * b_icos(ang) >> 10), ccy + (fx)((int64_t)ry * b_isin(ang) >> 10));
            }
        }
    }
    subs[nsubs - 1].closed = 1;
}

static void cubic(const struct xf *t, fx x0, fx y0, fx x1, fx y1, fx x2, fx y2, fx x3, fx y3)
{
    for (int i = 1; i <= 8; i++) {
        int64_t u = i * 8192, v = 65536 - u;                            /* t in 16.16 */
        int64_t b0 = v * v >> 16 * 1, b = 0; (void)b0; (void)b;
        int64_t a0 = (v * v >> 16) * v >> 16, a1 = 3 * ((v * v >> 16) * u >> 16), a2 = 3 * ((u * u >> 16) * v >> 16), a3 = (u * u >> 16) * u >> 16;
        add_user(t, (fx)((a0 * x0 + a1 * x1 + a2 * x2 + a3 * x3) >> 16), (fx)((a0 * y0 + a1 * y1 + a2 * y2 + a3 * y3) >> 16));
    }
}
static void quad(const struct xf *t, fx x0, fx y0, fx x1, fx y1, fx x2, fx y2)
{
    for (int i = 1; i <= 8; i++) {
        int64_t u = i * 8192, v = 65536 - u, a0 = v * v >> 16, a1 = 2 * (v * u >> 16), a2 = u * u >> 16;
        add_user(t, (fx)((a0 * x0 + a1 * x1 + a2 * x2) >> 16), (fx)((a0 * y0 + a1 * y1 + a2 * y2) >> 16));
    }
}

/* sin / cos x1024 of an angle in 1/16 degree */
static int icos16(int a16);
static int isin16(int a16)
{
    int d = a16 >> 4, f = a16 & 15, v = b_isin(d);
    return v + (b_isin(d + 1) - v) * f / 16;
}
static int icos16(int a16) { return isin16(a16 + 90 * 16); }
static void arc(const struct xf *t, fx x0, fx y0, fx rx, fx ry, fx rot, int large, int sweep, fx x, fx y)
{
    if (rx < 0) rx = -rx;
    if (ry < 0) ry = -ry;
    if (!rx || !ry || (x == x0 && y == y0)) { add_user(t, x, y); return; }
    int phi = (int)(rot >> 16);
    int64_t cp = b_icos(phi), sp = b_isin(phi);
    int64_t dx = (int64_t)(x0 - x) / 2, dy = (int64_t)(y0 - y) / 2;
    int64_t x1 = (cp * dx + sp * dy) >> 10, y1 = (-sp * dx + cp * dy) >> 10;
    int64_t qa = x1 * 65536 / rx, qb = y1 * 65536 / ry, s2 = (qa * qa + qb * qb) >> 16;      /* lambda, 16.16 */
    if (s2 > 65536) { int64_t k = isqrt64((uint64_t)s2 << 16); rx = (fx)(rx * k >> 16); ry = (fx)(ry * k >> 16); qa = x1 * 65536 / rx; qb = y1 * 65536 / ry; s2 = 65536; }
    if (!s2) s2 = 1;
    int64_t q = (65536 - s2) * 65536 / s2, coef = isqrt64((uint64_t)q << 16);
    if (large == sweep) coef = -coef;
    int64_t cxp = coef * (rx * y1 / ry) >> 16, cyp = -(coef * (ry * x1 / rx) >> 16);
    int64_t mx = ((int64_t)x0 + x) / 2, my = ((int64_t)y0 + y) / 2;
    int64_t cx = ((cp * cxp - sp * cyp) >> 10) + mx, cy = ((sp * cxp + cp * cyp) >> 10) + my;
    int t1 = b_iatan2((y1 - cyp) * 65536 / ry, (x1 - cxp) * 65536 / rx);
    int t2 = b_iatan2((-y1 - cyp) * 65536 / ry, (-x1 - cxp) * 65536 / rx);
    int d = t2 - t1;
    if (!sweep && d > 0) d -= 360 * 16;
    if (sweep && d < 0) d += 360 * 16;
    int n = (d < 0 ? -d : d) / (15 * 16) + 1;
    for (int i = 1; i < n; i++) {
        int a = t1 + (int)((int64_t)d * i / n);
        int64_t ex = rx * (int64_t)icos16(a) >> 10, ey = ry * (int64_t)isin16(a) >> 10;
        add_user(t, (fx)(((cp * ex - sp * ey) >> 10) + cx), (fx)(((sp * ex + cp * ey) >> 10) + cy));
    }
    add_user(t, x, y);
}

static void path(const struct xf *t, const char *d)
{
    fx cx = 0, cy = 0, sx = 0, sy = 0, a[7], lx = 0, ly = 0;                    /* lx,ly: the last control point */
    char cmd = 0, prev = 0;
    int fresh = 1;
    for (;;) {
        d = skipws(d);
        if (!*d) break;
        if ((*d >= 'a' && *d <= 'z') || (*d >= 'A' && *d <= 'Z')) cmd = *d++;
        else if (!cmd) break;
        int rel = cmd >= 'a', up = rel ? cmd - 32 : cmd;
        int na = up == 'M' || up == 'L' || up == 'T' ? 2 : up == 'H' || up == 'V' ? 1 : up == 'C' ? 6 : up == 'Q' || up == 'S' ? 4 : up == 'A' ? 7 : up == 'Z' ? 0 : -1;
        if (na < 0) break;
        if (up == 'Z') {
            if (nsubs) subs[nsubs - 1].closed = 1;
            cx = sx; cy = sy; fresh = 1; prev = 0;
            cmd = 0; d = skipws(d);
            if (!*d) break;
            continue;
        }
        int ok = 1;
        for (int i = 0; i < na && ok; i++) {
            if (up == 'A' && (i == 3 || i == 4)) {                      /* flags may be glued to what follows: "a1 1 0 01.5 2" */
                d = skipws(d);
                if (*d != '0' && *d != '1') ok = 0; else { a[i] = (*d++ - '0') << 16; }
            } else ok = pnum(&d, &a[i]);
        }
        if (!ok) break;
        fx ox = rel ? cx : 0, oy = rel ? cy : 0;
        if (up != 'M' && fresh) { sub_new(); add_user(t, cx, cy); fresh = 0; }
        char now = 0;
        switch (up) {
        case 'M': cx = a[0] + ox; cy = a[1] + oy; sx = cx; sy = cy; sub_new(); add_user(t, cx, cy); fresh = 0; cmd = rel ? 'l' : 'L'; break;
        case 'L': cx = a[0] + ox; cy = a[1] + oy; add_user(t, cx, cy); break;
        case 'H': cx = a[0] + ox; add_user(t, cx, cy); break;
        case 'V': cy = a[0] + oy; add_user(t, cx, cy); break;
        case 'C': cubic(t, cx, cy, a[0] + ox, a[1] + oy, a[2] + ox, a[3] + oy, a[4] + ox, a[5] + oy); lx = a[2] + ox; ly = a[3] + oy; cx = a[4] + ox; cy = a[5] + oy; now = 'C'; break;
        case 'S': {
            fx x1 = prev == 'C' ? 2 * cx - lx : cx, y1 = prev == 'C' ? 2 * cy - ly : cy;
            cubic(t, cx, cy, x1, y1, a[0] + ox, a[1] + oy, a[2] + ox, a[3] + oy);
            lx = a[0] + ox; ly = a[1] + oy; cx = a[2] + ox; cy = a[3] + oy; now = 'C';
            break;
        }
        case 'Q': quad(t, cx, cy, a[0] + ox, a[1] + oy, a[2] + ox, a[3] + oy); lx = a[0] + ox; ly = a[1] + oy; cx = a[2] + ox; cy = a[3] + oy; now = 'Q'; break;
        case 'T': {
            fx x1 = prev == 'Q' ? 2 * cx - lx : cx, y1 = prev == 'Q' ? 2 * cy - ly : cy;
            quad(t, cx, cy, x1, y1, a[0] + ox, a[1] + oy);
            lx = x1; ly = y1; cx = a[0] + ox; cy = a[1] + oy; now = 'Q';
            break;
        }
        case 'A': arc(t, cx, cy, a[0], a[1], a[2], a[3] != 0, a[4] != 0, a[5] + ox, a[6] + oy); cx = a[5] + ox; cy = a[6] + oy; break;
        }
        prev = now;
    }
}

static void points(const struct xf *t, const char *s, int closed)
{
    fx x, y;
    sub_new();
    while (pnum(&s, &x) && pnum(&s, &y)) add_user(t, x, y);
    if (nsubs) subs[nsubs - 1].closed = closed;
}

/* ---- drawing -------------------------------------------------------------------------------------------------- */
struct dctx { struct ntos_gc *gc; int ox, oy; };

static void fill_pts(struct dctx *dc, const int16_t *p, const uint16_t *counts, int nc, uint32_t c)
{
    int tot = 0;
    for (int i = 0; i < nc; i++) tot += counts[i];
    if (poly_budget <= 0 || px_budget <= 0 || !tot) return;
    poly_budget--;
    int mnx = 32767, mny = 32767, mxx = -32768, mxy = -32768;
    for (int i = 0; i < tot; i++) {
        if (p[2 * i] < mnx) mnx = p[2 * i];
        if (p[2 * i] > mxx) mxx = p[2 * i];
        if (p[2 * i + 1] < mny) mny = p[2 * i + 1];
        if (p[2 * i + 1] > mxy) mxy = p[2 * i + 1];
    }
    struct ntos_rect bb = ntos_rect_make(dc->ox + (mnx >> 4), dc->oy + (mny >> 4), ((mxx - mnx) >> 4) + 2, ((mxy - mny) >> 4) + 2), cl;
    if (!ntos_rect_intersect(&bb, &dc->gc->clip, &cl)) return;           /* off screen: free */
    px_budget -= cl.w * cl.h;
    struct ntos_poly poly = { p, counts, nc };
    ntos_fill_polygon(dc->gc, &poly, dc->ox * 256, dc->oy * 256, 4096, c);
}
static int16_t to16(int32_t v) { return (int16_t)(v >> 12); }          /* 16.16 px -> 1/16 px */

static void fill_all(struct dctx *dc, uint32_t c)
{
    static int16_t p16[2 * NTOS_POLY_MAX_PTS];
    static uint16_t cnt[MAXSUB];
    int tot = 0, nc = 0;
    for (int i = 0; i < nsubs; i++) if (subs[i].n >= 3) tot += subs[i].n;
    int stride = (tot + NTOS_POLY_MAX_PTS - 1) / NTOS_POLY_MAX_PTS, n = 0;
    if (stride < 1) stride = 1;
    for (int i = 0; i < nsubs; i++) {
        if (subs[i].n < 3) continue;
        int c0 = n;
        for (int k = 0; k < subs[i].n && n < NTOS_POLY_MAX_PTS; k += stride) {
            p16[2 * n] = to16(pts[subs[i].first + k].x); p16[2 * n + 1] = to16(pts[subs[i].first + k].y); n++;
        }
        if (n - c0 >= 3) cnt[nc++] = (uint16_t)(n - c0); else n = c0;
    }
    if (nc) fill_pts(dc, p16, cnt, nc, c);
}

static void stroke_all(struct dctx *dc, uint32_t c, fx sw, int64_t scale)
{
    int64_t hw = (int64_t)sw * scale >> 17;                             /* half width, 16.16 px */
    if (hw < 22000) hw = 22000;
    for (int i = 0; i < nsubs; i++) {
        int n = subs[i].n, segs = subs[i].closed ? n : n - 1;
        const struct pt *p = pts + subs[i].first;
        for (int k = 0; k < segs; k++) {
            struct pt a = p[k], b = p[(k + 1) % n];
            int64_t dx = (int64_t)b.x - a.x, dy = (int64_t)b.y - a.y;
            int len = isqrt64((uint64_t)(dx * dx + dy * dy));
            if (len < 16) continue;
            int32_t nx = (int32_t)(-dy * hw / len), ny = (int32_t)(dx * hw / len);
            int16_t q[8] = { to16(a.x + nx), to16(a.y + ny), to16(b.x + nx), to16(b.y + ny), to16(b.x - nx), to16(b.y - ny), to16(a.x - nx), to16(a.y - ny) };
            uint16_t cnt = 4;
            fill_pts(dc, q, &cnt, 1, c);
            if (hw >= 65536 && (k + 1 < segs || subs[i].closed)) {      /* round join */
                int16_t r[16];
                uint16_t rc = 8;
                for (int j = 0; j < 8; j++) {
                    r[2 * j] = to16(b.x + (int32_t)(hw * b_icos(j * 45) >> 10)); r[2 * j + 1] = to16(b.y + (int32_t)(hw * b_isin(j * 45) >> 10));
                }
                fill_pts(dc, r, &rc, 1, c);
            }
        }
    }
}

static void xf_mul(struct xf *t, const struct xf *m)                           /* t = t o m */
{
    struct xf r;
    r.a = (t->a * m->a + t->c * m->b) >> 16; r.b = (t->b * m->a + t->d * m->b) >> 16;
    r.c = (t->a * m->c + t->c * m->d) >> 16; r.d = (t->b * m->c + t->d * m->d) >> 16;
    r.e = ((t->a * m->e + t->c * m->f) >> 16) + t->e; r.f = ((t->b * m->e + t->d * m->f) >> 16) + t->f;
    *t = r;
}

static void parse_xform(const char *s, struct xf *t)
{
    while (s && *s) {
        while (*s == ' ' || *s == ',') s++;
        const char *o = strchr(s, '(');
        if (!o) return;
        fx v[6] = { 0, 0, 0, 0, 0, 0 };
        int nv = 0;
        const char *a = o + 1;
        while (nv < 6 && pnum(&a, &v[nv])) nv++;
        struct xf m = { 65536, 0, 0, 65536, 0, 0 };
        if (!strncmp(s, "translate", 9)) { m.e = v[0]; m.f = nv > 1 ? v[1] : 0; }
        else if (!strncmp(s, "scale", 5)) { m.a = v[0]; m.d = nv > 1 ? v[1] : v[0]; }
        else if (!strncmp(s, "rotate", 6)) {
            int cs = b_icos((int)(v[0] >> 16)), sn = b_isin((int)(v[0] >> 16));
            m.a = cs * 64; m.b = sn * 64; m.c = -sn * 64; m.d = cs * 64;
            if (nv >= 3) { m.e = v[1] - ((m.a * v[1] + m.c * v[2]) >> 16); m.f = v[2] - ((m.b * v[1] + m.d * v[2]) >> 16); }
        } else if (!strncmp(s, "matrix", 6) && nv == 6) { m.a = v[0]; m.b = v[1]; m.c = v[2]; m.d = v[3]; m.e = v[4]; m.f = v[5]; }
        xf_mul(t, &m);
        const char *c = strchr(o, ')');
        if (!c) return;
        s = c + 1;
    }
}

static const struct b_node *find_id(const struct b_node *n, const char *id)
{
    for (const struct b_node *e = n->first; e; e = e->next) {
        if (e->type != B_NODE_ELEMENT) continue;
        const char *v = b_attr(e, "id");
        if (v && !strcmp(v, id)) return e;
        const struct b_node *r = find_id(e, id);
        if (r) return r;
    }
    return 0;
}

static void text_node(const struct b_node *n, char *out, size_t cap, size_t *len)
{
    for (const struct b_node *e = n->first; e; e = e->next) {
        if (e->type == B_NODE_TEXT && e->text) {
            for (uint32_t i = 0; i < e->len && *len + 1 < cap; i++) {
                char c = e->text[i];
                if (c == '\n' || c == '\t' || c == '\r') c = ' ';
                if (c == ' ' && (!*len || out[*len - 1] == ' ')) continue;
                out[(*len)++] = c;
            }
        } else if (e->type == B_NODE_ELEMENT) text_node(e, out, cap, len);
    }
}

static void draw_node(struct dctx *dc, const struct b_node *n, struct xf t, struct paint ps, int depth);

/* ---- gradients and clip paths ------------------------------------------------------------------------------------ */
#define GS 65536                                                                /* pixels per scratch pass */
static uint32_t gmask[GS], gcol[GS];
static int clip_off;                                                            /* > 0 while drawing a clipped element's content (no nested clip-path) */
static int clip_mode;                                                           /* > 0 while drawing a <clipPath>'s shapes: solid white coverage only */

static const struct b_node *grad_href(const struct b_node *g)
{
    const char *h = b_attr(g, "href");
    if (!h) h = b_attr(g, "xlink:href");
    return h && h[0] == '#' && svg_root ? find_id(svg_root, h + 1) : 0;
}

/* an attribute of the gradient or, failing that, of the gradients it refers to (href chain) */
static const char *gget(const struct b_node *g, const char *name)
{
    for (int hop = 0; hop < 4 && g; hop++) {
        const char *v = b_attr(g, name);
        if (v) return v;
        g = grad_href(g);
    }
    return 0;
}

/* a coordinate: a fraction of the box (objectBoundingBox) or a user-space number; 16.16 */
static fx gcoord(const struct b_node *g, const char *name, fx def)
{
    const char *v = gget(g, name);
    if (!v) return def;
    fx r = plen(v, def);
    if (strchr(v, '%')) r /= 100;
    return r;
}

static void pct_text(char *o, size_t cap, int64_t permille)
{
    int neg = permille < 0;
    int64_t a = neg ? -permille : permille;
    snprintf(o, cap, "%s%d.%d%%", neg ? "-" : "", (int)(a / 10), (int)(a % 10));
}

struct gstop { int r, g, b, a, pm; };

static int grad_stops(const struct b_node *g, struct gstop *st, int max)
{
    const struct b_node *sg = g;
    for (int hop = 0; hop < 4 && sg; hop++) {                                  /* stops come from the first gradient in the href chain that has any */
        for (const struct b_node *e = sg->first; e; e = e->next) if (e->type == B_NODE_ELEMENT && e->name && !strcmp(e->name, "stop")) goto have;
        sg = grad_href(sg);
    }
    return 0;
have:;
    int n = 0, prev = 0;
    for (const struct b_node *e = sg->first; e && n < max - 2; e = e->next) {
        if (e->type != B_NODE_ELEMENT || !e->name || strcmp(e->name, "stop")) continue;
        char b1[40], b2[16];
        const char *ov = b_attr(e, "offset"), *cv = prop(e, "stop-color", b1, sizeof b1), *av = prop(e, "stop-opacity", b2, sizeof b2);
        fx off = ov ? plen(ov, 0) : 0;
        if (ov && strchr(ov, '%')) off /= 100;
        int pm = off <= 0 ? 0 : off >= 65536 ? 1000 : (int)((int64_t)off * 1000 >> 16);
        if (pm < prev) pm = prev;
        prev = pm;
        uint32_t c = NTOS_ARGB(255, 0, 0, 0);
        if (cv) b_parse_color(cv, strlen(cv), &c);
        int a = (int)(c >> 24);
        if (av) { fx o = plen(av, 65536); a = a * (o < 0 ? 0 : o > 65536 ? 256 : (o >> 8)) >> 8; }
        st[n].r = (int)(c >> 16 & 255); st[n].g = (int)(c >> 8 & 255); st[n].b = (int)(c & 255); st[n].a = a; st[n].pm = pm;
        n++;
    }
    if (!n) return 0;
    if (st[0].pm > 0) { memmove(st + 1, st, sizeof st[0] * (size_t)n); st[0].pm = 0; n++; }          /* the colours before the first stop */
    if (st[n - 1].pm < 1000) { st[n] = st[n - 1]; st[n].pm = 1000; n++; }
    return n;
}

static size_t stop_text(char *out, size_t cap, size_t k, const struct gstop *s, int first, const char *sep, int64_t s0, int64_t s1, int rev)
{
    char t[24];
    int64_t len = s1 - s0;
    pct_text(t, sizeof t, rev ? s1 + len * (1000 - s->pm) / 1000 : s0 + len * s->pm / 1000);
    return k + (size_t)snprintf(out + k, cap - k, "%s%srgba(%d,%d,%d,%d.%02d) %s", first ? "" : sep, "", s->r, s->g, s->b, s->a / 255, s->a * 100 / 255 % 100, t);
}

/* the CSS gradient text for gradient element g painted over the device box bx,by,bw,bh (SVG pixels) */
static int grad_text(const struct b_node *g, int bx, int by, int bw, int bh, const struct xf *xt, char *out, size_t cap)
{
    struct gstop st[14];
    int ns = grad_stops(g, st, 14);
    if (!ns) return 0;
    const char *gu = gget(g, "gradientunits"), *sm = gget(g, "spreadmethod"), *gtv = gget(g, "gradienttransform");
    int user = gu && b_strneq_ci(gu, "userspaceonuse", 14);
    int reflect = sm && b_strneq_ci(sm, "reflect", 7), repeat = sm && b_strneq_ci(sm, "repeat", 6);
    struct xf gt = { 65536, 0, 0, 65536, 0, 0 };
    if (gtv) parse_xform(gtv, &gt);
    int rad = !strcmp(g->name, "radialgradient");
    /* gradient-space point (16.16) -> device pixels (16.16) */
#define DEVX(gx, gy, X, Y) do { \
        int64_t ux_ = (((int64_t)(gx) * gt.a + (int64_t)(gy) * gt.c) >> 16) + gt.e, uy_ = (((int64_t)(gx) * gt.b + (int64_t)(gy) * gt.d) >> 16) + gt.f; \
        if (user) { X = ((ux_ * xt->a + uy_ * xt->c) >> 16) + xt->e; Y = ((ux_ * xt->b + uy_ * xt->d) >> 16) + xt->f; } \
        else { X = ((int64_t)bx << 16) + ux_ * bw; Y = ((int64_t)by << 16) + uy_ * bh; } } while (0)
    char head[200];
    int64_t s0 = 0, s1 = 1000;
    if (!rad) {
        int64_t X1, Y1, X2, Y2;
        DEVX(gcoord(g, "x1", 0), gcoord(g, "y1", 0), X1, Y1);
        DEVX(gcoord(g, "x2", 65536), gcoord(g, "y2", 0), X2, Y2);
        int64_t dx = X2 - X1, dy = Y2 - Y1;
        int len = isqrt64((uint64_t)(dx * dx + dy * dy));                       /* 16.16 px */
        if (len < 16) return 0;
        int64_t ux = dx * 65536 / len, uy = dy * 65536 / len;                   /* unit direction, 16.16 */
        int64_t cxm = ((int64_t)bx << 16) + ((int64_t)bw << 15), cym = ((int64_t)by << 16) + ((int64_t)bh << 15);
        int64_t lcss = ((int64_t)bw * (ux < 0 ? -ux : ux)) + ((int64_t)bh * (uy < 0 ? -uy : uy));
        if (lcss < 65536) lcss = 65536;
        int64_t d0 = ((X1 - cxm) * ux + (Y1 - cym) * uy) >> 16;
        s0 = (d0 * 1000 / lcss) + 500;
        s1 = s0 + (int64_t)len * 1000 / lcss;
        int deg = b_iatan2(ux, -uy) / 16;
        if (deg < 0) deg += 360;
        snprintf(head, sizeof head, "%slinear-gradient(%ddeg, ", reflect || repeat ? "repeating-" : "", deg);
    } else {
        int64_t CX, CY;
        fx rf = gcoord(g, "r", 32768);
        DEVX(gcoord(g, "cx", 32768), gcoord(g, "cy", 32768), CX, CY);
        int64_t sx = isqrt64((uint64_t)((int64_t)gt.a * gt.a + (int64_t)gt.b * gt.b)), sy = isqrt64((uint64_t)((int64_t)gt.c * gt.c + (int64_t)gt.d * gt.d));
        int64_t RX, RY;
        if (user) {
            int64_t ax = isqrt64((uint64_t)(xt->a * xt->a + xt->b * xt->b)), ay = isqrt64((uint64_t)(xt->c * xt->c + xt->d * xt->d));
            RX = ((int64_t)rf * sx >> 16) * ax >> 16; RY = ((int64_t)rf * sy >> 16) * ay >> 16;
        } else { RX = ((int64_t)rf * sx >> 16) * bw; RY = ((int64_t)rf * sy >> 16) * bh; }
        if (RX < 0) RX = -RX;
        if (RY < 0) RY = -RY;
        if (RX < 65536 || RY < 65536) return 0;
        snprintf(head, sizeof head, "%sradial-gradient(%dpx %dpx at %dpx %dpx, ", reflect || repeat ? "repeating-" : "", (int)(RX >> 16), (int)(RY >> 16), (int)((CX >> 16) - bx), (int)((CY >> 16) - by));
    }
#undef DEVX
    size_t k = (size_t)snprintf(out, cap, "%s", head);
    for (int i = 0; i < ns && k + 80 < cap; i++) k = stop_text(out, cap, k, &st[i], i == 0, ", ", s0, s1, 0);
    if (reflect) for (int i = ns - 1; i >= 0 && k + 80 < cap; i--) k = stop_text(out, cap, k, &st[i], 0, ", ", s0, s1, 1);
    if (k + 2 >= cap) return 0;
    out[k++] = ')'; out[k] = 0;
    return 1;
}

/* Paints gradient g through the contours in pts[]: the shape's coverage (its fill, or its stroke when `stroke`) is drawn into one scratch surface, the
 * gradient into another, and the product is blended on. */
static int fill_grad(struct dctx *dc, const struct b_node *g, const struct xf *xt, int a_op, int stroke, fx sw, int64_t scale)
{
    int minx = 1 << 30, miny = 1 << 30, maxx = -(1 << 30), maxy = -(1 << 30);
    for (int i = 0; i < nsubs; i++)
        for (int k = 0; k < subs[i].n; k++) {
            const struct pt *p = &pts[subs[i].first + k];
            if (p->x < minx) minx = p->x;
            if (p->x > maxx) maxx = p->x;
            if (p->y < miny) miny = p->y;
            if (p->y > maxy) maxy = p->y;
        }
    if (minx > maxx) return 0;
    int bx = minx >> 16, by = miny >> 16, bw = ((maxx + 65535) >> 16) - bx, bh = ((maxy + 65535) >> 16) - by;
    if (bw < 1) bw = 1;
    if (bh < 1) bh = 1;
    char text[1300];
    if (px_budget <= 0 || !grad_text(g, bx, by, bw, bh, xt, text, sizeof text)) return 0;
    int margin = stroke ? (int)(((int64_t)sw * scale >> 17) >> 16) + 3 : 0;
    struct ntos_rect bb = ntos_rect_make(dc->ox + bx - margin, dc->oy + by - margin, bw + 2 * margin, bh + 2 * margin), r;
    if (!ntos_rect_intersect(&bb, &dc->gc->clip, &r)) return 1;
    if (r.w > GS) return 1;
    int rh = GS / r.w;
    for (int y0 = r.y; y0 < r.y + r.h; y0 += rh) {
        int h = r.y + r.h - y0 < rh ? r.y + r.h - y0 : rh;
        px_budget -= r.w * h * 2;                                         /* the coverage pass and the gradient pass */
        if (px_budget <= 0) break;
        struct ntos_surface s1 = { gmask, r.w, h, r.w, 0 }, s2 = { gcol, r.w, h, r.w, 0 };
        struct ntos_gc g1, g2;
        memset(gmask, 0, (size_t)r.w * (size_t)h * 4);
        memset(gcol, 0, (size_t)r.w * (size_t)h * 4);
        ntos_gc_init(&g1, &s1);
        ntos_gc_init(&g2, &s2);
        struct dctx d1 = { &g1, dc->ox - r.x, dc->oy - y0 };
        if (stroke) stroke_all(&d1, NTOS_ARGB(255, 255, 255, 255), sw, scale); else fill_all(&d1, NTOS_ARGB(255, 255, 255, 255));
        b_gradient_paint(&g2, text, dc->ox + bx - r.x, dc->oy + by - y0, bw, bh);
        for (int i = 0; i < r.w * h; i++) {
            uint32_t cov = gmask[i] >> 24, c = gcol[i];
            uint32_t al = (c >> 24) * cov / 255 * (uint32_t)a_op / 255;
            gmask[i] = (c & NTOS_M_RGB) | al << 24;
        }
        ntos_blit_alpha(dc->gc, r.x, y0, &s1, 0, 255);
    }
    return 1;
}

/* clip-path="url(#id)" naming a <clipPath> */
static const struct b_node *clip_ref(const struct b_node *e)
{
    char buf[80];
    const char *v = prop(e, "clip-path", buf, sizeof buf);
    if (!v || strncmp(v, "url(#", 5)) return 0;
    char id[40];
    size_t k = 0;
    for (const char *q = v + 5; *q && *q != ')' && *q != '\'' && *q != '"' && k + 1 < sizeof id; q++) id[k++] = *q;
    id[k] = 0;
    const struct b_node *cp = svg_root ? find_id(svg_root, id) : 0;
    return cp && cp->name && !strcmp(cp->name, "clippath") ? cp : 0;
}

static void draw_one(struct dctx *dc, const struct b_node *e, struct xf t, struct paint ps, int depth);

/* Draws e through <clipPath> cp: e goes into one scratch surface, the clip's shapes (solid) into another, and only the covered part of e is blended on. */
static void clipped_draw(struct dctx *dc, const struct b_node *e, struct xf t, struct paint ps, int depth, const struct b_node *cp)
{
    struct xf ct = t;
    const char *v;
    if ((v = b_attr(e, "transform"))) parse_xform(v, &ct);                     /* the clip lives in e's own user space */
    if ((v = b_attr(cp, "transform"))) parse_xform(v, &ct);
    struct ntos_rect r = dc->gc->clip;
    if (r.w <= 0 || r.h <= 0 || r.w > GS) return;
    int rh = GS / r.w;
    for (int y0 = r.y; y0 < r.y + r.h; y0 += rh) {
        int h = r.y + r.h - y0 < rh ? r.y + r.h - y0 : rh;
        px_budget -= r.w * h * 2;
        if (px_budget <= 0) break;
        struct ntos_surface s1 = { gmask, r.w, h, r.w, 0 }, s2 = { gcol, r.w, h, r.w, 0 };
        struct ntos_gc g1, g2;
        memset(gmask, 0, (size_t)r.w * (size_t)h * 4);
        memset(gcol, 0, (size_t)r.w * (size_t)h * 4);
        ntos_gc_init(&g1, &s1);
        ntos_gc_init(&g2, &s2);
        struct dctx d1 = { &g1, dc->ox - r.x, dc->oy - y0 }, d2 = { &g2, dc->ox - r.x, dc->oy - y0 };
        clip_off++;
        draw_one(&d1, e, t, ps, depth);
        clip_off--;
        clip_mode++;
        struct paint cps = { NTOS_ARGB(255, 255, 255, 255), 0, ps.cur, 65536, 255, 255, 255, 0, 0 };
        for (const struct b_node *c = cp->first; c; c = c->next) if (c->type == B_NODE_ELEMENT && c->name) draw_one(&d2, c, ct, cps, depth + 1);
        clip_mode--;
        for (int i = 0; i < r.w * h; i++) {
            uint32_t a = (gmask[i] >> 24) * (gcol[i] >> 24) / 255;
            gmask[i] = (gmask[i] & NTOS_M_RGB) | a << 24;
        }
        ntos_blit_alpha(dc->gc, r.x, y0, &s1, 0, 255);
    }
}

static void draw_one(struct dctx *dc, const struct b_node *e, struct xf t, struct paint ps, int depth)
{
    struct xf xt = t;
    const char *nm = e->name, *v;
    if (!nm || --elem_budget < 0) return;
    if (!clip_off && !clip_mode) {
        const struct b_node *cp = clip_ref(e);
        if (cp) { clipped_draw(dc, e, t, ps, depth, cp); return; }
    }
    if ((v = b_attr(e, "transform"))) parse_xform(v, &xt);
    read_paint(e, &ps);
    if (clip_mode) { ps.fill = NTOS_ARGB(255, 255, 255, 255); ps.fg = 0; ps.stroke = 0; ps.sg = 0; ps.op = ps.fop = 255; }       /* a clip path is geometry only */
    if (!strcmp(nm, "g") || !strcmp(nm, "a") || !strcmp(nm, "svg")) { if (depth < 8) draw_node(dc, e, xt, ps, depth + 1); return; }
    if (!strcmp(nm, "use")) {
        const char *h = b_attr(e, "href");
        if (!h) h = b_attr(e, "xlink:href");
        const struct b_node *tg = h && h[0] == '#' && svg_root && depth < 8 ? find_id(svg_root, h + 1) : 0;
        if (!tg) return;
        struct xf m = { 65536, 0, 0, 65536, plen(b_attr(e, "x"), 0), plen(b_attr(e, "y"), 0) };
        xf_mul(&xt, &m);
        if (!strcmp(tg->name, "symbol")) draw_node(dc, tg, xt, ps, depth + 1);
        else draw_one(dc, tg, xt, ps, depth + 1);
        return;
    }
    npts = nsubs = 0;
    fx x = plen(b_attr(e, "x"), 0), y = plen(b_attr(e, "y"), 0);
    int is_line = 0;
    if (!strcmp(nm, "text")) {
        char buf[160];
        size_t len = 0;
        text_node(e, buf, sizeof buf, &len);
        while (len && buf[len - 1] == ' ') len--;
        if (!len || !ps.fill) return;
        int64_t sc = xf_scale(&xt), fs = plen(prop(e, "font-size", (char[24]){0}, 24), 14 << 16) * sc >> 16;
        const struct ntos_font *f = ntos_font_get(fs >> 16 <= 13 ? NTOS_FONT_UI_SMALL : fs >> 16 <= 17 ? NTOS_FONT_UI : NTOS_FONT_UI_LARGE);
        if (!f) return;
        int tw = ntos_font_width(f, buf, (int)len);
        char an[16];
        const char *anc = prop(e, "text-anchor", an, sizeof an);
        int64_t px = (((int64_t)x * xt.a + (int64_t)y * xt.c) >> 16) + xt.e, py = (((int64_t)x * xt.b + (int64_t)y * xt.d) >> 16) + xt.f;
        int ix = (int)(px >> 16) - (anc && !strncmp(anc, "middle", 6) ? tw / 2 : anc && !strncmp(anc, "end", 3) ? tw : 0), iy = (int)(py >> 16) - f->ascent;
        ntos_font_draw(dc->gc, f, dc->ox + ix, dc->oy + iy, buf, (int)len, with_op(ps.fill, ps.op, ps.fop));
        return;
    }
    if (!strcmp(nm, "rect")) {
        fx rx = plen(b_attr(e, "rx"), -1), ry = plen(b_attr(e, "ry"), -1);
        if (rx < 0) rx = ry < 0 ? 0 : ry;
        if (ry < 0) ry = rx;
        rrect(&xt, x, y, plen(b_attr(e, "width"), 0), plen(b_attr(e, "height"), 0), rx, ry);
    } else if (!strcmp(nm, "circle")) { fx r = plen(b_attr(e, "r"), 0); ellipse(&xt, plen(b_attr(e, "cx"), 0), plen(b_attr(e, "cy"), 0), r, r); }
    else if (!strcmp(nm, "ellipse")) ellipse(&xt, plen(b_attr(e, "cx"), 0), plen(b_attr(e, "cy"), 0), plen(b_attr(e, "rx"), 0), plen(b_attr(e, "ry"), 0));
    else if (!strcmp(nm, "line")) {
        sub_new();
        add_user(&xt, plen(b_attr(e, "x1"), 0), plen(b_attr(e, "y1"), 0)); add_user(&xt, plen(b_attr(e, "x2"), 0), plen(b_attr(e, "y2"), 0));
        is_line = 1;
    } else if (!strcmp(nm, "polyline") || !strcmp(nm, "polygon")) { if ((v = b_attr(e, "points"))) points(&xt, v, nm[4] == 'g'); }
    else if (!strcmp(nm, "path")) { if ((v = b_attr(e, "d"))) path(&xt, v); }
    else return;
    if (ps.fill && !is_line) { if (ps.fg) fill_grad(dc, ps.fg, &xt, ps.op * ps.fop / 255, 0, 0, 0); else fill_all(dc, with_op(ps.fill, ps.op, ps.fop)); }
    if (ps.stroke && ps.sw > 0) {
        if (ps.sg) fill_grad(dc, ps.sg, &xt, ps.op * ps.sop / 255, 1, ps.sw, xf_scale(&xt));
        else stroke_all(dc, with_op(ps.stroke, ps.op, ps.sop), ps.sw, xf_scale(&xt));
    }
}

static void draw_node(struct dctx *dc, const struct b_node *n, struct xf t, struct paint ps, int depth)
{
    for (const struct b_node *e = n->first; e; e = e->next)
        if (e->type == B_NODE_ELEMENT && e->name) draw_one(dc, e, t, ps, depth);
}

/* ---- API ------------------------------------------------------------------------------------------------------ */
static int viewbox(const struct b_node *svg, fx vb[4])
{
    const char *s = b_attr(svg, "viewbox");
    if (!s) return 0;
    fx t[4];                                                            /* vb keeps its default when the attribute is no good */
    for (int i = 0; i < 4; i++) if (!pnum(&s, &t[i])) return 0;
    if (t[2] <= 0 || t[3] <= 0) return 0;
    for (int i = 0; i < 4; i++) vb[i] = t[i];
    return 1;
}

/* width / height attributes in px (percentages and missing ones give 0) */
static void attr_size(const struct b_node *svg, fx *aw, fx *ah)
{
    const char *ws = b_attr(svg, "width"), *hs = b_attr(svg, "height");
    *aw = ws && !strchr(ws, '%') ? plen(ws, 0) : 0;
    *ah = hs && !strchr(hs, '%') ? plen(hs, 0) : 0;
}

void b_svg_size(const struct b_node *svg, int *w, int *h)
{
    fx vb[4], aw, ah;
    int hv = viewbox(svg, vb);
    attr_size(svg, &aw, &ah);
    if (aw > 0 && ah > 0) { *w = (aw + 32768) >> 16; *h = (ah + 32768) >> 16; }
    else if (hv) {
        if (aw > 0) { *w = (aw + 32768) >> 16; *h = (int)(((int64_t)aw * vb[3] / vb[2] + 32768) >> 16); }
        else if (ah > 0) { *h = (ah + 32768) >> 16; *w = (int)(((int64_t)ah * vb[2] / vb[3] + 32768) >> 16); }
        else { *w = (vb[2] + 32768) >> 16; *h = (vb[3] + 32768) >> 16; }
    } else { *w = aw > 0 ? (aw + 32768) >> 16 : 300; *h = ah > 0 ? (ah + 32768) >> 16 : 150; }
    if (*w < 1) *w = 1;
    if (*h < 1) *h = 1;
}

void b_svg_paint(struct ntos_gc *gc, const struct b_node *svg, uint32_t cur, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0 || w > 2000 || h > 2000) return;
    struct ntos_rect box = ntos_rect_make(x, y, w, h);
    struct ntos_rect old = ntos_gc_push_clip(gc, &box);
    fx vb[4] = { 0, 0, w << 16, h << 16 };
    int have = viewbox(svg, vb);
    if (!have) {                                                        /* no viewBox: width/height are the drawing's size, scaled to the box */
        fx aw, ah;
        attr_size(svg, &aw, &ah);
        if (aw > 0 && ah > 0 && (aw >> 16 != w || ah >> 16 != h)) { vb[0] = vb[1] = 0; vb[2] = aw; vb[3] = ah; have = 1; }
    }
    int64_t sx = (int64_t)w * 65536 * 65536 / vb[2], sy = (int64_t)h * 65536 * 65536 / vb[3];
    struct xf t;
    if (have) {                                                         /* xMidYMid meet */
        int64_t s = sx < sy ? sx : sy;
        t.a = t.d = s; t.b = t.c = 0;
        t.e = ((int64_t)w << 16) / 2 - (((int64_t)vb[2] * s >> 16) / 2) - ((int64_t)vb[0] * s >> 16);
        t.f = ((int64_t)h << 16) / 2 - (((int64_t)vb[3] * s >> 16) / 2) - ((int64_t)vb[1] * s >> 16);
    } else { t.a = t.d = 65536; t.b = t.c = 0; t.e = t.f = 0; }
    struct paint ps = { NTOS_ARGB(255, 0, 0, 0), 0, cur, 65536, 255, 255, 255, 0, 0 };
    struct dctx dc = { gc, x, y };
    read_paint(svg, &ps);
    svg_root = svg;
    draw_node(&dc, svg, t, ps, 0);
    svg_root = 0;
    ntos_gc_restore_clip(gc, old);
}
