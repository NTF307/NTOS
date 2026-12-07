/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "paint.h"
#include "gradient.h"
#include "svg.h"
#include <string.h>

#define PDEPTH 100

static int imax(int a, int b) { return a > b ? a : b; }
static int imin(int a, int b) { return a < b ? a : b; }
#define OPAQUE_WHITE (NTOS_M_ALPHA | NTOS_M_RGB)

/* ---- positions ----------------------------------------------------------------------------------------------- */
int b_pos_cmp(struct b_pos a, struct b_pos b)
{
    int sa = a.box ? a.box->aux : -1, sb = b.box ? b.box->aux : -1;
    if (sa != sb) return sa < sb ? -1 : 1;
    return a.off < b.off ? -1 : a.off > b.off ? 1 : 0;
}

/* ---- text visitor: every text fragment in reading order with its absolute page position ------------------------ */
typedef int (*text_cb)(const struct b_box *t, int ax, int ay, void *ud);

static int visit_text(const struct b_box *b, int ox, int oy, int depth, text_cb cb, void *ud)
{
    int ax = ox + b->x, ay = oy + b->y;
    if (b->kind == BK_TEXT) return b->node && b->node->synth ? 0 : cb(b, ax, ay, ud);          /* generated text is neither found, selected nor copied */
    if (depth > PDEPTH) return 0;
    int cx = ax + b->bor[3] + b->pad[3], cy = ay + b->bor[0] + b->pad[0];
    if (b->kind == BK_LINE) { cx = ax; cy = ay; }
    for (const struct b_box *c = b->first; c; c = c->next) if (visit_text(c, cx, cy, depth + 1, cb, ud)) return 1;
    return 0;
}

/* ---- case-insensitive search inside one fragment --------------------------------------------------------------- */
static int ci_eq(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) if (b_lower((unsigned char)a[i]) != b_lower((unsigned char)b[i])) return 0;
    return 1;
}
static int frag_find(const struct b_box *t, const char *needle, size_t nl, uint32_t from, uint32_t *at)
{
    if (!nl || t->len < nl) return 0;
    for (uint32_t i = from; i + nl <= t->len; i++) if (ci_eq(t->text + i, needle, nl)) { *at = i; return 1; }
    return 0;
}

/* ---- painting ------------------------------------------------------------------------------------------------ */
/* A positioned box (absolute, fixed, relative or sticky; z-index >= 0) is painted after the in-flow content of the stacking context it belongs to,
 * in z-index order (tree order among equals), whatever block it sits in. A positioned box with an integer z-index makes a stacking context of
 * its own (its positioned descendants stay inside it); one with z-index:auto does not: its positioned descendants join the context around it, so
 * a dropdown inside a position:relative wrapper still goes over a later sibling with a higher z-index. The root is the outermost context.
 * Pending boxes are kept in one pool, ordered by (z-index, document order of the element): equal z-indexes stay in tree order even though the
 * descendants of an auto box are found only when it is painted, and although layout moves absolute boxes behind their siblings. */
#define PPOOL 256
struct pend { const struct b_box *b; int ox, oy, depth, z; uint32_t ord; struct ntos_rect clip; };

static int box_positioned(const struct b_box *c)
{
    if (c->pos) return 1;
    return c->kind == BK_BLOCK && c->style && (c->style->position == K_relative || c->style->position == K_sticky || c->style->fx);
}
static int box_is_ctx(const struct b_box *c) { return c->style && (c->style->z_set || c->style->fx || c->style->position == K_sticky || c->pos == BP_FIXED); }
static uint32_t box_ord(const struct b_box *c) { return c->node ? c->node->id : 0; }

struct pctx {
    struct ntos_gc *gc;
    const struct b_view *v;
    const struct b_paint_env *env;
    struct b_pos sa, sb;                    /* ordered selection, box NULL = none */
    size_t flen;
    const struct b_layout *L;
    struct pend *pool; int npool;           /* positioned boxes waiting for the end of their stacking context */
    int ell_right;                          /* text-overflow: ellipsis in effect: screen x of the right edge, else 0 */
};

static void fill(struct ntos_gc *gc, int x, int y, int w, int h, ntos_color c)
{
    if (w <= 0 || h <= 0 || (c >> 24) == 0) return;
    struct ntos_rect r = { x, y, w, h };
    ntos_fill_rect(gc, &r, c);
}

static uint32_t shade(uint32_t c, int lighter)
{
    return ntos_lerp_color(c, lighter ? OPAQUE_WHITE : NTOS_M_ALPHA, 96);
}

/* One side of a border as a strip; style selects solid/dashed/dotted/double and the 3-D variants. */
static void border_side(struct ntos_gc *gc, int x, int y, int w, int h, int horiz, int style, int side, uint32_t col)
{
    int thick = horiz ? h : w, len = horiz ? w : h;
    if (thick <= 0 || len <= 0) return;
    switch (style) {
    case K_dashed: case K_dotted: {
        int seg = style == K_dashed ? imax(thick * 3, 3) : imax(thick, 1), gap = style == K_dashed ? imax(thick * 2, 2) : imax(thick, 1);
        for (int o = 0; o < len; o += seg + gap) {
            int l = imin(seg, len - o);
            if (horiz) fill(gc, x + o, y, l, h, col); else fill(gc, x, y + o, w, l, col);
        }
        return;
    }
    case K_double_:
        if (thick >= 3) {
            int t = thick / 3;
            if (horiz) { fill(gc, x, y, w, t, col); fill(gc, x, y + h - t, w, t, col); }
            else { fill(gc, x, y, t, h, col); fill(gc, x + w - t, y, t, h, col); }
            return;
        }
        break;
    case K_groove: case K_ridge: case K_inset: case K_outset: {
        int top_left = side == 0 || side == 3;
        int light = (style == K_outset || style == K_ridge) ? top_left : !top_left;
        col = shade(col, light);
        break;
    }
    default: break;
    }
    fill(gc, x, y, w, h, col);
}

/* ---- border-radius ---------------------------------------------------------------------------------------------- */
/* Rounded boxes are painted row by row in 1/256 px: the corner rows get their edge pixels blended by coverage, the rows between the corners are plain rectangles. */
static int rr_any(const struct b_style *s) { return s && (s->radius[0] | s->radius[1] | s->radius[2] | s->radius[3]); }

static void rr_resolve(const struct b_style *s, int w, int h, int out[4])           /* px radii for a w x h box, shrunk until neighbours fit (CSS 5.5) */
{
    int m = imin(w, h), f = 1024;
    for (int i = 0; i < 4; i++) {
        int v = s->radius[i];
        if (s->radius_pct & (1 << i)) v = (int)((int64_t)m * v / 100);
        out[i] = v < 0 ? 0 : v;
    }
    int sum[4] = { out[0] + out[1], out[2] + out[3], out[0] + out[3], out[1] + out[2] }, lim[4] = { w, w, h, h };
    for (int i = 0; i < 4; i++) if (sum[i] > lim[i] && sum[i] > 0) f = imin(f, (int)((int64_t)lim[i] * 1024 / sum[i]));
    if (f < 1024) for (int i = 0; i < 4; i++) out[i] = (int)((int64_t)out[i] * f / 1024);
}

static uint32_t rr_isqrt(uint64_t v)
{
    uint64_t r = 0, bit = 1ull << 62;
    while (bit > v) bit >>= 2;
    while (bit) { if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; } else r >>= 1; bit >>= 2; }
    return (uint32_t)r;
}

