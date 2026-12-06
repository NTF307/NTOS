/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "gradient.h"
#include "css.h"
#include "mem.h"
#include <string.h>

#define MAXSTOPS 12
#define RAMP 256

static const uint16_t SIN90[19] = { 0, 89, 178, 265, 350, 433, 512, 587, 658, 724, 784, 839, 887, 928, 962, 989, 1008, 1020, 1024 };   /* sin(5k deg) x 1024 */

int b_isin(int deg)
{
    deg %= 360;
    if (deg < 0) deg += 360;
    int neg = deg >= 180;
    if (neg) deg -= 180;
    if (deg > 90) deg = 180 - deg;
    int k = deg / 5, r = deg % 5, v = SIN90[k] + (k < 18 ? (SIN90[k + 1] - SIN90[k]) * r / 5 : 0);
    return neg ? -v : v;
}
int b_icos(int deg) { return b_isin(deg + 90); }

/* atan2 in 1/16 degree, -180..180 */
int b_iatan2(int64_t y, int64_t x)
{
    static const uint16_t AT[33] = { 0, 8, 16, 24, 32, 40, 48, 55, 63, 70, 77, 84, 91, 98, 104, 111, 117, 123, 129, 134, 140, 145, 150, 155, 160, 164, 169, 173, 177, 181, 185, 189, 192 };   /* atan(i/32) x16 deg */
    if (!x && !y) return 0;
    int64_t ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
    int swap = ay > ax;
    int64_t n = swap ? ax : ay, m = swap ? ay : ax;
    int64_t q = n * 1024 / m;                                           /* 0..1024 */
    int i = (int)(q / 32), r = (int)(q % 32);
    int a = AT[i] + (i < 32 ? (AT[i + 1] - AT[i]) * r / 32 : 0);
    if (swap) a = 90 * 16 - a;
    if (x < 0) a = 180 * 16 - a;
    return y < 0 ? -a : a;
}

static int isqrt(uint64_t v)
{
    uint64_t r = 0, bit = 1ull << 62;
    while (bit > v) bit >>= 2;
    while (bit) { if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; } else r >>= 1; bit >>= 2; }
    return (int)r;
}

struct stop { uint32_t c; int pos; int kind; };          /* kind 0 none, 1 percent (per mille in pos), 2 px */

static const char *skip_sp(const char *p, const char *e) { while (p < e && *p == ' ') p++; return p; }
static const char *arg_end(const char *p, const char *e)                    /* next comma at depth 0, or e */
{
    int d = 0;
    for (; p < e && !(*p == ',' && d == 0); p++) { if (*p == '(') d++; else if (*p == ')') d--; }
    return p;
}
static const char *tok_end(const char *p, const char *e)                    /* end of a space-separated token */
{
    int d = 0;
    for (; p < e && !(*p == ' ' && d == 0); p++) { if (*p == '(') d++; else if (*p == ')') d--; }
    return p;
}

/* number with optional unit; value x100. unit: 0 px (em/rem folded in), 1 %, 2 deg, 3 turn, 4 rad, 5 grad */
static int num(const char **pp, const char *e, int *out, int *unit)
{
    const char *p = skip_sp(*pp, e);
    int neg = 0, v = 0, f = 0, fd = 0;
    if (p < e && (*p == '-' || *p == '+')) neg = *p++ == '-';
    if (!(p < e && ((*p >= '0' && *p <= '9') || *p == '.'))) return 0;
    while (p < e && *p >= '0' && *p <= '9') { if (v < 1000) v = v * 10 + (*p - '0'); p++; }          /* <= 9999, so v * 100 * 360 fits an int */
    if (p < e && *p == '.') { p++; for (; p < e && *p >= '0' && *p <= '9'; p++) if (fd < 2) { f = f * 10 + (*p - '0'); fd++; } }
    while (fd++ < 2) f *= 10;
    v = v * 100 + f;
    *unit = 0;
    if (p < e && *p == '%') { *unit = 1; p++; }
    else if (e - p >= 4 && !strncmp(p, "turn", 4)) { *unit = 3; p += 4; }
    else if (e - p >= 4 && !strncmp(p, "grad", 4)) { *unit = 5; p += 4; }
    else if (e - p >= 3 && !strncmp(p, "deg", 3)) { *unit = 2; p += 3; }
    else if (e - p >= 3 && !strncmp(p, "rad", 3)) { *unit = 4; p += 3; }
    else if (e - p >= 3 && !strncmp(p, "rem", 3)) { v *= 16; p += 3; }
    else if (e - p >= 2 && !strncmp(p, "em", 2)) { v *= 16; p += 2; }
    else while (p < e && *p >= 'a' && *p <= 'z') p++;
    *out = neg ? -v : v;
    *pp = p;
    return 1;
}

