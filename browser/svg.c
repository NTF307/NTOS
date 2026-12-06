/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "svg.h"
#include "gradient.h"
#include "css.h"
#include "mem.h"
#include <string.h>

typedef int32_t fx;                                      /* 16.16 */
struct xf { int64_t sx, sy, tx, ty; };                   /* device = user * s + t (16.16 px) */
struct pt { int32_t x, y; };
struct paint { uint32_t fill, stroke, cur; fx sw; int op, fop, sop; };    /* colours 0 = none; opacities 0..255 */

#define MAXPTS 1024
#define MAXSUB 48
static struct pt pts[MAXPTS];
static struct { int first, n, closed; } subs[MAXSUB];
static int npts, nsubs;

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
        while (*p >= '0' && *p <= '9') ev = ev * 10 + (*p++ - '0');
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

static void read_paint(const struct b_node *n, struct paint *ps)
{
    char buf[80];
    const char *v;
    uint32_t c;
    if ((v = prop(n, "fill", buf, sizeof buf)) && color_of(v, ps, &c)) ps->fill = c;
    if ((v = prop(n, "stroke", buf, sizeof buf)) && color_of(v, ps, &c)) ps->stroke = c;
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
static void add_user(const struct xf *t, fx x, fx y) { add_dev(((int64_t)x * t->sx >> 16) + t->tx, ((int64_t)y * t->sy >> 16) + t->ty); }

static void ellipse(const struct xf *t, fx cx, fx cy, fx rx, fx ry)
{
    int64_t dr = (int64_t)(rx > ry ? rx : ry) * (t->sx > t->sy ? t->sx : t->sy) >> 16;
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

static void path(const struct xf *t, const char *d)
{
    fx cx = 0, cy = 0, sx = 0, sy = 0, a[6];
    char cmd = 0;
    int fresh = 1;
    for (;;) {
        d = skipws(d);
        if (!*d) break;
        if ((*d >= 'a' && *d <= 'z') || (*d >= 'A' && *d <= 'Z')) cmd = *d++;
        else if (!cmd) break;
        int rel = cmd >= 'a', up = rel ? cmd - 32 : cmd, na = up == 'M' || up == 'L' ? 2 : up == 'H' || up == 'V' ? 1 : up == 'C' ? 6 : up == 'Q' ? 4 : up == 'Z' ? 0 : -1;
        if (na < 0) break;                                              /* arcs and smooth curves are not drawn */
        if (up == 'Z') {
            if (nsubs) subs[nsubs - 1].closed = 1;
            cx = sx; cy = sy; fresh = 1;
            cmd = 0; d = skipws(d);
            if (!*d) break;
            continue;
        }
        int ok = 1;
        for (int i = 0; i < na && ok; i++) ok = pnum(&d, &a[i]);
        if (!ok) break;
        fx ox = rel ? cx : 0, oy = rel ? cy : 0;
        switch (up) {
        case 'M': cx = a[0] + ox; cy = a[1] + oy; sx = cx; sy = cy; sub_new(); add_user(t, cx, cy); fresh = 0; cmd = rel ? 'l' : 'L'; break;
        case 'L': case 'H': case 'V': {
            fx nx = up == 'V' ? cx : a[0] + ox, ny = up == 'H' ? cy : up == 'V' ? a[0] + oy : a[1] + oy;
            if (fresh) { sub_new(); add_user(t, cx, cy); fresh = 0; }
            cx = nx; cy = ny; add_user(t, cx, cy);
            break;
        }
        case 'C':
            if (fresh) { sub_new(); add_user(t, cx, cy); fresh = 0; }
            cubic(t, cx, cy, a[0] + ox, a[1] + oy, a[2] + ox, a[3] + oy, a[4] + ox, a[5] + oy);
            cx = a[4] + ox; cy = a[5] + oy;
            break;
        case 'Q':
            if (fresh) { sub_new(); add_user(t, cx, cy); fresh = 0; }
            quad(t, cx, cy, a[0] + ox, a[1] + oy, a[2] + ox, a[3] + oy);
            cx = a[2] + ox; cy = a[3] + oy;
            break;
        }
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

static void parse_xform(const char *s, struct xf *t)
{
    while (s && *s) {
        while (*s == ' ' || *s == ',') s++;
        const char *o = strchr(s, '(');
        if (!o) return;
        int tr = !strncmp(s, "translate", 9), sc = !strncmp(s, "scale", 5), mx = !strncmp(s, "matrix", 6);
        const char *a = o + 1;
        fx v[6] = { 0, 0, 0, 0, 0, 0 };
        int nv = 0;
        while (nv < 6 && pnum(&a, &v[nv])) nv++;
        if (tr) { t->tx += v[0] * t->sx >> 16; t->ty += (nv > 1 ? v[1] : 0) * t->sy >> 16; }
        else if (sc) { fx sy = nv > 1 ? v[1] : v[0]; t->sx = t->sx * v[0] >> 16; t->sy = t->sy * sy >> 16; }
        else if (mx && nv == 6) {
            t->tx += v[4] * t->sx >> 16; t->ty += v[5] * t->sy >> 16;
            t->sx = t->sx * v[0] >> 16; t->sy = t->sy * v[3] >> 16;
        }
        const char *c = strchr(o, ')');
        if (!c) return;
        s = c + 1;
    }
}

static void draw_node(struct dctx *dc, const struct b_node *n, struct xf t, struct paint ps, int depth)
{
    for (const struct b_node *e = n->first; e; e = e->next) {
        if (e->type != B_NODE_ELEMENT || !e->name) continue;
        struct paint p = ps;
        struct xf xt = t;
        const char *nm = e->name, *v;
        if ((v = b_attr(e, "transform"))) parse_xform(v, &xt);
        read_paint(e, &p);
        if (!strcmp(nm, "g") || !strcmp(nm, "a")) { if (depth < 8) draw_node(dc, e, xt, p, depth + 1); continue; }
        npts = nsubs = 0;
        fx x = plen(b_attr(e, "x"), 0), y = plen(b_attr(e, "y"), 0);
        int open = 0;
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
            open = 1;
        } else if (!strcmp(nm, "polyline") || !strcmp(nm, "polygon")) { if ((v = b_attr(e, "points"))) points(&xt, v, nm[4] == 'g'); open = nm[4] == 'l'; }
        else if (!strcmp(nm, "path")) { if ((v = b_attr(e, "d"))) path(&xt, v); open = 1; }
        else continue;
        struct ntos_gc *gc = dc->gc;
        (void)gc;
        if (p.fill && !(open && !strcmp(nm, "line"))) fill_all(dc, with_op(p.fill, p.op, p.fop));
        if (p.stroke && p.sw > 0) stroke_all(dc, with_op(p.stroke, p.op, p.sop), p.sw, (xt.sx + xt.sy) / 2);
    }
}

/* ---- API ------------------------------------------------------------------------------------------------------ */
static int viewbox(const struct b_node *svg, fx vb[4])
{
    const char *s = b_attr(svg, "viewbox");
    if (!s) return 0;
    for (int i = 0; i < 4; i++) if (!pnum(&s, &vb[i])) return 0;
    return vb[2] > 0 && vb[3] > 0;
}

void b_svg_size(const struct b_node *svg, int *w, int *h)
{
    fx vb[4];
    if (viewbox(svg, vb)) { *w = (vb[2] + 32768) >> 16; *h = (vb[3] + 32768) >> 16; if (*w < 1) *w = 1; if (*h < 1) *h = 1; }
    else { *w = 300; *h = 150; }
}

void b_svg_paint(struct ntos_gc *gc, const struct b_node *svg, uint32_t cur, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0 || w > 2000 || h > 2000) return;
    struct ntos_rect box = ntos_rect_make(x, y, w, h);
    struct ntos_rect old = ntos_gc_push_clip(gc, &box);
    fx vb[4] = { 0, 0, w << 16, h << 16 };
    int have = viewbox(svg, vb);
    int64_t sx = (int64_t)w * 65536 * 65536 / vb[2], sy = (int64_t)h * 65536 * 65536 / vb[3];
    struct xf t;
    if (have) {                                                         /* xMidYMid meet */
        int64_t s = sx < sy ? sx : sy;
        t.sx = t.sy = s;
        t.tx = ((int64_t)w << 16) / 2 - (((int64_t)vb[2] * s >> 16) / 2) - ((int64_t)vb[0] * s >> 16);
        t.ty = ((int64_t)h << 16) / 2 - (((int64_t)vb[3] * s >> 16) / 2) - ((int64_t)vb[1] * s >> 16);
    } else { t.sx = t.sy = 65536; t.tx = t.ty = 0; }
    struct paint ps = { NTOS_ARGB(255, 0, 0, 0), 0, cur, 65536, 255, 255, 255 };
    struct dctx dc = { gc, x, y };
    read_paint(svg, &ps);
    draw_node(&dc, svg, t, ps, 0);
    ntos_gc_restore_clip(gc, old);
}