static int rr_corner(int rr, int yy)                    /* how far (1/256 px) the arc of a radius-rr corner is inside the box edge on row yy counted from that edge */
{
    if (yy < 0 || yy >= rr) return 0;
    int64_t k = 2 * (int64_t)rr - 2 * yy - 1, d = 4 * (int64_t)rr * rr - k * k;
    if (d < 0) d = 0;
    return (int)((int64_t)rr * 256 - (int64_t)rr_isqrt((uint64_t)d << 16) / 2);
}

static void rr_edges(int h, const int rad[4], int y, int *lq, int *rq)
{
    *lq = y < rad[0] ? rr_corner(rad[0], y) : (h - 1 - y) < rad[3] ? rr_corner(rad[3], h - 1 - y) : 0;
    *rq = y < rad[1] ? rr_corner(rad[1], y) : (h - 1 - y) < rad[2] ? rr_corner(rad[2], h - 1 - y) : 0;
}

static void put_cov(struct ntos_gc *gc, int x, int y, ntos_color c, int cov)
{
    if (cov <= 0) return;
    if (cov < 256) c = ntos_with_alpha(c, (uint32_t)((c >> 24) * (uint32_t)cov >> 8));
    ntos_put_pixel(gc, x, y, c);
}

static void span_cov(struct ntos_gc *gc, int y, int x0q, int x1q, ntos_color c)       /* the pixels of row y covered by [x0q, x1q) (1/256 px), blended by coverage */
{
    if (x1q <= x0q || (c >> 24) == 0) return;
    int p0 = x0q >> 8, p1 = (x1q - 1) >> 8;
    if (p0 == p1) { put_cov(gc, p0, y, c, x1q - x0q); return; }
    put_cov(gc, p0, y, c, 256 - (x0q & 255));
    fill(gc, p0 + 1, y, p1 - p0 - 1, 1, c);
    put_cov(gc, p1, y, c, x1q - (p1 << 8));
}

/* ---- box-shadow ------------------------------------------------------------------------------------------------- */
/* Outer shadows, the last layer first so the first one ends on top. The blur is gui's ntos_shadow (a smooth falloff over `blur` px each side of the edge);
 * nothing is drawn inside the box itself. The shadow keeps the box's rectangular shape even when its corners are round. Inset shadows are not drawn. */
static void paint_shadows(struct ntos_gc *gc, const struct b_style *s, const struct b_box *b, int ax, int ay)
{
    const struct b_shadow *l[4];
    int n = 0;
    for (const struct b_shadow *q = s->shadow; q && n < 4; q = q->next) if (!q->inset) l[n++] = q;
    struct ntos_rect ex = { ax, ay, b->w, b->h };
    while (n--) {
        const struct b_shadow *q = l[n];
        struct ntos_rect r = { ax - q->spread, ay - q->spread, b->w + 2 * q->spread, b->h + 2 * q->spread };
        if (r.w <= 0 || r.h <= 0) continue;
        ntos_color col = q->color == COLOR_CURRENT ? s->color : q->color;
        ntos_shadow(gc, &r, q->blur > 0 ? q->blur : 1, q->dx, q->dy, col, &ex);
    }
}

enum { PR_BG = 1, PR_RING = 2 };
static void paint_rounded(struct ntos_gc *gc, const struct b_box *b, int ax, int ay, int what)
{
    const struct b_style *s = b->style;
    int w = b->w, h = b->h, rad[4];
    rr_resolve(s, w, h, rad);
    int bt = b->bor[0], br = b->bor[1], bb = b->bor[2], bl = b->bor[3];
    int ring = (what & PR_RING) && (bt | br | bb | bl) && w > bl + br && h > bt + bb;
    int do_bg = (what & PR_BG) && (s->bg >> 24);
    if (!ring && !do_bg) return;
    int inr[4] = { imax(0, rad[0] - imax(bl, bt)), imax(0, rad[1] - imax(br, bt)), imax(0, rad[2] - imax(br, bb)), imax(0, rad[3] - imax(bl, bb)) };
    int iw = w - bl - br, ih = h - bt - bb;
    int top = imin(h, imax(imax(rad[0], rad[1]), bt)), bot = imin(h - top, imax(imax(rad[2], rad[3]), bb));
    for (int pass = 0; pass < 2; pass++) for (int y = pass ? h - bot : 0, ye = pass ? h : top; y < ye; y++) {
        int lq, rq;
        rr_edges(h, rad, y, &lq, &rq);
        int ol = (ax << 8) + lq, or_ = ((ax + w) << 8) - rq, row = ay + y;
        if (do_bg) span_cov(gc, row, ol, or_, s->bg);
        if (!ring) continue;
        if (y < bt) span_cov(gc, row, ol, or_, s->border_color[0]);
        else if (y >= h - bb) span_cov(gc, row, ol, or_, s->border_color[2]);
        else {
            int ilq, irq;
            rr_edges(ih, inr, y - bt, &ilq, &irq);
            int il = ((ax + bl) << 8) + ilq, ir = ((ax + bl + iw) << 8) - irq;
            if (il < ol) il = ol;
            if (ir > or_) ir = or_;
            span_cov(gc, row, ol, il, s->border_color[3]);
            span_cov(gc, row, ir, or_, s->border_color[1]);
        }
    }
    int mh = h - top - bot;                                  /* the rows between the corners */
    if (mh > 0) {
        if (do_bg) fill(gc, ax, ay + top, w, mh, s->bg);
        if (ring) { fill(gc, ax, ay + top, bl, mh, s->border_color[3]); fill(gc, ax + w - br, ay + top, br, mh, s->border_color[1]); }
    }
}

static void paint_borders(struct ntos_gc *gc, const struct b_box *b, int ax, int ay)
{
    const struct b_style *s = b->style;
    if (!s) return;
    int t = b->bor[0], r = b->bor[1], bt = b->bor[2], l = b->bor[3];
    if (!(t | r | bt | l)) return;
    border_side(gc, ax, ay, b->w, t, 1, s->border_style[0], 0, s->border_color[0]);
    border_side(gc, ax, ay + b->h - bt, b->w, bt, 1, s->border_style[2], 2, s->border_color[2]);
    border_side(gc, ax, ay + t, l, b->h - t - bt, 0, s->border_style[3], 3, s->border_color[3]);
    border_side(gc, ax + b->w - r, ay + t, r, b->h - t - bt, 0, s->border_style[1], 1, s->border_color[1]);
}

static void blit_scaled(struct ntos_gc *gc, int dx, int dy, int dw, int dh, const uint32_t *px, int sw, int sh, int stride)
{
    struct ntos_rect r = { dx, dy, dw, dh }, c;
    if (!ntos_rect_intersect(&r, &gc->clip, &c)) return;
    for (int y = c.y; y < c.y + c.h; y++) {
        const uint32_t *row = px + (int64_t)((int64_t)(y - dy) * sh / dh) * stride;
        uint32_t *dst = gc->surf->pixels + (int64_t)y * gc->surf->stride;
        for (int x = c.x; x < c.x + c.w; x++) {
            uint32_t s = row[(int64_t)(x - dx) * sw / dw], a = s >> 24;
            if (a == 255) dst[x] = s;
            else if (a) dst[x] = ntos_blend(dst[x], s, a);
        }
    }
}