static int has_word(const char *p, const char *e, const char *w)
{
    size_t n = strlen(w);
    for (const char *q = p; q + n <= e; q++)
        if ((q == p || q[-1] == ' ') && !strncmp(q, w, n) && (q + n == e || q[n] == ' ')) return 1;
    return 0;
}

int b_gradient_paint(struct ntos_gc *gc, const char *text, int x, int y, int w, int h)
{
    const char *p = text, *e = text + strlen(text);
    if (w <= 0 || h <= 0) return 0;
    int rep = !strncmp(p, "repeating-", 10);
    if (rep) p += 10;
    int radial = !strncmp(p, "radial", 6), conic = !strncmp(p, "conic", 5), from = 0;
    if (!radial && !conic && strncmp(p, "linear", 6)) return 0;
    radial |= conic;
    p = strchr(p, '(');
    if (!p || e[-1] != ')') return 0;
    p++; e--;
    int ang = 180, dx = 0, dy = 0, cx = w / 2, cy = h / 2, circle = 0, size = 3, ex = 0, ey = 0;
    /* a leading non-colour argument configures the shape */
    {
        const char *ae = arg_end(p, e), *q = skip_sp(p, ae);
        uint32_t cc;
        if (!b_parse_color(q, (size_t)(tok_end(q, ae) - q), &cc)) {
            if (!radial) {
                int v, u;
                const char *r = q;
                if (!strncmp(q, "to ", 3)) {
                    int top = has_word(q, ae, "top"), bot = has_word(q, ae, "bottom"), lf = has_word(q, ae, "left"), rt = has_word(q, ae, "right");
                    dx = rt ? 1 : lf ? -1 : 0; dy = bot ? 1 : top ? -1 : 0;
                    if (dx && dy) { dx *= h; dy *= w; } else { dx *= 1024; dy *= 1024; }
                    ang = -1;
                } else if (num(&r, ae, &v, &u)) ang = u == 3 ? v * 360 / 100 : u == 4 ? (int)((long long)v * 180 / 314) : u == 5 ? v * 9 / 1000 : v / 100;
            } else {
                if (conic) {
                    const char *fr = strstr(q, "from ");
                    int v, u;
                    if (fr && fr < ae) { const char *r = fr + 5; if (num(&r, ae, &v, &u)) from = u == 3 ? v * 360 / 100 : v / 100; }
                }
                circle = has_word(q, ae, "circle");
                size = has_word(q, ae, "closest-side") ? 0 : has_word(q, ae, "closest-corner") ? 1 : has_word(q, ae, "farthest-side") ? 2 : 3;
                const char *at = ae;
                for (const char *s = q; s + 3 <= ae; s++) if (!strncmp(s, "at ", 3) && (s == q || s[-1] == ' ')) { at = s; break; }
                int v, u;
                const char *r = q;
                if (num(&r, at, &v, &u)) {
                    ex = v / 100; ey = ex; size = 4;
                    if (num(&r, at, &v, &u)) ey = v / 100;
                    else circle = 1;
                }
                if (at < ae) {
                    r = at + 3;
                    for (int k = 0; k < 2; k++) {
                        r = skip_sp(r, ae);
                        if (r >= ae) break;
                        int *axis = k ? &cy : &cx, span = k ? h : w;
                        if (!strncmp(r, "left", 4)) { cx = 0; r += 4; }
                        else if (!strncmp(r, "right", 5)) { cx = w; r += 5; }
                        else if (!strncmp(r, "top", 3)) { cy = 0; r += 3; }
                        else if (!strncmp(r, "bottom", 6)) { cy = h; r += 6; }
                        else if (!strncmp(r, "center", 6)) r += 6;
                        else if (num(&r, ae, &v, &u)) *axis = u == 1 ? (int)((long long)v * span / 10000) : v / 100;
                        else break;
                    }
                }
            }
            p = ae < e ? ae + 1 : e;
        }
    }
    struct stop st[MAXSTOPS];
    int ns = 0;
    while (p < e && ns < MAXSTOPS) {
        const char *ce = arg_end(p, e), *q = skip_sp(p, ce), *te = tok_end(q, ce);
        uint32_t c;
        if (b_parse_color(q, (size_t)(te - q), &c)) {
            int v, u, k = 0;
            while (k < 2 && ns < MAXSTOPS && num(&te, ce, &v, &u)) {
                st[ns].c = c; st[ns].kind = u == 1 || u == 2 || u == 3 ? 1 : 2;
                st[ns].pos = u == 1 ? v / 10 : u == 2 ? v / 36 : u == 3 ? v * 10 : v / 100; ns++; k++;       /* per mille; deg and turn for conic */
            }
            if (!k) { st[ns].c = c; st[ns].kind = 0; st[ns].pos = 0; ns++; }
        }
        p = ce < e ? ce + 1 : e;
    }
    if (ns < 2) { if (ns == 0) return 0; st[1] = st[0]; ns = 2; }
    /* geometry */
    int len, rx = 1, ry = 1;
    int64_t lnum = 1;                                    /* line length x |direction| */
    if (!radial) {
        if (ang >= 0) { dx = b_isin(ang); dy = -b_icos(ang); }
        int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
        lnum = (int64_t)w * adx + (int64_t)h * ady;
        int dl = isqrt((uint64_t)((int64_t)dx * dx + (int64_t)dy * dy));
        len = dl ? (int)(lnum / dl) : w;
        if (lnum < 1) lnum = 1;
    } else {
        int nx = cx < w - cx ? cx : w - cx, ny = cy < h - cy ? cy : h - cy, fx = cx > w - cx ? cx : w - cx, fy = cy > h - cy ? cy : h - cy;
        if (size == 4) { rx = ex; ry = circle ? ex : ey; }
        else if (circle) {
            rx = size == 0 ? (nx < ny ? nx : ny) : size == 2 ? (fx > fy ? fx : fy)
               : isqrt((uint64_t)((int64_t)(size == 1 ? nx : fx) * (size == 1 ? nx : fx) + (int64_t)(size == 1 ? ny : fy) * (size == 1 ? ny : fy)));
            ry = rx;
        } else if (size < 2 && size == 0) { rx = nx; ry = ny; }
        else if (size == 2) { rx = fx; ry = fy; }
        else { rx = (size == 1 ? nx : fx) * 1414 / 1000; ry = (size == 1 ? ny : fy) * 1414 / 1000; }
        if (rx < 1) rx = 1;
        if (ry < 1) ry = 1;
        len = rx;
    }
    /* stop positions per mille; missing ones spread evenly; never going backwards */
    int pos[MAXSTOPS];
    for (int i = 0; i < ns; i++) pos[i] = st[i].kind == 1 ? st[i].pos : st[i].kind == 2 ? (len ? st[i].pos * 1000 / len : 0) : -1;
    if (pos[0] < 0) pos[0] = 0;
    if (pos[ns - 1] < 0) pos[ns - 1] = 1000;
    for (int i = 1; i < ns; i++) if (pos[i] >= 0 && pos[i] < pos[i - 1]) pos[i] = pos[i - 1];
    for (int i = 1; i < ns; i++) {
        if (pos[i] >= 0) continue;
        int j = i;
        while (pos[j] < 0) j++;
        for (int k = i; k < j; k++) pos[k] = pos[i - 1] + (pos[j] - pos[i - 1]) * (k - i + 1) / (j - i + 1);
    }
    int p0 = 0, per = 1000;
    if (rep && pos[ns - 1] - pos[0] >= 10) {
        p0 = pos[0]; per = pos[ns - 1] - p0;
        for (int i = 0; i < ns; i++) pos[i] = (pos[i] - p0) * 1000 / per;
    } else rep = 0;
    /* colour ramp over t in [0,1]; premultiplied interpolation */
    uint32_t ramp[RAMP];
    for (int k = 0; k < RAMP; k++) {
        int t = k * 1000 / (RAMP - 1), i = 0;
        while (i < ns - 2 && t > pos[i + 1]) i++;
        uint32_t a = st[i].c, b = st[i + 1].c;
        int span = pos[i + 1] - pos[i], f = span > 0 ? (t - pos[i]) * 256 / span : (t >= pos[i + 1] ? 256 : 0);
        if (t <= pos[0]) { b = a; f = 0; }
        else if (t >= pos[ns - 1]) { a = b = st[ns - 1].c; f = 0; }
        if (f < 0) f = 0;
        if (f > 256) f = 256;
        uint32_t aa = a >> 24, ba = b >> 24, oa = (aa * (256 - f) + ba * f) >> 8, out = oa << 24;
        for (int sh = 0; sh < 24; sh += 8) {
            uint32_t m = (((a >> sh & 255) * aa) * (256 - f) + ((b >> sh & 255) * ba) * f) >> 8;
            uint32_t v = oa ? m / oa : 0;
            out |= (v > 255 ? 255 : v) << sh;
        }
        ramp[k] = out;
    }
    struct ntos_rect box = { x, y, w, h }, r;
    if (!ntos_rect_intersect(&box, &gc->clip, &r)) return 1;
#define KOF(tm) (rep ? (int)((((int64_t)(tm) - p0) % per + per) % per * (RAMP - 1) / per) : (tm) < 0 ? 0 : (tm) >= 1000 ? RAMP - 1 : (int)((tm) * (RAMP - 1) / 1000))
    if (!radial && (dx == 0 || dy == 0)) {               /* axis-aligned: one line of pixels per row/column */
        int vert = dy != 0, sgn = (vert ? dy : dx) < 0 ? -1 : 1, span = vert ? h : w, n = vert ? r.h : r.w;
        for (int i = 0; i < n; i++) {
            int o = (vert ? r.y - y : r.x - x) + i;
            int t = (o * 2 + 1 - span) * sgn * 32768 / span + 32768;
            int k = KOF((int64_t)t * 1000 / 65536);
            struct ntos_rect ln = vert ? ntos_rect_make(r.x, r.y + i, r.w, 1) : ntos_rect_make(r.x + i, r.y, 1, r.h);
            ntos_fill_rect(gc, &ln, ramp[k]);
        }
        return 1;
    }
    for (int py = r.y; py < r.y + r.h; py++) {
        int64_t Py = 2 * (py - y) + 1 - 2 * (radial ? cy : h / 2);
        for (int px = r.x; px < r.x + r.w; px++) {
            int64_t Px = 2 * (px - x) + 1 - 2 * (radial ? cx : w / 2);
            int k;
            if (!radial) {
                int64_t t = 32768 + (Px * dx + Py * dy) * 32768 / lnum;
                k = KOF(t * 1000 / 65536);
            } else if (conic) {
                int th = b_iatan2(Px, -Py) - from * 16;
                th = (th % (360 * 16) + 360 * 16) % (360 * 16);
                k = KOF(th * 1000 / (360 * 16));
            } else {
                int64_t ux = Px * 1024 / (2 * rx), uy = Py * 1024 / (2 * ry);     /* x1024 of the normalised radius */
                int64_t d = isqrt((uint64_t)(ux * ux + uy * uy));                  /* radius x1024 */
                k = KOF(d * 1000 / 1024);
            }
            ntos_put_pixel(gc, px, py, ramp[k]);
        }
    }
    return 1;
}