/* the same with rounded corners (border-radius on an image): the edge pixels are blended by their coverage */
static void blit_rounded(struct ntos_gc *gc, int dx, int dy, int dw, int dh, const uint32_t *px, int sw, int sh, int stride, const struct b_style *st)
{
    struct ntos_rect r = { dx, dy, dw, dh }, c;
    if (!ntos_rect_intersect(&r, &gc->clip, &c)) return;
    int rad[4];
    rr_resolve(st, dw, dh, rad);
    for (int y = c.y; y < c.y + c.h; y++) {
        int lq, rq;
        rr_edges(dh, rad, y - dy, &lq, &rq);
        const uint32_t *row = px + (int64_t)((int64_t)(y - dy) * sh / dh) * stride;
        uint32_t *dst = gc->surf->pixels + (int64_t)y * gc->surf->stride;
        int le = lq, re = dw * 256 - rq;                       /* the row's edges in 1/256 px from the image's left */
        for (int x = c.x; x < c.x + c.w; x++) {
            int xr = x - dx, cov = 256;
            if (xr * 256 + 256 <= le || xr * 256 >= re) continue;
            if (xr * 256 < le) cov = xr * 256 + 256 - le;
            if (xr * 256 + 256 > re) cov = imin(cov, re - xr * 256);
            uint32_t s = row[(int64_t)xr * sw / dw], a = (s >> 24) * (uint32_t)cov >> 8;
            if (a >= 255) dst[x] = s;
            else if (a) dst[x] = ntos_blend(dst[x], s, a);
        }
    }
}

static int is_input(const struct b_box *b, const char *type)
{
    if (!b->node || b->node->tag != B_T_input) return 0;
    const char *t = b_attr(b->node, "type");
    return t && b_streq_ci(t, type);
}

static void paint_check(struct pctx *p, const struct b_box *b, int ax, int ay)
{
    if (!b_attr(b->node, "checked")) return;
    uint32_t col = b->style->color;
    if (is_input(b, "radio")) {
        struct ntos_rect r = { ax + b->w / 4, ay + b->h / 4, b->w - 2 * (b->w / 4), b->h - 2 * (b->h / 4) };
        ntos_round_rect(p->gc, &r, r.w / 2, col, 0);
    } else {
        int x0 = ax + b->w / 5, y0 = ay + b->h / 2, x1 = ax + b->w * 2 / 5, y1 = ay + b->h * 7 / 10, x2 = ax + b->w * 4 / 5, y2 = ay + b->h * 3 / 10;
        for (int d = 0; d < 2; d++) { ntos_line(p->gc, x0, y0 + d, x1, y1 + d, col); ntos_line(p->gc, x1, y1 + d, x2, y2 + d, col); }
    }
}

static void paint_text(struct pctx *p, const struct b_box *t, int ax, int ay)
{
    struct ntos_gc *gc = p->gc;
    const struct b_view *v = p->v;
    if (t->style && t->style->visibility != K_visible) return;
    struct ntos_rect tr = { ax, ay, t->w, t->h };
    struct ntos_rect cl;
    if (!ntos_rect_intersect(&tr, &gc->clip, &cl)) return;
    if (t->bg >> 24) fill(gc, ax, ay, t->w, t->h, t->bg);
    int top = ay + t->base - t->font->ascent;
    /* selection */
    if (p->sa.box) {
        struct b_pos lo = { t, 0 }, hi = { t, t->len };
        if (b_pos_cmp(lo, p->sb) <= 0 && b_pos_cmp(hi, p->sa) >= 0) {
            uint32_t s0 = b_pos_cmp(p->sa, lo) > 0 ? p->sa.off : 0, s1 = b_pos_cmp(p->sb, hi) < 0 ? p->sb.off : t->len;
            if (s1 > s0) {
                int x0 = ax + ntos_font_width(t->font, t->text, (int)s0), x1 = ax + ntos_font_width(t->font, t->text, (int)s1);
                fill(gc, x0, ay, x1 - x0, t->h, v->theme->accent_soft);
            }
        }
    }
    /* find matches */
    if (v->find && p->flen) {
        uint32_t at = 0, from = 0;
        while (frag_find(t, v->find, p->flen, from, &at)) {
            int x0 = ax + ntos_font_width(t->font, t->text, (int)at), x1 = ax + ntos_font_width(t->font, t->text, (int)(at + p->flen));
            int cur = v->find_cur.box == t && v->find_cur.off == at;
            fill(gc, x0, ay, x1 - x0, t->h, ntos_with_alpha(v->theme->accent, cur ? 170 : 80));
            from = at + (uint32_t)p->flen;
        }
    }
    int dw = t->w;
    if (p->ell_right && ax + t->w > p->ell_right && p->ell_right > ax) {          /* clipped by an ellipsis box: cut and add ... */
        static const char dots[] = "...";
        int avail = p->ell_right - ax, ew = ntos_font_width(t->font, dots, 3);
        int fit = avail > ew ? ntos_font_fit(t->font, t->text, (int)t->len, avail - ew) : 0;
        int tw = fit ? ntos_font_width(t->font, t->text, fit) : 0;
        if (fit) ntos_font_draw(gc, t->font, ax, top, t->text, fit, t->color);
        if (tw + ew <= avail) ntos_font_draw(gc, t->font, ax + tw, top, dots, 3, t->color);
        dw = tw + ew < avail ? tw + ew : avail;
    } else {
        ntos_font_draw(gc, t->font, ax, top, t->text, (int)t->len, t->color);
    }
    if (t->deco == K_underline) fill(gc, ax, ay + t->base + 1, dw, imax(1, t->font->ascent / 10), t->color);
    else if (t->deco == K_line_through) fill(gc, ax, ay + t->base - t->font->ascent / 3, dw, imax(1, t->font->ascent / 10), t->color);
}

static void paint_marker(struct pctx *p, const struct b_box *m, int ax, int ay)
{
    struct ntos_gc *gc = p->gc;
    if (m->style && m->style->visibility != K_visible) return;
    int d = m->w, cy = ay + m->base - m->font->ascent / 2;
    switch (m->marker) {
    case MK_DISC: { struct ntos_rect r = { ax, cy - d / 2, d, d }; ntos_round_rect(gc, &r, d / 2, m->color, 0); break; }
    case MK_CIRCLE: { struct ntos_rect r = { ax, cy - d / 2, d, d }; ntos_round_rect(gc, &r, d / 2, 0, m->color); break; }
    case MK_SQUARE: fill(gc, ax, cy - d / 2, d, d, m->color); break;
    case MK_TRI_R:                                              /* disclosure triangles, drawn as stacked rows */
        for (int i = 0; i < d; i++) { int w = imin(i, d - 1 - i) + 1; fill(gc, ax + 1, cy - d / 2 + i, w, 1, m->color); }
        break;
    case MK_TRI_D:
        for (int i = 0; i < d / 2 + 1; i++) fill(gc, ax + i, cy - d / 4 + i, d - 2 * i, 1, m->color);
        break;
    default: if (m->text) ntos_font_draw(gc, m->font, ax, ay + m->base - m->font->ascent, m->text, (int)m->len, m->color);
    }
}

/* ---- background-image: url(...) -------------------------------------------------------------------------------- */
static const char *bsp(const char *s) { while (*s == ' ') s++; return s; }
/* one background-size / -position value: "auto", "50%", "12px" or a bare number; returns the end, kind 0 = auto/none, 1 = px, 2 = percent; v in px or percent */
static const char *bg_val(const char *s, int *kind, int *v)
{
    s = bsp(s);
    *kind = 0; *v = 0;
    int neg = 0, n = 0, any = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') { if (n < 100000000) n = n * 10 + (*s - '0'); s++; any = 1; }
    if (*s == '.') { s++; while (*s >= '0' && *s <= '9') s++; }
    if (any) {
        *kind = 1;
        if (*s == '%') { *kind = 2; s++; }
        else while ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z')) s++;
        *v = neg ? -n : n;
        return s;
    }
    while (*s && *s != ' ') s++;                                       /* a word: auto */
    return s;
}

static void note_shown(struct pctx *p, const struct b_box *b, int ax, int ay)
{
    struct ntos_rect r = { ax, ay, b->w, b->h }, c;
    if (p->env && p->env->image_shown && b->node && ntos_rect_intersect(&r, &p->gc->clip, &c)) p->env->image_shown(p->env->user, b->node);
}

static void paint_bg_image(struct pctx *p, const struct b_box *b, int ax, int ay)
{
    const struct b_style *s = b->style;
    struct ntos_gc *gc = p->gc;
    const uint32_t *px = 0;
    const struct b_node *sv = 0;
    int sw = 0, sh = 0, stride = 0;
    if (!b->node || !p->env || b->w <= 0 || b->h <= 0) return;
    if (p->env->image_svg && p->env->image_svg(p->env->user, b->node, &sv) && sv) b_svg_size(sv, &sw, &sh);
    else if (!(p->env->image_pixels && p->env->image_pixels(p->env->user, b->node, &px, &sw, &sh, &stride) && sw > 0 && sh > 0)) return;
    note_shown(p, b, ax, ay);
    int bw = b->w, bh = b->h;
    /* size */
    int tw = sw, th = sh;
    if (s->bg_size) {
        if (b_strneq_ci(s->bg_size, "cover", 5) || b_strneq_ci(s->bg_size, "contain", 7)) {
            int cover = s->bg_size[2] == 'v' || s->bg_size[2] == 'V';
            int64_t kx = (int64_t)bw * 1024 / sw, ky = (int64_t)bh * 1024 / sh, k = cover ? (kx > ky ? kx : ky) : (kx < ky ? kx : ky);
            tw = (int)((int64_t)sw * k / 1024); th = (int)((int64_t)sh * k / 1024);
        } else {
            int k1, v1, k2, v2;
            const char *e = bg_val(s->bg_size, &k1, &v1);
            bg_val(e, &k2, &v2);
            int w1 = k1 == 1 ? v1 : k1 == 2 ? bw * v1 / 100 : -1, h1 = k2 == 1 ? v2 : k2 == 2 ? bh * v2 / 100 : (*bsp(e) ? -1 : -2);
            if (w1 >= 0 && h1 >= 0) { tw = w1; th = h1; }
            else if (w1 >= 0) { tw = w1; th = (int)((int64_t)sh * w1 / sw); }
            else if (h1 >= 0) { th = h1; tw = (int)((int64_t)sw * h1 / sh); }
        }
    }
    if (tw < 1 || th < 1) return;
    /* repeat */
    int rx = 1, ry = 1;
    if (s->bg_repeat) {
        if (b_strneq_ci(s->bg_repeat, "no-repeat", 9)) rx = ry = 0;
        else if (b_strneq_ci(s->bg_repeat, "repeat-x", 8)) ry = 0;
        else if (b_strneq_ci(s->bg_repeat, "repeat-y", 8)) rx = 0;
    }
    /* position: keywords and lengths; one value sets x and centres y */
    int fx_ = 0, fy_ = 0, kx_ = 2, ky_ = 2, vx = 0, vy = 0;                   /* percent by default: 0% 0% */
    kx_ = 2; ky_ = 2;
    if (s->bg_pos) {
        const char *q = s->bg_pos;
        int idx = 0, got_x = 0;
        while (*(q = bsp(q)) && idx < 2) {
            int kind, v;
            if (b_strneq_ci(q, "left", 4)) { kx_ = 2; vx = 0; got_x = 1; q += 4; }
            else if (b_strneq_ci(q, "right", 5)) { kx_ = 2; vx = 100; got_x = 1; q += 5; }
            else if (b_strneq_ci(q, "top", 3)) { ky_ = 2; vy = 0; q += 3; }
            else if (b_strneq_ci(q, "bottom", 6)) { ky_ = 2; vy = 100; q += 6; }
            else if (b_strneq_ci(q, "center", 6)) { if (!got_x && idx == 0) { kx_ = 2; vx = 50; got_x = 1; if (!*bsp(q + 6)) { ky_ = 2; vy = 50; } } else { ky_ = 2; vy = 50; } q += 6; }
            else { q = bg_val(q, &kind, &v); if (!got_x) { kx_ = kind ? kind : 2; vx = v; got_x = 1; if (!*bsp(q)) { ky_ = 2; vy = 50; } } else { ky_ = kind ? kind : 2; vy = v; } }
            idx++;
        }
    }
    fx_ = kx_ == 1 ? vx : (bw - tw) * vx / 100;
    fy_ = ky_ == 1 ? vy : (bh - th) * vy / 100;
    struct ntos_rect box = ntos_rect_make(ax, ay, bw, bh), old = ntos_gc_push_clip(gc, &box);
    int x0 = ax + fx_, y0 = ay + fy_;
    if (rx) { x0 -= ((x0 - ax) + tw - 1) / tw * tw; if (x0 > ax) x0 -= tw; }
    if (ry) { y0 -= ((y0 - ay) + th - 1) / th * th; if (y0 > ay) y0 -= th; }
    int count = 0;
    for (int y = y0; y < ay + bh; y += th) {
        for (int x = x0; x < ax + bw; x += tw) {
            if (x + tw > ax && y + th > ay) {
                if (sv) b_svg_paint(gc, sv, s->color, x, y, tw, th);
                else blit_scaled(gc, x, y, tw, th, px, sw, sh, stride);
            }
            if (!rx || ++count > (sv ? 48 : 400)) break;
        }
        if (!ry || count > (sv ? 48 : 400)) break;
    }
    ntos_gc_restore_clip(gc, old);
}

static void paint_img(struct pctx *p, const struct b_box *b, int ax, int ay)
{
    struct ntos_gc *gc = p->gc;
    const uint32_t *px;
    int sw, sh, stride;
    if (b->style && b->style->visibility != K_visible) return;
    if (b->w <= 0 || b->h <= 0) return;
    if (b->node && b->node->tag == B_T_svg) { b_svg_paint(gc, b->node, b->style ? b->style->color : NTOS_ARGB(255, 0, 0, 0), ax, ay, b->w, b->h); return; }
    const struct b_node *sv;
    if (b->node && p->env && p->env->image_svg && p->env->image_svg(p->env->user, b->node, &sv) && sv) { b_svg_paint(gc, sv, b->style ? b->style->color : NTOS_ARGB(255, 0, 0, 0), ax, ay, b->w, b->h); return; }
    if (p->env && p->env->image_pixels && p->env->image_pixels(p->env->user, b->node, &px, &sw, &sh, &stride) && sw > 0 && sh > 0) {
        note_shown(p, b, ax, ay);
        if (rr_any(b->style)) blit_rounded(gc, ax, ay, b->w, b->h, px, sw, sh, stride, b->style);
        else blit_scaled(gc, ax, ay, b->w, b->h, px, sw, sh, stride);
        return;
    }
    struct ntos_rect r = { ax, ay, b->w, b->h };                    /* not loaded: outline plus the alt text */
    ntos_rect_outline(gc, &r, p->v->theme->border);
    const char *alt = b->node ? b_attr(b->node, "alt") : 0;
    if (alt && *alt && b->w > 8 && b->h > 8) {
        struct ntos_rect in = { ax + 2, ay + 2, b->w - 4, b->h - 4 };
        struct ntos_rect old = ntos_gc_push_clip(gc, &in);
        const struct ntos_font *f = ntos_font_get(NTOS_FONT_UI_SMALL);
        ntos_font_draw(gc, f, ax + 3, ay + 3, alt, (int)strlen(alt), p->v->theme->text_dim);
        ntos_gc_restore_clip(gc, old);
    }
}

static void paint_box(struct pctx *p, const struct b_box *b, int ox, int oy, int depth);

/* ---- inner scroll bars ---------------------------------------------------------------------------------------- */
#define SCR_W 10
static int can_y(const struct b_scroller *s) { return s->content_h > s->view_h; }
static int can_x(const struct b_scroller *s) { return s->content_w > s->view_w; }

/* Track rectangle of a scroller's bar (axis 0 = vertical on the right edge, 1 = horizontal along the bottom) and the thumb's start
 * and length along it (page coordinates of the box origin ax, ay). With both bars the vertical one stops above the corner. */
static void scroll_geom(const struct b_scroller *s, int ax, int ay, int axis, struct ntos_rect *track, int *t0, int *tlen)
{
    const struct b_box *b = s->box;
    int corner = can_x(s) && can_y(s) ? SCR_W : 0;
    int view, content, pos;
    if (axis == 0) {
        *track = (struct ntos_rect){ ax + b->w - b->bor[1] - SCR_W, ay + b->bor[0], SCR_W, s->view_h - corner };
        view = s->view_h; content = s->content_h; pos = s->scroll;
    } else {
        *track = (struct ntos_rect){ ax + b->bor[3], ay + b->h - b->bor[2] - SCR_W, s->view_w - corner, SCR_W };
        view = s->view_w; content = s->content_w; pos = s->scroll_x;
    }
    int tl = axis == 0 ? track->h : track->w;
    int h = (int)((long long)tl * view / content);
    if (h < 16) h = 16;
    if (h > tl) h = tl;
    int mx = content - view;
    *tlen = h;
    *t0 = (axis == 0 ? track->y : track->x) + (mx > 0 ? (int)((long long)(tl - h) * pos / mx) : 0);
}

static void paint_scrollbar(struct pctx *p, const struct b_scroller *s, int ax, int ay)
{
    for (int axis = 0; axis < 2; axis++) {
        if (axis == 0 ? !can_y(s) : !can_x(s)) continue;
        struct ntos_rect tr, thumb;
        int t0, tl;
        scroll_geom(s, ax, ay, axis, &tr, &t0, &tl);
        ntos_fill_rect(p->gc, &tr, ntos_with_alpha(p->v->theme->border, 70));
        thumb = axis == 0 ? (struct ntos_rect){ tr.x + 2, t0, SCR_W - 4, tl } : (struct ntos_rect){ t0, tr.y + 2, tl, SCR_W - 4 };
        ntos_round_rect(p->gc, &thumb, (SCR_W - 4) / 2, ntos_scale_alpha(p->v->theme->text_dim, 170), 0);
    }
}

/* Paint order of the children: positioned boxes with a negative z-index, in-flow content, floats, then positioned boxes (by z-index). */
static int paint_class(const struct b_box *c)
{
    if (box_positioned(c)) return (c->style && c->style->z_index < 0) ? 0 : 3;
    return (c->flags & BF_FLOAT) ? 2 : 1;
}

static void paint_children(struct pctx *p, const struct b_box *b, int cx, int cy, int depth)
{
    for (int pass = 0; pass < 4; pass++)
        for (const struct b_box *c = b->first; c; c = c->next) {
            if (paint_class(c) != pass) continue;
            if (pass == 3 && p->pool && p->npool < PPOOL) {                       /* deferred to the end of the stacking context */
                struct pend *e = &p->pool[p->npool++];
                e->b = c; e->ox = cx; e->oy = cy; e->depth = depth + 1; e->z = c->style ? c->style->z_index : 0; e->clip = p->gc->clip; e->ord = box_ord(c);
                continue;
            }
            paint_box(p, c, cx, cy, depth + 1);
        }
}

static void pend_sort(struct pend *a, int from, int to)                      /* stable insertion sort by (z-index, document order) */
{
    for (int i = from + 1; i < to; i++) {
        struct pend t = a[i];
        int j = i - 1;
        while (j >= from && (a[j].z > t.z || (a[j].z == t.z && a[j].ord > t.ord))) { a[j + 1] = a[j]; j--; }
        a[j + 1] = t;
    }
}

static void paint_ctx(struct pctx *p, const struct b_box *b, int ox, int oy, int depth)
{
    int base = p->npool;
    paint_box(p, b, ox, oy, depth);
    pend_sort(p->pool, base, p->npool);
    for (int i = base; i < p->npool; i++) {
        struct pend e = p->pool[i];
        struct ntos_rect old = ntos_gc_push_clip(p->gc, &e.clip);
        if (box_is_ctx(e.b)) paint_ctx(p, e.b, e.ox, e.oy, e.depth);        /* a context of its own: its pending boxes go above everything found so far */
        else {                                                                   /* z-index:auto: not a context, what it finds joins this one */
            paint_box(p, e.b, e.ox, e.oy, e.depth);
            pend_sort(p->pool, i + 1, p->npool);
        }
        ntos_gc_restore_clip(p->gc, old);
    }
    p->npool = base;
}

static void paint_box(struct pctx *p, const struct b_box *b, int ox, int oy, int depth)
{
    struct ntos_gc *gc = p->gc;
    int ax = ox + b->x, ay = oy + b->y;
    switch (b->kind) {
    case BK_TEXT: paint_text(p, b, ax, ay); return;
    case BK_MARKER: paint_marker(p, b, ax, ay); return;
    case BK_IMG: paint_img(p, b, ax, ay); return;
    default: break;
    }
    int cx = ax, cy = ay;
    const struct b_style *s = b->style;
    if (b->kind == BK_BLOCK) {
        cx = ax + b->bor[3] + b->pad[3]; cy = ay + b->bor[0] + b->pad[0];
        int vis = !s || s->visibility == K_visible;
        if (vis && s && s->shadow && b->w > 0 && b->h > 0) paint_shadows(gc, s, b, ax, ay);
        struct ntos_rect br = { ax, ay, b->w, b->h }, cl;
        int onscreen = ntos_rect_intersect(&br, &gc->clip, &cl);
        if (vis && onscreen && s) {
            if (is_input(b, "radio")) {
                struct ntos_rect r = { ax, ay, b->w, b->h };
                ntos_round_rect(gc, &r, b->w / 2, s->bg, s->border_color[0]);
                paint_check(p, b, ax, ay);
            } else {
                int round = rr_any(s) && b->w > 0 && b->h > 0;
                int grad = s->bg_grad && b_gradient_paint(gc, s->bg_grad, ax, ay, b->w, b->h);
                if (round) { if (!grad) paint_rounded(gc, b, ax, ay, PR_BG); }
                else if (!grad && (s->bg >> 24)) fill(gc, ax, ay, b->w, b->h, s->bg);
                if (s->bg_image) paint_bg_image(p, b, ax, ay);
                if (round) paint_rounded(gc, b, ax, ay, PR_RING);
                else paint_borders(gc, b, ax, ay);
                if (is_input(b, "checkbox")) paint_check(p, b, ax, ay);
                if (b->node && b->node->tag == B_T_select) {                 /* drop-down chevron */
                    int mx = ax + b->w - b->bor[1] - 9, my = ay + b->h / 2;
                    ntos_line(gc, mx - 4, my - 2, mx, my + 2, s->color);
                    ntos_line(gc, mx, my + 2, mx + 4, my - 2, s->color);
                }
            }
        }
        if (s && (s->overflow_x != K_visible || s->overflow_y != K_visible)) {
            if (!onscreen) return;
            struct ntos_rect pr = { ax + b->bor[3], ay + b->bor[0], b->w - b->bor[3] - b->bor[1], b->h - b->bor[0] - b->bor[2] };
            struct ntos_rect old = ntos_gc_push_clip(gc, &pr);
            int old_ell = p->ell_right;
            if (s->text_overflow == K_ellipsis && s->overflow_x != K_visible) p->ell_right = ax + b->w - b->bor[1] - b->pad[1];
            if (depth < PDEPTH) paint_children(p, b, cx, cy, depth);
            p->ell_right = old_ell;
            for (const struct b_scroller *sc = p->L ? p->L->scrollers : 0; sc; sc = sc->next)
                if (sc->box == b) paint_scrollbar(p, sc, ax, ay);
            ntos_gc_restore_clip(gc, old);
            return;
        }
    }
    if (depth >= PDEPTH) return;
    paint_children(p, b, cx, cy, depth);
}

static const struct b_style *canvas_style(const struct b_layout *L, uint32_t *bg)
{
    const struct b_box *r = L->root;
    *bg = OPAQUE_WHITE;
    if (!r || !r->style) return 0;
    if (r->style->bg >> 24) { *bg = r->style->bg; return r->style; }
    for (const struct b_box *c = r->first; c; c = c->next)
        if (c->node && c->node->tag == B_T_body && c->style && (c->style->bg >> 24)) { *bg = c->style->bg; return c->style; }
    return 0;
}

void b_paint(struct ntos_gc *gc, const struct b_layout *L, const struct b_view *v, const struct b_paint_env *env)
{
    struct pctx p;
    b_svg_frame_begin();
    memset(&p, 0, sizeof p);
    p.gc = gc; p.v = v; p.env = env; p.L = L;
    if (v->sel_a.box && v->sel_b.box) {
        if (b_pos_cmp(v->sel_a, v->sel_b) <= 0) { p.sa = v->sel_a; p.sb = v->sel_b; } else { p.sa = v->sel_b; p.sb = v->sel_a; }
        if (!b_pos_cmp(p.sa, p.sb)) p.sa.box = 0;
    }
    p.flen = v->find ? strlen(v->find) : 0;
    uint32_t bg;
    canvas_style(L, &bg);
    struct ntos_rect all = gc->clip;
    ntos_fill_rect(gc, &all, bg | NTOS_M_ALPHA);
    struct pend pool[PPOOL];
    p.pool = pool;
    if (L->root) paint_ctx(&p, L->root, v->x, v->y, 0);
}

/* ---- hit testing --------------------------------------------------------------------------------------------- */
static uint32_t offset_at(const struct b_box *t, int relx)
{
    if (relx <= 0) return 0;
    if (relx >= t->w) return t->len;
    uint32_t k = (uint32_t)ntos_font_fit(t->font, t->text, (int)t->len, relx);
    if (k < t->len) {                                           /* round to the nearer character boundary */
        const char *s = t->text + k;
        ntos_utf8_next(&s, t->text + t->len);
        uint32_t k2 = (uint32_t)(s - t->text);
        int w0 = ntos_font_width(t->font, t->text, (int)k), w1 = ntos_font_width(t->font, t->text, (int)k2);
        if (relx - w0 > w1 - relx) k = k2;
    }
    return k;
}

/* Same stacking as painting: positioned boxes (z >= 0) are tested first, from the topmost, then the in-flow content. */
struct hctx { int px, py, npool; struct pend pool[PPOOL]; const struct b_box *res[PPOOL]; int rax[PPOOL], ray[PPOOL]; };

static const struct b_box *hit_ctx(struct hctx *h, const struct b_box *b, int ox, int oy, int depth, const struct ntos_rect *clip, int *ax_out, int *ay_out);

static const struct b_box *hit_rec(struct hctx *h, const struct b_box *b, int ox, int oy, int depth, const struct ntos_rect *clip, int *ax_out, int *ay_out)
{
    int px = h->px, py = h->py;
    int ax = ox + b->x, ay = oy + b->y;
    int inside = px >= ax && py >= ay && px < ax + b->w && py < ay + b->h;
    if (b->kind == BK_TEXT || b->kind == BK_IMG || b->kind == BK_MARKER) {
        if (!inside) return 0;
        *ax_out = ax; *ay_out = ay;
        return b;
    }
    if (depth > PDEPTH) return 0;
    int cx = ax, cy = ay;
    struct ntos_rect sub = *clip;
    if (b->kind == BK_BLOCK) {
        cx = ax + b->bor[3] + b->pad[3]; cy = ay + b->bor[0] + b->pad[0];
        const struct b_style *s = b->style;
        if (s && (s->overflow_x != K_visible || s->overflow_y != K_visible)) {
            if (!inside) return 0;
            struct ntos_rect pr = { ax + b->bor[3], ay + b->bor[0], b->w - b->bor[3] - b->bor[1], b->h - b->bor[0] - b->bor[2] };
            if (!ntos_rect_intersect(&pr, clip, &sub)) return 0;
        }
    }
    /* later siblings paint on top: scan floats then the rest, each from the last child backwards. Singly linked list, so
     * remember the best (last) hit while scanning forwards. Positioned boxes wait for the end of the stacking context. */
    const struct b_box *best = 0;
    int bx = 0, by = 0;
    static const int order[4] = { 3, 2, 1, 0 };                  /* topmost paint class first */
    for (int pass = 0; pass < 4 && !best; pass++) {
        for (const struct b_box *c = b->first; c; c = c->next) {
            if (paint_class(c) != order[pass]) continue;
            if (order[pass] == 3 && h->npool < PPOOL) {
                struct pend *e = &h->pool[h->npool++];
                e->b = c; e->ox = cx; e->oy = cy; e->depth = depth + 1; e->z = c->style ? c->style->z_index : 0; e->clip = sub; e->ord = box_ord(c);
                continue;
            }
            int tx, ty;
            const struct b_box *r = hit_rec(h, c, cx, cy, depth + 1, &sub, &tx, &ty);
            if (r) { best = r; bx = tx; by = ty; }
        }
    }
    if (best) { *ax_out = bx; *ay_out = by; return best; }
    if (inside && b->kind == BK_BLOCK) { *ax_out = ax; *ay_out = ay; return b; }
    return 0;
}

static const struct b_box *hit_ctx(struct hctx *h, const struct b_box *b, int ox, int oy, int depth, const struct ntos_rect *clip, int *ax_out, int *ay_out)
{
    int base = h->npool;
    int ax = 0, ay = 0;
    const struct b_box *inflow = hit_rec(h, b, ox, oy, depth, clip, &ax, &ay);
    pend_sort(h->pool, base, h->npool);
    /* Walk the boxes in paint order like painting does; a z-index:auto box is hit-tested right there (its own pending boxes join the list),
     * a box with a context of its own is looked at later, when the scan from the top reaches it. */
    for (int i = base; i < h->npool; i++) {
        struct pend e = h->pool[i];
        h->res[i] = 0;
        if (box_is_ctx(e.b)) continue;
        h->res[i] = hit_rec(h, e.b, e.ox, e.oy, e.depth, &e.clip, &h->rax[i], &h->ray[i]);
        pend_sort(h->pool, i + 1, h->npool);
    }
    int top = h->npool;
    const struct b_box *r = 0;
    for (int i = top - 1; i >= base && !r; i--) {                                /* topmost first */
        struct pend e = h->pool[i];
        if (h->px < e.clip.x || h->py < e.clip.y || h->px >= e.clip.x + e.clip.w || h->py >= e.clip.y + e.clip.h) continue;
        if (box_is_ctx(e.b)) r = hit_ctx(h, e.b, e.ox, e.oy, e.depth, &e.clip, ax_out, ay_out);
        else if (h->res[i]) { r = h->res[i]; *ax_out = h->rax[i]; *ay_out = h->ray[i]; }
    }
    h->npool = base;
    if (r) return r;
    *ax_out = ax; *ay_out = ay;
    return inflow;
}

int b_hit_test(const struct b_layout *L, int px, int py, struct b_hit *out)
{
    memset(out, 0, sizeof *out);
    if (!L->root) return 0;
    int ax = 0, ay = 0;
    struct hctx h;
    h.px = px; h.py = py; h.npool = 0;
    struct ntos_rect all = { -1000000, -1000000, 2000000, 2000000 };
    const struct b_box *hb = hit_ctx(&h, L->root, 0, 0, 0, &all, &ax, &ay);
    if (!hb) return 0;
    out->box = hb;
    out->link = hb->link;
    if (hb->kind == BK_TEXT) { out->pos.box = hb; out->pos.off = offset_at(hb, px - ax); }
    return 1;
}

struct near { int px, py; long long best; struct b_pos pos; int found; };
static int near_cb(const struct b_box *t, int ax, int ay, void *ud)
{
    struct near *n = ud;
    int dy = n->py < ay ? ay - n->py : n->py >= ay + t->h ? n->py - (ay + t->h - 1) : 0;
    int dx = n->px < ax ? ax - n->px : n->px >= ax + t->w ? n->px - (ax + t->w - 1) : 0;
    long long d = (long long)dy * 4096 + dx;                    /* rows dominate */
    if (!n->found || d < n->best) { n->best = d; n->found = 1; n->pos.box = t; n->pos.off = offset_at(t, n->px - ax); }
    return 0;
}

int b_nearest_pos(const struct b_layout *L, int px, int py, struct b_pos *out)
{
    struct near n = { px, py, 0, { 0, 0 }, 0 };
    if (L->root) visit_text(L->root, 0, 0, 0, near_cb, &n);
    *out = n.pos;
    return n.found;
}

void b_word_at(struct b_pos p, struct b_pos *a, struct b_pos *b)
{
    *a = *b = p;
    if (!p.box) return;
    const char *t = p.box->text;
    uint32_t n = p.box->len, s = p.off, e = p.off;
    if (s > n) s = e = n;
    while (s > 0 && t[s - 1] != ' ') s--;
    while (e < n && t[e] != ' ') e++;
    a->off = s; b->off = e;
}

/* ---- find ---------------------------------------------------------------------------------------------------- */
struct fctx {
    const char *needle; size_t nl;
    const struct b_pos *after; int back;
    int count;
    struct b_pos first, last, next, prev; int py_first, py_last, py_next, py_prev;
    int have_first, have_next, have_prev;
};
static int find_cb(const struct b_box *t, int ax, int ay, void *ud)
{
    struct fctx *f = ud;
    (void)ax;
    uint32_t at = 0, from = 0;
    while (frag_find(t, f->needle, f->nl, from, &at)) {
        struct b_pos m = { t, at };
        f->count++;
        if (!f->have_first) { f->first = m; f->py_first = ay; f->have_first = 1; }
        f->last = m; f->py_last = ay;
        if (f->after) {
            if (!f->have_next && b_pos_cmp(m, *f->after) > 0) { f->next = m; f->py_next = ay; f->have_next = 1; }
            if (b_pos_cmp(m, *f->after) < 0) { f->prev = m; f->py_prev = ay; f->have_prev = 1; }
        }
        from = at + 1;
    }
    return 0;
}

int b_find_next(const struct b_layout *L, const char *needle, const struct b_pos *after, int backwards, struct b_pos *out, int *page_y)
{
    struct fctx f;
    memset(&f, 0, sizeof f);
    f.needle = needle; f.nl = needle ? strlen(needle) : 0; f.after = after; f.back = backwards;
    if (!L->root || !f.nl) return 0;
    visit_text(L->root, 0, 0, 0, find_cb, &f);
    if (!f.have_first) return 0;
    const struct b_pos *r; int y;
    if (!after) { r = backwards ? &f.last : &f.first; y = backwards ? f.py_last : f.py_first; }
    else if (backwards) { if (f.have_prev) { r = &f.prev; y = f.py_prev; } else { r = &f.last; y = f.py_last; } }
    else if (f.have_next) { r = &f.next; y = f.py_next; } else { r = &f.first; y = f.py_first; }
    *out = *r;
    if (page_y) *page_y = y;
    return 1;
}

int b_find_count(const struct b_layout *L, const char *needle)
{
    struct fctx f;
    memset(&f, 0, sizeof f);
    f.needle = needle; f.nl = needle ? strlen(needle) : 0;
    if (!L->root || !f.nl) return 0;
    visit_text(L->root, 0, 0, 0, find_cb, &f);
    return f.count;
}

/* ---- text extraction ----------------------------------------------------------------------------------------- */
struct xctx {
    struct b_pos a, b;
    char *buf; size_t cap, n;
    const struct b_box *prev; int prev_ay, prev_end;
};
static void xput(struct xctx *x, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) { if (x->n + 1 < x->cap) x->buf[x->n] = s[i]; x->n++; }
}
static int extract_cb(const struct b_box *t, int ax, int ay, void *ud)
{
    struct xctx *x = ud;
    struct b_pos lo = { t, 0 }, hi = { t, t->len };
    if (b_pos_cmp(hi, x->a) < 0 || (t != x->a.box && b_pos_cmp(lo, x->a) < 0)) return 0;
    if (b_pos_cmp(lo, x->b) > 0) return 1;
    uint32_t s0 = t == x->a.box ? x->a.off : 0, s1 = t == x->b.box ? x->b.off : t->len;
    if (s1 <= s0) return t == x->b.box;
    if (x->prev) {
        if (ay != x->prev_ay) xput(x, "\n", 1);
        else if (ax > x->prev_end) xput(x, " ", 1);
    }
    xput(x, t->text + s0, s1 - s0);
    x->prev = t; x->prev_ay = ay; x->prev_end = ax + t->w;
    return t == x->b.box;
}

size_t b_extract_text(const struct b_layout *L, struct b_pos a, struct b_pos b, char *buf, size_t cap)
{
    struct xctx x;
    memset(&x, 0, sizeof x);
    x.buf = buf; x.cap = cap;
    if (b_pos_cmp(a, b) <= 0) { x.a = a; x.b = b; } else { x.a = b; x.b = a; }
    if (L->root && x.a.box && x.b.box) visit_text(L->root, 0, 0, 0, extract_cb, &x);
    if (cap) buf[x.n < cap ? x.n : cap - 1] = 0;
    return x.n < cap ? x.n : cap ? cap - 1 : 0;
}

/* ---- form controls ----------------------------------------------------------------------------------------------- */
static void ctl_rec(const struct b_box *b, int ox, int oy, int depth, struct b_ctlbox *out, int max, int *n)
{
    int ax = ox + b->x, ay = oy + b->y;
    int cx = b->kind == BK_BLOCK ? ax + b->bor[3] + b->pad[3] : ax, cy = b->kind == BK_BLOCK ? ay + b->bor[0] + b->pad[0] : ay;
    if (b->kind == BK_BLOCK && b->node && (b->node->tag == B_T_input || b->node->tag == B_T_textarea || b->node->tag == B_T_select || b->node->tag == B_T_button || b->node->tag == B_T_summary) && *n < max) {
        struct b_ctlbox *c = &out[(*n)++];
        c->node = b->node; c->style = b->style;
        c->x = ax; c->y = ay; c->w = b->w; c->h = b->h;
        c->cx = cx; c->cy = cy;
        c->cw = b->w - b->bor[3] - b->pad[3] - b->bor[1] - b->pad[1];
        c->ch = b->h - b->bor[0] - b->pad[0] - b->bor[2] - b->pad[2];
    }
    if (depth >= PDEPTH) return;
    for (const struct b_box *c = b->first; c; c = c->next) ctl_rec(c, cx, cy, depth + 1, out, max, n);
}

int b_layout_controls(const struct b_layout *L, struct b_ctlbox *out, int max)
{
    int n = 0;
    if (L && L->root) ctl_rec(L->root, 0, 0, 0, out, max, &n);
    return n;
}

/* ---- element rectangles for scripts (getBoundingClientRect and friends) ------------------------------------------- */
static void rect_rec(const struct b_box *b, int ox, int oy, int depth, const uint32_t *ids, int n, int (*r)[4], uint8_t *got)
{
    int ax = ox + b->x, ay = oy + b->y;
    int cx = b->kind == BK_BLOCK ? ax + b->bor[3] + b->pad[3] : ax, cy = b->kind == BK_BLOCK ? ay + b->bor[0] + b->pad[0] : ay;
    if (b->node && b->kind != BK_TEXT && b->kind != BK_MARKER)
        for (int i = 0; i < n; i++) {
            if (ids[i] != b->node->id) continue;
            if (!got[i]) { r[i][0] = ax; r[i][1] = ay; r[i][2] = b->w; r[i][3] = b->h; got[i] = 1; }
            else {                                                     /* more boxes (a wrapped inline): the union */
                int x1 = r[i][0] + r[i][2], y1 = r[i][1] + r[i][3], bx1 = ax + b->w, by1 = ay + b->h;
                if (ax < r[i][0]) r[i][0] = ax;
                if (ay < r[i][1]) r[i][1] = ay;
                r[i][2] = (bx1 > x1 ? bx1 : x1) - r[i][0]; r[i][3] = (by1 > y1 ? by1 : y1) - r[i][1];
            }
        }
    if (depth >= PDEPTH) return;
    for (const struct b_box *c = b->first; c; c = c->next) rect_rec(c, cx, cy, depth + 1, ids, n, r, got);
}

int b_layout_node_rects(const struct b_layout *L, const uint32_t *ids, int n, int (*r)[4])
{
    uint8_t got[B_RECT_MAX];
    int found = 0;
    if (n > B_RECT_MAX) n = B_RECT_MAX;
    for (int i = 0; i < n; i++) { got[i] = 0; r[i][0] = r[i][1] = r[i][2] = r[i][3] = 0; }
    if (L && L->root && n > 0) rect_rec(L->root, 0, 0, 0, ids, n, r, got);
    for (int i = 0; i < n; i++) found += got[i];
    return found;
}

/* ---- inner scrolling (wheel, bar clicks, thumb drags) ---------------------------------------------------------- */
static void box_origin(const struct b_box *b, int *x, int *y)
{
    int ax = b->x, ay = b->y, guard = 0;
    for (const struct b_box *q = b->parent; q && guard++ < 256; q = q->parent) { ax += q->x + b_box_content_x(q); ay += q->y + b_box_content_y(q); }
    *x = ax; *y = ay;
}

/* Innermost (smallest) scroller whose box contains the point, passing the test: which = 0 any, 1 able to move by (dx, dy),
 * 2 under a bar (the point decides which one). */
static struct b_scroller *scroller_at(struct b_layout *L, int px, int py, int which, int dx, int dy)
{
    struct b_scroller *best = 0;
    long long best_area = 0;
    for (struct b_scroller *s = L->scrollers; s; s = s->next) {
        int ax, ay;
        box_origin(s->box, &ax, &ay);
        const struct b_box *b = s->box;
        if (px < ax || py < ay || px >= ax + b->w || py >= ay + b->h) continue;
        if (which == 1) {
            int my = s->content_h - s->view_h, mx = s->content_w - s->view_w;
            int oky = (dy > 0 && s->scroll < my) || (dy < 0 && s->scroll > 0);
            int okx = (dx > 0 && s->scroll_x < mx) || (dx < 0 && s->scroll_x > 0);
            if (!oky && !okx) continue;
        } else if (which == 2) {
            int onv = can_y(s) && px >= ax + b->w - b->bor[1] - SCR_W && px < ax + b->w - b->bor[1];
            int onh = can_x(s) && py >= ay + b->h - b->bor[2] - SCR_W && py < ay + b->h - b->bor[2];
            if (!onv && !onh) continue;
        }
        long long area = (long long)b->w * b->h;
        if (!best || area < best_area) { best = s; best_area = area; }
    }
    return best;
}

struct b_scroller *b_scroller_at(struct b_layout *L, int px, int py) { return scroller_at(L, px, py, 0, 0, 0); }

int b_scroll_wheel(struct b_layout *L, int px, int py, int dx, int dy)
{
    struct b_scroller *s = scroller_at(L, px, py, 1, dx, dy);
    return s ? b_scroller_move(s, dx, dy) : 0;
}

int b_scroll_press(struct b_layout *L, int px, int py, struct b_sdrag *d)
{
    struct b_scroller *s = scroller_at(L, px, py, 2, 0, 0);
    if (!s) return 0;
    int ax, ay, t0, tl;
    struct ntos_rect tr;
    box_origin(s->box, &ax, &ay);
    for (int axis = 0; axis < 2; axis++) {
        if (axis == 0 ? !can_y(s) : !can_x(s)) continue;
        scroll_geom(s, ax, ay, axis, &tr, &t0, &tl);
        if (px < tr.x || py < tr.y || px >= tr.x + tr.w || py >= tr.y + tr.h) continue;
        int c = axis == 0 ? py : px;
        if (c >= t0 && c < t0 + tl) { d->s = s; d->axis = axis; d->grab = c - t0; return 1; }
        int step = (axis == 0 ? s->view_h : s->view_w) * 9 / 10 * (c < t0 ? -1 : 1);
        if (axis == 0) b_scroller_set(s, s->scroll + step); else b_scroller_setx(s, s->scroll_x + step);
        return 2;
    }
    return 0;
}

void b_scroll_drag(const struct b_sdrag *d, int px, int py)
{
    struct b_scroller *s = d->s;
    int ax, ay, t0, tl;
    struct ntos_rect tr;
    box_origin(s->box, &ax, &ay);
    scroll_geom(s, ax, ay, d->axis, &tr, &t0, &tl);
    int c = d->axis == 0 ? py : px, track = d->axis == 0 ? tr.h : tr.w, start = d->axis == 0 ? tr.y : tr.x;
    int range = track - tl, mx = d->axis == 0 ? s->content_h - s->view_h : s->content_w - s->view_w;
    if (range <= 0) return;
    int v = (int)((long long)(c - d->grab - start) * mx / range);
    if (d->axis == 0) b_scroller_set(s, v); else b_scroller_setx(s, v);
}
