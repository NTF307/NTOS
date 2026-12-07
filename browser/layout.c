/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Box tree construction. See layout.h for the model and docs/design/browser-m8.md for the plan.
 *
 * Structure: layout_box() resolves one box (box model, width, children, height, margin collapsing); its content is filled
 * by flow_fill() (block + inline formatting), table_fill() or flex_fill(). Inline content is gathered into an item list
 * (text runs, atoms, breaks, floats) per block flow and broken into lines by flush_inline(). intr_*() compute min/max
 * content widths for shrink-to-fit, tables and flex without building boxes. */
#include "layout.h"
#include "svg.h"

#define IS_REPL(n) ((n)->tag == B_T_img || (n)->tag == B_T_svg)          /* replaced elements: laid out as a box of known size, painted by paint.c */
#include <string.h>

#define AUTO ((int)0x80000000)
#define NSTY(n) ((const struct b_style *)(n)->style)
#define MAXDEPTH 80
#define MAXCOLS 64
#define MAXROWS 4096
#define MAXFLEX 1000                                    /* items of a flex or grid container that take part (the rest is dropped) */

enum { IT_RUN, IT_ATOM, IT_BR, IT_FLOAT, IT_GAP };      /* IT_GAP: horizontal margin/padding/border of an inline element, width in len */

struct item {
    uint8_t kind, preserve, nobreak;
    const char *text; uint32_t len;
    const struct b_style *st;
    const struct ntos_font *font;
    const struct b_node *link, *tn;
    int16_t rx, ry;                                     /* position: relative offset of the inline element(s) around it */
    uint32_t bg;
    struct b_box *box;
};

/* position: absolute / fixed boxes are taken out of the flow; they are queued on the nearest positioned ancestor (the containing block)
 * and laid out when that box has its final size. */
struct absq {
    const struct b_node *n;
    const struct b_style *s;
    const struct b_box *fbox;                           /* block whose flow the element sat in: gives the static position */
    int sy;
    struct absq *next;
};
struct cbinfo { struct absq *head, *tail; struct cbinfo *up; };

struct fl { int x, y, w, h; uint8_t side; };            /* side 0 = left, 1 = right; BFC coordinates */
struct bfc { struct fl *f; int n, cap; int bottom, miny; };

struct ctx {
    struct b_layout *L;
    struct b_arena *a;
    struct b_arena scratch; int sdepth;
    const struct b_layout_env *env;
    int vw, vh, depth;
    struct item *items; int nitems, cap;
    struct b_box sink;
    int mk_n, mk_valid;                                 /* list marker handed from place_block to layout_box */
    const struct b_node *cur_tn;                        /* text node being added (see struct b_box tn) */
    struct cbinfo *cb, *icb;                            /* containing block for absolute boxes, and the root (fixed) */
    int rel_x, rel_y;                                   /* accumulated position: relative offset of the inline elements being walked */
};

struct flow {
    struct ctx *c;
    struct b_box *box;
    const struct b_style *st;
    int cw, defh;                                       /* content width; definite content height or -1 */
    int y, pend_mb, top_open, esc_mt;
    int ibase, first_line;
    struct bfc *bfc; int ox, oy;                        /* origin of this content box in BFC coordinates */
    int list_n;
    struct b_box *defer[8]; int ndefer;                 /* floats waiting for the current line to end */
    int inside_mk;                                      /* list-style-position: inside marker number, 0 = none */
};

struct line {
    struct b_box *lb;
    int open, y0, x0, avail, cur, pend, above, below, nfrag, cur_item, cur_end;
    struct b_box *curfrag;
};

/* ---- small helpers ----------------------------------------------------------------------------------------------- */
static int px(int32_t v) { return v >= 0 ? (v + 32) / V_FP : -((-v + 32) / V_FP); }
static int rl(const struct b_len *l, int base)
{
    if (l->kind == L_PX) return px(l->v);
    if (l->kind == L_PCT) return base < 0 ? AUTO : (int)((int64_t)l->v * base / (100 * V_FP));
    if (l->kind == L_CALC) return base < 0 ? AUTO : (int)((int64_t)l->v * base / (100 * V_FP)) + px(l->add);
    return AUTO;
}
static int nz(int v) { return v == AUTO ? 0 : v; }
static int imax(int a, int b) { return a > b ? a : b; }
static int imin(int a, int b) { return a < b ? a : b; }
static int mcoll(int a, int b)
{
    if (a >= 0 && b >= 0) return imax(a, b);
    if (a < 0 && b < 0) return imin(a, b);
    return a + b;
}

const struct ntos_font *b_style_font(const struct b_style *s)
{
    if (s->font_mono) return ntos_font_get(NTOS_FONT_MONO);
    int p = s->font_px / V_FP;
    if (p <= 12) return ntos_font_get(NTOS_FONT_UI_SMALL);
    if (p <= 17) return ntos_font_get(s->font_bold ? NTOS_FONT_UI_BOLD : NTOS_FONT_UI);
    return ntos_font_get(NTOS_FONT_UI_LARGE);
}

static int style_lh(const struct b_style *s, const struct ntos_font *f)
{
    int lh;
    if (s->line_height_num) lh = (int)((int64_t)s->line_height_num * s->font_px / ((int64_t)V_FP * V_FP));
    else if (s->line_height >= 0) lh = px(s->line_height);
    else lh = ntos_font_line(f);
    return lh < 1 ? 1 : lh;
}

static int fw(const struct ntos_font *f, const char *s, size_t n) { return ntos_font_width(f, s, (int)n); }
static int spw(const struct ntos_font *f) { return ntos_font_width(f, " ", 1); }

int b_box_content_x(const struct b_box *b) { return b->bor[3] + b->pad[3]; }
int b_box_content_y(const struct b_box *b) { return b->bor[0] + b->pad[0]; }

static struct b_box *newbox(struct ctx *c, int kind)
{
    struct b_box *b = b_alloc(c->a, sizeof *b);
    if (!b) { memset(&c->sink, 0, sizeof c->sink); b = &c->sink; }
    b->kind = (uint8_t)kind;
    return b;
}
static void append(struct ctx *c, struct b_box *p, struct b_box *ch)
{
    if (ch == &c->sink || p == &c->sink) return;
    ch->parent = p; ch->next = 0;
    if (p->last) p->last->next = ch; else p->first = ch;
    p->last = ch;
}

static const struct b_style *style_of(const struct b_node *n)
{
    for (; n; n = n->parent) if (n->type == B_NODE_ELEMENT && n->style) return n->style;
    return 0;
}

static int attr_int(const struct b_node *n, const char *name, int dflt)
{
    const char *v = b_attr(n, name);
    if (!v) return dflt;
    while (b_isspace((unsigned char)*v)) v++;
    if (!b_isdigit((unsigned char)*v)) return dflt;
    int r = 0;
    while (b_isdigit((unsigned char)*v) && r < 100000) r = r * 10 + (*v++ - '0');
    return r;
}

static void *arr_grow(struct b_arena *a, void *old, int n, int *cap, size_t esz)
{
    int nc = *cap ? *cap * 2 : 16;
    void *p = b_alloc(a, (size_t)nc * esz);
    if (!p) return 0;
    if (old && n) memcpy(p, old, (size_t)n * esz);
    *cap = nc;
    return p;
}

static struct item *item_add(struct ctx *c, int kind)
{
    if (c->nitems == c->cap) {
        struct item *p = arr_grow(c->a, c->items, c->nitems, &c->cap, sizeof *p);
        if (!p) return 0;
        c->items = p;
    }
    struct item *it = &c->items[c->nitems++];
    memset(it, 0, sizeof *it);
    it->kind = (uint8_t)kind;
    it->rx = (int16_t)imin(imax(c->rel_x, -32000), 32000); it->ry = (int16_t)imin(imax(c->rel_y, -32000), 32000);
    return it;
}

/* ---- text preparation -------------------------------------------------------------------------------------------- */
static int preserves(const struct b_style *s) { return s->white_space == K_pre || s->white_space == K_pre_wrap || s->white_space == K_break_spaces; }

/* Collapsed (or preserved) copy of a text node's content with text-transform applied; NULL on failure. */
static char *prep_text(struct b_arena *a, const char *t, size_t len, const struct b_style *s, size_t *outn)
{
    char *o = b_alloc(a, len + 2);
    if (!o) return 0;
    size_t k = 0;
    int keep = preserves(s), nl = (s->white_space == K_pre_line), lastsp = 0, cap = 1;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)t[i];
        if (ch == '\n' && (keep || nl)) { o[k++] = '\n'; lastsp = 0; cap = 1; continue; }
        if (ch == '\t' || ch == '\r' || ch == '\f' || ch == '\n') ch = ' ';
        if (ch == ' ' && !keep) { if (lastsp) continue; lastsp = 1; o[k++] = ' '; cap = 1; continue; }
        lastsp = 0;
        if (s->text_transform == K_uppercase && ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 32);
        else if (s->text_transform == K_lowercase && ch >= 'A' && ch <= 'Z') ch = (unsigned char)(ch + 32);
        else if (s->text_transform == K_capitalize) { if (cap && ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 32); }
        cap = ch == ' ';
        o[k++] = (char)ch;
    }
    o[k] = 0;
    *outn = k;
    return o;
}

/* ---- images and form controls ------------------------------------------------------------------------------------ */
static void img_size(struct ctx *c, const struct b_node *n, const struct b_style *s, int cbw, int *ow, int *oh, int *known)
{
    int nw = 0, nh = 0, have = 0;
    if (n->tag == B_T_svg) { b_svg_size(n, &nw, &nh); have = 1; }
    else if (c->env && c->env->image_size && c->env->image_size(c->env->user, n, &nw, &nh) && nw > 0 && nh > 0) have = 1;
    int w = rl(&s->width, cbw), h = rl(&s->height, -1);
    if (w == AUTO) { w = attr_int(n, "width", AUTO); }
    if (h == AUTO) { h = attr_int(n, "height", AUTO); }
    if (s->aspect > 0) {                                                            /* aspect-ratio replaces the natural ratio */
        if (w != AUTO && h == AUTO) h = (int)((int64_t)w * 4096 / s->aspect);
        else if (h != AUTO && w == AUTO) w = (int)((int64_t)h * s->aspect / 4096);
        else if (w == AUTO && h == AUTO && have) { w = nw; h = (int)((int64_t)nw * 4096 / s->aspect); }
    }
    if (w != AUTO && h == AUTO) h = have ? (int)((int64_t)w * nh / nw) : 0;
    else if (h != AUTO && w == AUTO) w = have ? (int)((int64_t)h * nw / nh) : 0;
    else if (w == AUTO) { w = have ? nw : 0; h = have ? nh : 0; }
    int mw = rl(&s->max_w, cbw);
    if (mw != AUTO && w > mw && w > 0) { h = (int)((int64_t)h * mw / w); w = mw; }
    if (w == 0 && h == 0 && !have) *known = 0; else *known = 1;
    *ow = w < 0 ? 0 : w; *oh = h < 0 ? 0 : h;
}

static int is_textual_input(const struct b_node *n)
{
    const char *t = b_attr(n, "type");
    if (!t) return 1;
    return b_streq_ci(t, "text") || b_streq_ci(t, "search") || b_streq_ci(t, "email") || b_streq_ci(t, "url") || b_streq_ci(t, "tel") ||
           b_streq_ci(t, "password") || b_streq_ci(t, "number") || !(b_streq_ci(t, "submit") || b_streq_ci(t, "reset") || b_streq_ci(t, "button") ||
           b_streq_ci(t, "checkbox") || b_streq_ci(t, "radio") || b_streq_ci(t, "image") || b_streq_ci(t, "file") || b_streq_ci(t, "range") || b_streq_ci(t, "color"));
}
static int is_checkish(const struct b_node *n)
{
    const char *t = b_attr(n, "type");
    return t && (b_streq_ci(t, "checkbox") || b_streq_ci(t, "radio"));
}

/* Text shown inside a form control (input value, select's chosen option) or NULL for ordinary elements. */
static const char *ctl_text(struct ctx *c, const struct b_node *n)
{
    if (n->tag == B_T_input) {
        const char *t = b_attr(n, "type"), *v = b_attr(n, "value");
        if (is_checkish(n) || (t && b_streq_ci(t, "file"))) return "";                 /* a file input is drawn by the browser window */
        if (t && b_streq_ci(t, "submit") && !v) return "Submit";
        if (t && b_streq_ci(t, "reset") && !v) return "Reset";
        if (t && b_streq_ci(t, "password") && v) {
            size_t l = strlen(v);
            char *o = b_alloc(c->a, l * 3 + 1);
            if (!o) return "";
            size_t k = 0;
            for (size_t i = 0; i < l; i++) { if (((unsigned char)v[i] & 0xC0) == 0x80) continue; o[k++] = (char)0xE2; o[k++] = (char)0x80; o[k++] = (char)0xA2; }
            return o;
        }
        if (v && *v) return v;
        const char *ph = b_attr(n, "placeholder");
        return ph ? ph : "";
    }
    if (n->tag == B_T_select) {
        const struct b_node *first = 0, *sel = 0;
        for (const struct b_node *o = n->first; o; o = o->next) {
            const struct b_node *cand = o->tag == B_T_optgroup ? o->first : o;
            for (; cand; cand = o->tag == B_T_optgroup ? cand->next : 0) {
                if (cand->tag != B_T_option) continue;
                if (!first) first = cand;
                if (b_attr(cand, "selected")) sel = cand;
            }
        }
        if (!sel) sel = first;
        if (!sel) return "";
        char *buf = b_alloc(c->a, 256);
        if (!buf) return "";
        b_text_content(sel, buf, 255);
        return buf;
    }
    return 0;
}

/* Fixed content size of controls whose width/height do not come from their content. Returns 1 if set. */
static int ctl_size(const struct b_node *n, const struct b_style *s, int *w, int *h)
{
    const struct ntos_font *f = b_style_font(s);
    if (n->tag == B_T_input) {
        if (is_checkish(n)) { *w = *h = 13; return 1; }
        { const char *t = b_attr(n, "type"); if (t && b_streq_ci(t, "file")) { *w = 32 * fw(f, "0", 1); *h = style_lh(s, f); return 1; } }     /* "Choose file" and the name, drawn by the browser window */
        if (is_textual_input(n)) { *w = attr_int(n, "size", 20) * fw(f, "0", 1); *h = style_lh(s, f); return 1; }     /* one line even when empty */
    }
    if (n->tag == B_T_textarea) {
        *w = attr_int(n, "cols", 20) * fw(f, "0", 1);
        *h = attr_int(n, "rows", 2) * style_lh(s, f);
        return 1;
    }
    return 0;
}

/* ---- floats ------------------------------------------------------------------------------------------------------ */
/* Edges left/right available for a band [y, y+h) of flow f (flow content coordinates). Returns 1 if a float intersects; *nb = lowest
 * y at which the intersecting set shrinks (the smallest bottom among the intersecting floats). */
static int band(const struct flow *f, int y, int h, int *L, int *R, int *nb)
{
    int hit = 0, best = 0x7fffffff;
    *L = 0; *R = f->cw;
    int gy = f->oy + y;
    if (h < 1) h = 1;
    for (int i = 0; i < f->bfc->n; i++) {
        const struct fl *q = &f->bfc->f[i];
        if (q->y >= gy + h || q->y + q->h <= gy) continue;
        hit = 1;
        if (q->y + q->h - f->oy < best) best = q->y + q->h - f->oy;
        if (q->side == 0) *L = imax(*L, q->x + q->w - f->ox); else *R = imin(*R, q->x - f->ox);
    }
    *nb = best;
    return hit;
}

static void float_place(struct flow *f, struct b_box *b, int side, int clear_y)
{
    struct ctx *c = f->c;
    int mt = nz(b->mar[0]), mb = nz(b->mar[2]), ml = nz(b->mar[3]), mr = nz(b->mar[1]);
    int w = b->w + ml + mr, h = b->h + mt + mb;
    int y = imax(f->y + f->pend_mb, f->bfc->miny - f->oy);
    y = imax(y, clear_y);
    int L, R, nb;
    for (int guard = 0; guard < 4096; guard++) {
        int hit = band(f, y, h, &L, &R, &nb);
        if (!hit || R - L >= w) break;
        y = nb;
    }
    if (f->bfc->n == f->bfc->cap) {
        struct fl *p = arr_grow(c->a, f->bfc->f, f->bfc->n, &f->bfc->cap, sizeof *p);
        if (p) f->bfc->f = p;
    }
    int x = side == 0 ? L : R - w;
    if (f->bfc->n < f->bfc->cap) {
        struct fl *q = &f->bfc->f[f->bfc->n++];
        q->x = f->ox + x; q->y = f->oy + y; q->w = w; q->h = h; q->side = (uint8_t)side;
    }
    f->bfc->miny = imax(f->bfc->miny, f->oy + y);
    f->bfc->bottom = imax(f->bfc->bottom, f->oy + y + h);
    b->x = x + ml; b->y = y + mt;
    b->flags |= BF_FLOAT;
    append(c, f->box, b);
}

static int clear_target(const struct flow *f, const struct b_style *s)
{
    if (s->clear == K_none) return 0;
    int t = 0;
    for (int i = 0; i < f->bfc->n; i++) {
        const struct fl *q = &f->bfc->f[i];
        if (s->clear == K_both || (s->clear == K_left && q->side == 0) || (s->clear == K_right && q->side == 1)) t = imax(t, q->y + q->h - f->oy);
    }
    return t;
}

/* ---- forward declarations ---------------------------------------------------------------------------------------- */
static struct b_box *layout_box(struct ctx *c, struct flow *pf, const struct b_node *n, const struct b_style *s,
                                int cbw, int cbh, int forced_bw, int shrink, int x_est, int y_est, int lflags);
static void flow_fill(struct flow *f, const struct b_node *n);
static void table_fill(struct flow *f, const struct b_node *n);
static void flex_fill(struct flow *f, const struct b_node *n);
static void intr_box(struct ctx *c, const struct b_node *n, const struct b_style *s, int *mn, int *mx);       /* outer (margin box) */
static void intr_content(struct ctx *c, const struct b_node *n, const struct b_style *s, int *mn, int *mx);   /* content box */

enum { LF_NO_LEFT_BORDER = 1, LF_NO_TOP_BORDER = 2 };

/* ---- inline layout ----------------------------------------------------------------------------------------------- */
static void ln_open(struct flow *f, struct line *ln)
{
    const struct ntos_font *sf = b_style_font(f->st);
    int lh = style_lh(f->st, sf), fh = sf->ascent + sf->descent;
    int L, R, nb;
    f->top_open = 0;
    f->y += f->pend_mb; f->pend_mb = 0;
    band(f, f->y, lh, &L, &R, &nb);
    if (R < L) R = L;                                   /* floats wider than the box leave no room, not negative room */
    ln->open = 1; ln->lb = 0; ln->y0 = f->y;
    ln->x0 = L; ln->avail = R - L; ln->cur = 0; ln->pend = 0; ln->nfrag = 0; ln->cur_item = -1; ln->curfrag = 0;
    int half = (lh - fh) >> 1;
    ln->above = half + sf->ascent; ln->below = lh - ln->above;
    if (f->first_line) {
        int ind = rl(&f->st->text_indent, f->cw);
        if (ind != AUTO) ln->cur = ind;
        f->first_line = 0;
    }
}

static void ln_close(struct flow *f, struct line *ln)
{
    struct ctx *c = f->c;
    if (!ln->open) return;
    if (!ln->lb) ln->lb = newbox(c, BK_LINE);
    struct b_box *lb = ln->lb;
    int lh = ln->above + ln->below, shift = 0, freew = ln->avail - ln->cur;
    if (freew > 0) {
        if (f->st->text_align == K_center) shift = freew / 2;
        else if (f->st->text_align == K_right) shift = freew;
    }
    for (struct b_box *ch = lb->first; ch; ch = ch->next) {
        ch->x += shift + ch->rx;
        ch->y = ln->above - ch->base - ch->raise + ch->ry;
    }
    lb->x = ln->x0; lb->y = ln->y0; lb->w = ln->avail; lb->h = lh;
    append(c, f->box, lb);
    f->y = ln->y0 + lh;
    ln->open = 0; ln->lb = 0; ln->curfrag = 0; ln->nfrag = 0;
    /* floats that were waiting for the line to end */
    for (int i = 0; i < f->ndefer; i++) float_place(f, f->defer[i], f->defer[i]->aux, clear_target(f, f->defer[i]->style));
    f->ndefer = 0;
}

static void ln_note(struct line *ln, struct b_box *fr, int above, int below)
{
    (void)fr;
    if (above > ln->above) ln->above = above;
    if (below > ln->below) ln->below = below;
}

static int raise_of(const struct b_style *s)
{
    int p = s->font_px / V_FP;
    if (s->vertical_align == K_sub) return -(p / 5);
    if (s->vertical_align == K_super) return p / 3;
    return 0;
}

static void new_line_if_needed(struct flow *f, struct line *ln) { if (!ln->open) ln_open(f, ln); }

/* Add text [p,q) of run `idx` to the line (the caller guarantees it fits or must be split). */
static void put_text(struct flow *f, struct line *ln, int idx, int p, int q, int wq)
{
    struct ctx *c = f->c;
    struct item *it = &c->items[idx];
    if (!ln->lb) ln->lb = newbox(c, BK_LINE);
    if (ln->curfrag && ln->cur_item == idx && ln->pend > 0 && ln->cur_end + 1 == p) {
        struct b_box *fr = ln->curfrag;
        fr->len = (uint32_t)(it->text + q - fr->text);
        fr->w = fw(it->font, fr->text, fr->len);
        ln->cur = fr->x + fr->w;
    } else {
        struct b_box *fr = newbox(c, BK_TEXT);
        const struct b_style *st = it->st;
        int lh = style_lh(st, it->font), fh = it->font->ascent + it->font->descent;
        fr->flags = BF_INLINE; fr->style = st; fr->text = it->text + p; fr->len = (uint32_t)(q - p); fr->font = it->font;
        fr->color = st->color; fr->bg = it->bg; fr->link = it->link; fr->tn = it->tn; fr->rx = it->rx; fr->ry = it->ry;
        fr->deco = st->text_decoration == K_underline || st->text_decoration == K_line_through ? (uint8_t)st->text_decoration : 0;
        fr->x = ln->cur + ln->pend; fr->w = wq; fr->h = lh;
        fr->base = (int16_t)(((lh - fh) >> 1) + it->font->ascent);
        fr->raise = (int16_t)raise_of(st);
        ln_note(ln, fr, fr->base + fr->raise, lh - fr->base - fr->raise);
        if (fr != &c->sink) append(c, ln->lb, fr);
        ln->curfrag = fr; ln->cur = fr->x + fr->w;
    }
    ln->nfrag++; ln->pend = 0; ln->cur_item = idx; ln->cur_end = q;
}

static void place_word(struct flow *f, struct line *ln, int idx, int p, int q)
{
    struct ctx *c = f->c;
    const char *t;
    int w, pend_w;
    for (int guard = 0; guard < 100000; guard++) {
        struct item *it = &c->items[idx];
        t = it->text;
        new_line_if_needed(f, ln);
        w = fw(it->font, t + p, (size_t)(q - p));
        pend_w = ln->nfrag ? ln->pend : 0;
        if (ln->nfrag && ln->cur + pend_w + w > ln->avail) { ln_close(f, ln); ln->pend = 0; continue; }
        if (!ln->nfrag && w > ln->avail && !it->nobreak) {
            int L, R, nb;
            if (ln->avail < f->cw && band(f, f->y, 1, &L, &R, &nb) && nb != 0x7fffffff && nb > f->y) {   /* squeezed by a float: drop below it */
                f->y = nb; ln->open = 0; continue;
            }
            /* a word wider than the line: split it */
            int k = ntos_font_fit(it->font, t + p, q - p, imax(ln->avail - ln->cur, 0));
            if (k <= 0) { const char *s = t + p; ntos_utf8_next(&s, t + q); k = (int)(s - (t + p)); }
            if (k < q - p) {
                put_text(f, ln, idx, p, p + k, fw(it->font, t + p, (size_t)k));
                ln_close(f, ln);
                p += k;
                continue;
            }
        }
        if (!ln->nfrag && w > ln->avail && it->nobreak && ln->avail < f->cw) {
            int L, R, nb;
            if (band(f, f->y, 1, &L, &R, &nb) && nb != 0x7fffffff && nb > f->y) { f->y = nb; ln->open = 0; continue; }
        }
        put_text(f, ln, idx, p, q, w);
        return;
    }
}

static void place_run(struct flow *f, struct line *ln, int idx)
{
    struct ctx *c = f->c;
    struct item *it = &c->items[idx];
    const char *t = it->text;
    int n = (int)it->len, p = 0;
    int sp = spw(it->font);
    if (it->preserve) {
        if (n > 0) place_word(f, ln, idx, 0, n);
        return;
    }
    while (p < n) {
        if (t[p] == ' ') {
            if (ln->open && ln->nfrag) ln->pend = ln->pend > sp ? ln->pend : sp;
            p++;
            continue;
        }
        int q = p;
        if (it->nobreak) { q = n; while (q > p && t[q - 1] == ' ') q--; }
        else while (q < n && t[q] != ' ') q++;
        place_word(f, ln, idx, p, q);
        p = q;
        it = &c->items[idx];
    }
}

static void place_atom(struct flow *f, struct line *ln, int idx)
{
    struct ctx *c = f->c;
    for (int guard = 0; guard < 100000; guard++) {
        struct item *it = &c->items[idx];
        struct b_box *b = it->box;
        new_line_if_needed(f, ln);
        int ml = nz(b->mar[3]), mr = nz(b->mar[1]), mt = nz(b->mar[0]), mb = nz(b->mar[2]);
        int tw = ml + b->w + mr, pend_w = ln->nfrag ? ln->pend : 0;
        if (ln->nfrag && ln->cur + pend_w + tw > ln->avail) { ln_close(f, ln); ln->pend = 0; continue; }
        if (!ln->nfrag && tw > ln->avail && ln->avail < f->cw) {
            int L, R, nb;
            if (band(f, f->y, 1, &L, &R, &nb) && nb != 0x7fffffff && nb > f->y) { f->y = nb; ln->open = 0; continue; }
        }
        if (!ln->lb) ln->lb = newbox(c, BK_LINE);
        int raise = raise_of(it->st);
        int above = mt + b->h + mb;
        if (it->st->vertical_align == K_middle) {
            const struct ntos_font *fnt = it->font;
            int half = (mt + b->h + mb) / 2;
            above = half + fnt->ascent / 2;
            b->base = (int16_t)(above - mt);
            ln_note(ln, b, above, mt + b->h + mb - above);
            b->raise = 0;
        } else {
            b->base = (int16_t)(b->h + mb);
            b->raise = (int16_t)raise;
            ln_note(ln, b, above + raise, -raise);
        }
        b->x = ln->cur + pend_w + ml;
        b->flags |= BF_INLINE;
        b->link = it->link;
        b->rx = it->rx; b->ry = it->ry;
        append(c, ln->lb, b);
        ln->cur = b->x + b->w + mr;
        ln->nfrag++; ln->pend = 0; ln->curfrag = 0; ln->cur_item = -1;
        return;
    }
}

/* An inline element's left/right margin, padding and border: an empty fragment of that width (it carries the element's background
 * and link, so a padded link is clickable and a padded span shows its colour). */
static void place_gap(struct flow *f, struct line *ln, int idx)
{
    struct ctx *c = f->c;
    struct item *it = &c->items[idx];
    int w = (int)it->len;
    if (w <= 0) return;
    new_line_if_needed(f, ln);
    if (!ln->lb) ln->lb = newbox(c, BK_LINE);
    struct b_box *fr = newbox(c, BK_TEXT);
    const struct b_style *st = it->st;
    int lh = style_lh(st, it->font), fh = it->font->ascent + it->font->descent;
    fr->flags = BF_INLINE; fr->style = st; fr->text = ""; fr->len = 0; fr->font = it->font;
    fr->color = st->color; fr->bg = it->bg; fr->link = it->link; fr->rx = it->rx; fr->ry = it->ry;
    fr->x = ln->cur; fr->w = w; fr->h = lh;
    fr->base = (int16_t)(((lh - fh) >> 1) + it->font->ascent);
    fr->raise = (int16_t)raise_of(st);
    ln_note(ln, fr, fr->base + fr->raise, lh - fr->base - fr->raise);
    if (fr != &c->sink) append(c, ln->lb, fr);
    ln->cur = fr->x + w;
    ln->curfrag = 0; ln->cur_item = -1;
}

static void flush_inline(struct flow *f)
{
    struct ctx *c = f->c;
    struct line ln;
    memset(&ln, 0, sizeof ln);
    for (int i = f->ibase; i < c->nitems; i++) {
        switch (c->items[i].kind) {
        case IT_RUN: place_run(f, &ln, i); break;
        case IT_ATOM: place_atom(f, &ln, i); break;
        case IT_GAP: place_gap(f, &ln, i); break;
        case IT_BR:
            new_line_if_needed(f, &ln);
            ln_close(f, &ln);
            break;
        case IT_FLOAT: {
            struct b_box *b = c->items[i].box;
            b->aux = c->items[i].len;                           /* side */
            if (ln.open && ln.nfrag) {
                /* met mid-line: it goes to the line's top when it fits beside what the line already holds (the line narrows around it), else below the line */
                int fw_ = b->w + nz(b->mar[3]) + nz(b->mar[1]);
                if (b->style->clear == K_none && ln.cur + ln.pend + fw_ <= ln.avail) {
                    int top = f->y + f->pend_mb;
                    float_place(f, b, b->aux, 0);
                    if (b->y - nz(b->mar[0]) == top) {             /* it landed at the line's top: re-measure the line around it */
                        int L, R, nb;
                        band(f, ln.y0, ln.above + ln.below, &L, &R, &nb);
                        if (R < L) R = L;
                        ln.x0 = L; ln.avail = R - L;
                    }
                }
                else if (f->ndefer < 8) f->defer[f->ndefer++] = b;
                else float_place(f, b, b->aux, clear_target(f, b->style));
            }
            else {
                float_place(f, b, b->aux, clear_target(f, b->style));
                if (ln.open) {                                  /* line is open but empty: re-measure it beside the float */
                    int L, R, nb;
                    band(f, f->y, 1, &L, &R, &nb);
                    ln.x0 = L; ln.avail = R - L;
                }
            }
            break;
        }
        }
    }
    ln_close(f, &ln);
    c->nitems = f->ibase;
}

/* ---- the in-flow walker ------------------------------------------------------------------------------------------ */
static int is_block_level(const struct b_style *s)
{
    switch (s->display) {
    case K_inline: case K_inline_block: case K_inline_flex: case K_inline_grid: case K_inline_table: case K_none: case K_contents: return 0;
    default: return 1;
    }
}

static void add_text(struct flow *f, const char *text, size_t len, const struct b_style *st, const struct b_node *link, uint32_t bg)
{
    struct ctx *c = f->c;
    size_t n;
    char *t = prep_text(c->a, text, len, st, &n);
    if (!t || n == 0) return;
    int keep = preserves(st), nl = keep || st->white_space == K_pre_line;
    const struct ntos_font *fnt = b_style_font(st);
    size_t p = 0;
    while (p <= n) {
        size_t q = p;
        if (nl) while (q < n && t[q] != '\n') q++; else q = n;
        if (q > p) {
            struct item *it = item_add(c, IT_RUN);
            if (!it) return;
            it->text = t + p; it->len = (uint32_t)(q - p); it->st = st; it->font = fnt; it->link = link; it->bg = bg; it->tn = c->cur_tn;
            it->preserve = (uint8_t)keep;
            it->nobreak = (uint8_t)(keep ? (st->white_space == K_pre) : (st->white_space == K_nowrap));
        }
        if (q >= n) break;
        struct item *br = item_add(c, IT_BR);
        if (!br) return;
        br->st = st; br->font = fnt;
        p = q + 1;
    }
}

/* position: relative offset in px: left wins over right, top over bottom */
static void rel_offset(const struct b_style *s, int cw, int *dx, int *dy)
{
    int l = rl(&s->off[3], cw), r = rl(&s->off[1], cw), t = rl(&s->off[0], cw), b = rl(&s->off[2], cw);
    *dx = l != AUTO ? l : -nz(r);
    *dy = t != AUTO ? t : -nz(b);
}

static int out_of_flow(const struct b_style *s) { return s->position == K_absolute || s->position == K_fixed; }

static void abs_register(struct flow *f, const struct b_node *n, const struct b_style *s)
{
    struct ctx *c = f->c;
    struct cbinfo *cb = s->position == K_fixed ? c->icb : c->cb;
    if (!cb) return;
    for (struct absq *a = cb->head; a; a = a->next)
        if (a->n == n) { a->fbox = f->box; a->sy = f->y; return; }              /* laid out again (flex, tables): the last pass wins */
    struct absq *a = b_alloc(c->a, sizeof *a);
    if (!a) return;
    a->n = n; a->s = s; a->fbox = f->box; a->sy = f->y; a->next = 0;
    if (cb->tail) cb->tail->next = a; else cb->head = a;
    cb->tail = a;
}

static void abs_place(struct ctx *c, struct b_box *cbx, const struct absq *a)
{
    const struct b_style *s = a->s;
    int fixed = s->position == K_fixed;
    int pw = cbx->w - cbx->bor[1] - cbx->bor[3], ph = cbx->h - cbx->bor[0] - cbx->bor[2];
    if (fixed) { pw = c->vw; ph = c->vh; }
    int l = rl(&s->off[3], pw), r = rl(&s->off[1], pw), t = rl(&s->off[0], ph), bt = rl(&s->off[2], ph);
    int wspec = rl(&s->width, pw), forced = AUTO, shrink = 0;
    if (wspec == AUTO) {
        if (l != AUTO && r != AUTO) { forced = pw - l - r - nz(rl(&s->margin[3], pw)) - nz(rl(&s->margin[1], pw)); if (forced < 0) forced = 0; }
        else shrink = 1;
    }
    struct b_box *b = layout_box(c, 0, a->n, s, pw, ph, forced, shrink, 0, 0, 0);
    if (b == &c->sink) return;
    if (rl(&s->height, ph) == AUTO && t != AUTO && bt != AUTO) {                    /* top and bottom both set: stretch (overlays) */
        int want = ph - t - bt - b->mar[0] - b->mar[2];
        if (b->h < want) b->h = want;
    }
    int sxc = 0, syc = 0, guard = 0;                                                /* static position: where the flow box sits in the containing block */
    const struct b_box *q = a->fbox;
    while (q && q != cbx && guard++ < 256) { sxc += q->x + b_box_content_x(q); syc += q->y + b_box_content_y(q); q = q->parent; }
    if (q != cbx) sxc = syc = 0;
    int x, y;                                                                       /* content coordinates of the containing block */
    int ox = fixed ? -(b_box_content_x(cbx) + nz(cbx->mar[3])) : -cbx->pad[3];      /* padding-box origin */
    int oy = fixed ? -(b_box_content_y(cbx) + nz(cbx->mar[0])) : -cbx->pad[0];
    if (l != AUTO) x = ox + l + b->mar[3];
    else if (r != AUTO) x = ox + pw - r - b->mar[1] - b->w;
    else x = fixed ? ox + b->mar[3] : sxc + b->mar[3];
    if (t != AUTO) y = oy + t + b->mar[0];
    else if (bt != AUTO) y = oy + ph - bt - b->mar[2] - b->h;
    else y = fixed ? oy + b->mar[0] : syc + a->sy + b->mar[0];
    b->x = x; b->y = y;
    if (fixed) {
        struct b_fixed *fx = b_alloc(c->a, sizeof *fx);
        if (fx) { fx->box = b; fx->x0 = x; fx->y0 = y; fx->next = c->L->fixed; c->L->fixed = fx; }
    }
    b->pos = (uint8_t)(fixed ? BP_FIXED : BP_ABS);
    b->parent = cbx; b->next = 0;
    int z = s->z_index;
    struct b_box *prev = 0, *ch = cbx->first;
    if (z < 0) ch = cbx->first;                                                     /* behind the in-flow content */
    else for (; ch; ch = ch->next) { if (ch->pos && ch->style && ch->style->z_index > z) break; prev = ch; }
    b->next = ch;
    if (prev) prev->next = b; else cbx->first = b;
    if (!ch) cbx->last = b;
}

static void abs_flush(struct ctx *c, struct b_box *cbx, struct cbinfo *cb)
{
    if (cbx == &c->sink) return;
    for (struct absq *a = cb->head; a; a = a->next) abs_place(c, cbx, a);
    cb->head = cb->tail = 0;
}

/* Horizontal edges of an inline element: margin, then padding + border (which carries the background). */
static void inline_edges(const struct b_style *s, int cw, int side, int *margin, int *inner)
{
    int m = nz(rl(&s->margin[side], cw)), p = nz(rl(&s->padding[side], cw)) + px(s->border_w[side]);
    *margin = m < 0 ? 0 : m;
    *inner = p < 0 ? 0 : p;
}

static void add_gap(struct flow *f, const struct b_style *s, int w, const struct b_node *link, uint32_t bg)
{
    if (w <= 0) return;
    struct item *it = item_add(f->c, IT_GAP);
    if (!it) return;
    it->len = (uint32_t)w; it->st = s; it->font = b_style_font(s); it->link = link; it->bg = bg;
}

static void place_block(struct flow *f, const struct b_node *n, const struct b_style *s);
static void walk(struct flow *f, const struct b_node *parent, const struct b_node *link, uint32_t bg);

static void walk_one(struct flow *f, const struct b_node *ch, const struct b_style *pst, const struct b_node *link, uint32_t bg)
{
    struct ctx *c = f->c;
    if (ch->type == B_NODE_TEXT) { c->cur_tn = ch; add_text(f, ch->text, ch->len, pst, link, bg); c->cur_tn = 0; return; }
    if (ch->type != B_NODE_ELEMENT) return;
    const struct b_style *s = ch->style;
    if (!s || s->display == K_none) return;
    if (out_of_flow(s)) { abs_register(f, ch, s); return; }
    if (ch->tag == B_T_br) {
        struct item *it = item_add(c, IT_BR);
        if (it) { it->st = s; it->font = b_style_font(s); }
        return;
    }
    if (IS_REPL(ch) && s->display != K_none) {
        int w, h, known;
        img_size(c, ch, s, f->cw, &w, &h, &known);
        const char *alt = b_attr(ch, "alt");
        if (!known) {
            if (alt && *alt) add_text(f, alt, strlen(alt), s, link, bg);
            return;
        }
        if (is_block_level(s) && s->float_ == K_none) { place_block(f, ch, s); return; }
    }
    if (s->float_ != K_none && s->position != K_absolute) {
        struct b_box *b = layout_box(c, f, ch, s, f->cw, f->defh, AUTO, 1, 0, f->y, 0);
        b->flags |= BF_FLOAT;
        if (c->nitems > f->ibase) {
            struct item *it = item_add(c, IT_FLOAT);
            if (it) { it->box = b; it->len = s->float_ == K_right; }
        } else float_place(f, b, s->float_ == K_right, clear_target(f, s));
        return;
    }
    uint32_t nbg = s->bg ? s->bg : bg;
    switch (s->display) {
    case K_inline:
        if (IS_REPL(ch)) goto atom;
        if (ctl_text(c, ch)) goto atom;
        {
            const struct b_node *lk = (ch->tag == B_T_a && b_attr(ch, "href")) ? ch : link;
            int sx = c->rel_x, sy = c->rel_y, ml, pl, mr, pr;
            inline_edges(s, f->cw, 3, &ml, &pl);
            inline_edges(s, f->cw, 1, &mr, &pr);
            if (s->position == K_relative) {                        /* shifts everything inline inside it, not the flow */
                int dx, dy;
                rel_offset(s, f->cw, &dx, &dy);
                c->rel_x += dx; c->rel_y += dy;
            }
            add_gap(f, s, ml, lk, 0);
            add_gap(f, s, pl, lk, s->bg);
            walk(f, ch, lk, nbg);
            add_gap(f, s, pr, lk, s->bg);
            add_gap(f, s, mr, lk, 0);
            c->rel_x = sx; c->rel_y = sy;
            return;
        }
    case K_contents:
        walk(f, ch, link, bg);
        return;
    case K_inline_block: case K_inline_flex: case K_inline_grid: case K_inline_table:
    atom: {
        struct b_box *b;
        if (IS_REPL(ch)) {
            int w, h, known;
            img_size(c, ch, s, f->cw, &w, &h, &known);
            b = newbox(c, BK_IMG);
            b->node = ch; b->style = s; b->w = w; b->h = h;
            for (int i = 0; i < 4; i++) b->mar[i] = (int16_t)nz(rl(&s->margin[i], f->cw));
        } else {
            int sx = c->rel_x, sy = c->rel_y;
            c->rel_x = c->rel_y = 0;                                    /* the atom's insides move with it */
            b = layout_box(c, f, ch, s, f->cw, f->defh, AUTO, 1, 0, f->y, 0);
            c->rel_x = sx; c->rel_y = sy;
        }
        struct item *it = item_add(c, IT_ATOM);
        if (it) {
            it->box = b; it->st = s; it->font = b_style_font(s); it->link = link; it->bg = nbg;
            if (s->position == K_relative) { int dx, dy; rel_offset(s, f->cw, &dx, &dy); it->rx = (int16_t)(it->rx + dx); it->ry = (int16_t)(it->ry + dy); }
        }
        return;
    }
    default:
        place_block(f, ch, s);
        return;
    }
}

static void walk(struct flow *f, const struct b_node *parent, const struct b_node *link, uint32_t bg)
{
    const struct b_style *pst = style_of(parent);
    if (!pst) return;
    if (f->c->depth > MAXDEPTH) return;
    f->c->depth++;
    for (const struct b_node *ch = parent->first; ch; ch = ch->next) walk_one(f, ch, pst, link, bg);
    f->c->depth--;
}

/* ---- list markers ------------------------------------------------------------------------------------------------ */
static int put_dec(char *o, int v)
{
    char t[12];
    int k = 0, l = 0;
    if (v < 0) { o[l++] = '-'; v = -v; }
    do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k) o[l++] = t[--k];
    return l;
}

/* Marker text for ordered styles ("1.", "a.", "iv."), or 0 chars for bullets and none. Returns the length. */
static int marker_text(const struct b_style *s, int n, char *o)
{
    int l = 0;
    switch (s->list_style_type) {
    case K_decimal: l = put_dec(o, n); break;
    case K_decimal_leading_zero: if (n >= 0 && n < 10) o[l++] = '0'; l += put_dec(o + l, n); break;
    case K_lower_alpha: case K_upper_alpha: case K_lower_latin: case K_upper_latin: {
        char t[12]; int k = 0;
        int v = n > 0 ? n : 1;
        while (v > 0 && k < 10) { v--; t[k++] = (char)((s->list_style_type == K_upper_alpha || s->list_style_type == K_upper_latin ? 'A' : 'a') + v % 26); v /= 26; }
        while (k) o[l++] = t[--k];
        break;
    }
    case K_lower_roman: case K_upper_roman: {
        static const int val[] = { 1000, 900, 500, 400, 100, 90, 50, 40, 10, 9, 5, 4, 1 };
        static const char *sym[] = { "m", "cm", "d", "cd", "c", "xc", "l", "xl", "x", "ix", "v", "iv", "i" };
        int v = n;
        if (v <= 0 || v >= 4000) { l = put_dec(o, n); break; }
        for (int i = 0; i < 13; i++) while (v >= val[i]) {
            for (const char *p = sym[i]; *p; p++) o[l++] = s->list_style_type == K_upper_roman ? (char)(*p - 32) : *p;
            v -= val[i];
        }
        break;
    }
    default: return 0;
    }
    o[l++] = '.';
    o[l] = 0;
    return l;
}

/* ---- block-level children ---------------------------------------------------------------------------------------- */
static int first_line_pos(const struct b_box *b, int *x, int *y, int *h)
{
    /* x and y are relative to b's content origin; x is where the line starts (beside a float it is not 0) */
    for (const struct b_box *q = b->first; q; q = q->next) {
        if (q->kind == BK_LINE) { *x = q->x; *y = q->y; *h = q->h; return 1; }
        if (q->kind == BK_BLOCK && !(q->flags & BF_FLOAT)) {
            int xx, yy, hh;
            if (first_line_pos(q, &xx, &yy, &hh)) { *x = q->x + b_box_content_x(q) + xx; *y = q->y + b_box_content_y(q) + yy; *h = hh; return 1; }
        }
    }
    return 0;
}

static void add_marker(struct flow *f, struct b_box *li, int num)
{
    struct ctx *c = f->c;
    const struct b_style *s = li->style;
    if (s->list_style_type == K_none || s->list_inside) return;
    const struct ntos_font *fnt = b_style_font(s);
    struct b_box *m = newbox(c, BK_MARKER);
    int lh = style_lh(s, fnt), fh = fnt->ascent + fnt->descent;
    int y = 0, h = lh, w;
    int fx = 0, fy, fh2;
    if (first_line_pos(li, &fx, &fy, &fh2)) { y = fy; h = fh2; }
    switch (s->list_style_type) {
    case K_disc: m->marker = MK_DISC; break;
    case K_circle: m->marker = MK_CIRCLE; break;
    case K_square: m->marker = MK_SQUARE; break;
    case K_disclosure_closed: m->marker = MK_TRI_R; break;
    case K_disclosure_open: m->marker = MK_TRI_D; break;
    default: m->marker = MK_TEXT; break;
    }
    if (m->marker == MK_TEXT) {
        char tmp[40];
        int l = marker_text(s, num, tmp);
        if (!l) return;
        m->text = b_strndup(c->a, tmp, (size_t)l); m->len = (uint32_t)l;
        w = fw(fnt, tmp, (size_t)l);
    } else w = imax(m->marker >= MK_TRI_R ? 7 : 5, fnt->ascent * (m->marker >= MK_TRI_R ? 2 : 1) / 2 + (m->marker >= MK_TRI_R));
    m->font = fnt; m->style = s; m->color = s->color; m->w = w; m->h = h; m->y = y;
    m->x = fx - (w + 6);                                                   /* beside the first line, which a float may have pushed right */
    m->base = (int16_t)(((h - fh) >> 1) + fnt->ascent);
    if (m != &c->sink && li->first) { m->parent = li; m->next = li->first; li->first = m; }
    else if (m != &c->sink) { li->first = li->last = m; m->parent = li; }
}

static struct b_box *build_img(struct ctx *c, const struct b_node *n, const struct b_style *s, int cbw, int block)
{
    int w, h, known;
    img_size(c, n, s, cbw, &w, &h, &known);
    struct b_box *b = newbox(c, BK_IMG);
    b->node = n; b->style = s; b->w = w; b->h = h;
    int m[4];
    for (int i = 0; i < 4; i++) m[i] = rl(&s->margin[i], cbw);
    if (block) {
        int free = cbw - w - nz(m[1]) - nz(m[3]);
        if (free > 0) {
            if (m[3] == AUTO && m[1] == AUTO) { m[3] = free / 2; m[1] = free - m[3]; }
            else if (m[3] == AUTO) m[3] = free;
            else if (m[1] == AUTO) m[1] = free;
        }
    }
    for (int i = 0; i < 4; i++) b->mar[i] = (int16_t)nz(m[i]);
    return b;
}

static void place_block(struct flow *f, const struct b_node *n, const struct b_style *s)
{
    struct ctx *c = f->c;
    flush_inline(f);
    int srx = c->rel_x, sry = c->rel_y;
    c->rel_x = c->rel_y = 0;                                        /* a block inside a relative inline is not shifted by it */
    int cl = clear_target(f, s), num = 0;
    if (s->display == K_list_item) {
        const char *v = b_attr(n, "value");
        if (v) f->list_n = attr_int(n, "value", f->list_n + 1) - 1;
        num = ++f->list_n;
        c->mk_n = num; c->mk_valid = 1;
    }
    int mt_est = nz(rl(&s->margin[0], f->cw));
    int y_est = f->y + (f->top_open ? 0 : mcoll(f->pend_mb, mt_est));
    y_est = imax(y_est, cl);
    int ml_est = imax(0, nz(rl(&s->margin[3], f->cw)));
    int L = 0, R = f->cw, nb;
    if (s->overflow_x != K_visible || s->overflow_y != K_visible || s->display == K_table) {
        if (band(f, y_est, 1, &L, &R, &nb)) { if (R < L) R = L; } else { L = 0; R = f->cw; }
    }
    struct b_box *b;
    if (IS_REPL(n)) b = build_img(c, n, s, R - L, 1);
    else b = layout_box(c, f, n, s, R - L, f->defh, AUTO, 0, L + ml_est, y_est, 0);
    c->mk_valid = 0;
    int mt = nz(b->mar[0]), mb = nz(b->mar[2]);
    if (b->h == 0 && b->kind == BK_BLOCK && !(s->display == K_list_item) && cl > f->y) {      /* an empty clearing block still clears */
        if (f->top_open) { f->esc_mt = mcoll(f->esc_mt, mt); f->top_open = 0; }
        f->y = cl;
        f->pend_mb = 0;
        b->y = f->y;
    } else if (b->h == 0 && b->kind == BK_BLOCK && !(s->display == K_list_item)) {
        if (f->top_open) f->esc_mt = mcoll(f->esc_mt, mcoll(mt, mb));
        else f->pend_mb = mcoll(f->pend_mb, mcoll(mt, mb));
        b->y = f->y;
    } else {
        if (f->top_open) { f->esc_mt = mcoll(f->esc_mt, mt); f->top_open = 0; }
        else f->y += mcoll(f->pend_mb, mt);
        if (cl > f->y) f->y = cl;
        b->y = f->y;
        f->y += b->h;
        f->pend_mb = mb;
    }
    b->x = L + nz(b->mar[3]);
    if (s->position == K_relative) {                                /* shifts the box and its contents, not the flow */
        int dx, dy;
        rel_offset(s, f->cw, &dx, &dy);
        b->x += dx;
        b->y += dy;
    }
    if (s->display == K_list_item && b->kind == BK_BLOCK) { b->flags |= BF_LISTITEM; add_marker(f, b, num); }
    c->rel_x = srx; c->rel_y = sry;
    append(c, f->box, b);
}

static void flow_fill(struct flow *f, const struct b_node *n)
{
    struct ctx *c = f->c;
    f->ibase = c->nitems;
    f->first_line = 1;
    if (n->tag == B_T_ol) f->list_n = attr_int(n, "start", 1) - 1;
    if (f->inside_mk) {
        char tmp[40];
        int l = marker_text(f->st, f->inside_mk, tmp);
        if (l) { tmp[l++] = ' '; add_text(f, tmp, (size_t)l, f->st, 0, 0); }
        else {
            const char *bul = f->st->list_style_type == K_disc ? "\xE2\x80\xA2 " : f->st->list_style_type == K_circle ? "o " : "- ";
            if (f->st->list_style_type != K_none) add_text(f, bul, strlen(bul), f->st, 0, 0);
        }
    }
    const char *ct = n->type == B_NODE_ELEMENT ? ctl_text(c, n) : 0;
    if (n->type == B_NODE_TEXT) add_text(f, n->text, n->len, f->st, 0, 0);          /* anonymous flex item */
    else if (ct) add_text(f, ct, strlen(ct), f->st, 0, 0);
    else walk(f, n, 0, 0);
    flush_inline(f);
}

/* ---- intrinsic (min/max content) widths -------------------------------------------------------------------------- */
static void scratch_begin(struct ctx *c) { if (c->sdepth++ == 0) b_arena_init(&c->scratch, c->a->mem, 0); }
static void scratch_end(struct ctx *c) { if (--c->sdepth == 0) b_arena_free(&c->scratch); }

struct ist { struct ctx *c; int mn, mx, line, pend; };

static void i_endline(struct ist *st) { st->mx = imax(st->mx, st->line); st->line = 0; st->pend = 0; }

static void i_text(struct ist *st, const char *text, size_t len, const struct b_style *s)
{
    size_t n;
    char *t = prep_text(&st->c->scratch, text, len, s, &n);
    if (!t) return;
    const struct ntos_font *f = b_style_font(s);
    int keep = preserves(s), sp = spw(f);
    size_t p = 0;
    if (keep || s->white_space == K_pre_line) {
        while (p <= n) {
            size_t q = p;
            while (q < n && t[q] != '\n') q++;
            int w = fw(f, t + p, q - p);
            if (keep) { st->mn = imax(st->mn, s->white_space == K_pre ? w : 0); st->line += st->pend + w; st->pend = 0; }
            else { /* pre-line: words */
                size_t a = p;
                while (a < q) {
                    while (a < q && t[a] == ' ') { st->pend = sp; a++; }
                    size_t e = a;
                    while (e < q && t[e] != ' ') e++;
                    if (e > a) { int ww = fw(f, t + a, e - a); st->mn = imax(st->mn, ww); st->line += st->pend + ww; st->pend = 0; }
                    a = e;
                }
            }
            if (q >= n) break;
            i_endline(st);
            p = q + 1;
        }
        return;
    }
    int nob = s->white_space == K_nowrap;
    if (nob) {
        size_t e = n;
        while (e > 0 && t[e - 1] == ' ') e--;
        int lead = n > 0 && t[0] == ' ';
        if (e > (size_t)lead) { int w = fw(f, t + lead, e - lead); st->mn = imax(st->mn, w); st->line += (lead || st->pend ? sp : 0) + w; st->pend = n > e ? sp : 0; }
        return;
    }
    while (p < n) {
        if (t[p] == ' ') { if (st->line > 0) st->pend = sp; p++; continue; }
        size_t q = p;
        while (q < n && t[q] != ' ') q++;
        int w = fw(f, t + p, q - p);
        st->mn = imax(st->mn, w);
        st->line += (st->line > 0 ? st->pend : 0) + w;
        st->pend = 0;
        p = q;
    }
}

static void i_walk(struct ist *st, const struct b_node *parent)
{
    struct ctx *c = st->c;
    const struct b_style *pst = style_of(parent);
    if (!pst || c->depth > MAXDEPTH) return;
    c->depth++;
    for (const struct b_node *ch = parent->first; ch; ch = ch->next) {
        if (ch->type == B_NODE_TEXT) { i_text(st, ch->text, ch->len, pst); continue; }
        if (ch->type != B_NODE_ELEMENT || !ch->style || NSTY(ch)->display == K_none) continue;
        const struct b_style *s = ch->style;
        if (out_of_flow(s)) continue;
        if (ch->tag == B_T_br) { i_endline(st); continue; }
        if (IS_REPL(ch)) {
            int w, h, known;
            img_size(c, ch, s, -1, &w, &h, &known);
            if (!known) { const char *alt = b_attr(ch, "alt"); if (alt && *alt) i_text(st, alt, strlen(alt), s); continue; }
        }
        int atom = IS_REPL(ch) || ctl_text(c, ch) || s->display == K_inline_block || s->display == K_inline_flex || s->display == K_inline_grid || s->display == K_inline_table;
        if (s->float_ != K_none || (is_block_level(s) && !atom)) {
            i_endline(st);
            int mn, mx;
            intr_box(c, ch, s, &mn, &mx);
            st->mn = imax(st->mn, mn); st->mx = imax(st->mx, mx);
        } else if (atom) {
            int mn, mx;
            intr_box(c, ch, s, &mn, &mx);
            st->mn = imax(st->mn, mn);
            st->line += st->pend + mx; st->pend = 0;
        } else if (s->display == K_contents || s->display == K_inline) {
            int ml, pl, mr, pr;
            inline_edges(s, -1, 3, &ml, &pl);
            inline_edges(s, -1, 1, &mr, &pr);
            st->line += ml + pl;
            i_walk(st, ch);
            st->line += pr + mr;
        }
    }
    c->depth--;
}

/* ---- tables: grid building (shared by layout and intrinsic widths) ----------------------------------------------- */
struct tcell { const struct b_node *n; const struct b_style *s; int row, col, cs, rs, min, max, wspec, pct, h; struct b_box *box; };
struct trow { const struct b_node *n; const struct b_style *s; int y, h; };
struct tgrid {
    struct tcell *cells; int ncells, ccap;
    struct trow *rows; int nrows, rcap;
    int ncols, ns, span_left[MAXCOLS];
    int cmin[MAXCOLS], cmax[MAXCOLS], cw[MAXCOLS], cpct[MAXCOLS];
    const struct b_node *caption;
    int collapse;
};

static struct trow *grid_addrow(struct tgrid *g, struct b_arena *a, const struct b_node *n)
{
    if (g->nrows >= MAXROWS) return 0;
    if (g->nrows == g->rcap) { struct trow *p = arr_grow(a, g->rows, g->nrows, &g->rcap, sizeof *p); if (!p) return 0; g->rows = p; }
    struct trow *r = &g->rows[g->nrows++];
    memset(r, 0, sizeof *r);
    r->n = n; r->s = n ? n->style : 0;
    return r;
}

static void grid_row(struct tgrid *g, struct b_arena *a, const struct b_node *tr)
{
    struct trow *r = grid_addrow(g, a, tr);
    if (!r) return;
    int ri = g->nrows - 1, col = 0;
    if (tr) for (const struct b_node *ch = tr->first; ch; ch = ch->next) {
        if (ch->type != B_NODE_ELEMENT || !ch->style || NSTY(ch)->display != K_table_cell) continue;
        while (col < MAXCOLS && g->span_left[col] > 0) col++;
        if (col >= MAXCOLS) break;
        int cs = attr_int(ch, "colspan", 1), rs = attr_int(ch, "rowspan", 1);
        if (cs < 1) cs = 1;
        if (rs < 1) rs = 1;
        if (col + cs > MAXCOLS) cs = MAXCOLS - col;
        if (rs > MAXROWS) rs = MAXROWS;
        if (g->ncells == g->ccap) { struct tcell *p = arr_grow(a, g->cells, g->ncells, &g->ccap, sizeof *p); if (!p) return; g->cells = p; }
        struct tcell *cell = &g->cells[g->ncells++];
        memset(cell, 0, sizeof *cell);
        cell->n = ch; cell->s = ch->style; cell->row = ri; cell->col = col; cell->cs = cs; cell->rs = rs;
        for (int k = col; k < col + cs; k++) g->span_left[k] = rs;
        col += cs;
        if (col > g->ncols) g->ncols = col;
    }
    for (int k = 0; k < MAXCOLS; k++) if (g->span_left[k] > 0) g->span_left[k]--;
}

static void grid_group(struct tgrid *g, struct b_arena *a, const struct b_node *grp, int want)
{
    /* want: 0 = header groups, 1 = body (everything else), 2 = footer groups */
    for (const struct b_node *ch = grp->first; ch; ch = ch->next) {
        if (ch->type != B_NODE_ELEMENT || !ch->style) continue;
        int d = NSTY(ch)->display;
        if (d == K_table_caption) { if (want == 1 && !g->caption) g->caption = ch; continue; }
        if (d == K_table_header_group) { if (want == 0) for (const struct b_node *r = ch->first; r; r = r->next) if (r->type == B_NODE_ELEMENT && r->style && NSTY(r)->display == K_table_row) grid_row(g, a, r); }
        else if (d == K_table_footer_group) { if (want == 2) for (const struct b_node *r = ch->first; r; r = r->next) if (r->type == B_NODE_ELEMENT && r->style && NSTY(r)->display == K_table_row) grid_row(g, a, r); }
        else if (d == K_table_row_group) { if (want == 1) for (const struct b_node *r = ch->first; r; r = r->next) if (r->type == B_NODE_ELEMENT && r->style && NSTY(r)->display == K_table_row) grid_row(g, a, r); }
        else if (d == K_table_row) { if (want == 1) grid_row(g, a, ch); }
    }
}

/* Rows and cells of a table, counted first so the arrays are allocated once at their final size (growing by doubling in an arena wastes half). */
static void grid_count(const struct b_node *grp, int depth, int *nrows, int *ncells)
{
    for (const struct b_node *ch = grp->first; ch; ch = ch->next) {
        if (ch->type != B_NODE_ELEMENT || !ch->style) continue;
        int d = NSTY(ch)->display;
        if (d == K_table_row) {
            (*nrows)++;
            for (const struct b_node *k = ch->first; k; k = k->next) if (k->type == B_NODE_ELEMENT && k->style && NSTY(k)->display == K_table_cell) (*ncells)++;
        } else if (depth == 0 && (d == K_table_header_group || d == K_table_footer_group || d == K_table_row_group)) grid_count(ch, 1, nrows, ncells);
    }
}

static struct tgrid *grid_build(struct ctx *c, struct b_arena *a, const struct b_node *tbl)
{
    (void)c;
    struct tgrid *g = b_alloc(a, sizeof *g);
    if (!g) return 0;
    {
        int nr = 0, nc = 0;
        grid_count(tbl, 0, &nr, &nc);
        if (nr > MAXROWS) nr = MAXROWS;
        if (nr > 0) { g->rows = b_alloc(a, (size_t)nr * sizeof *g->rows); if (g->rows) g->rcap = nr; }
        if (nc > 0) { g->cells = b_alloc(a, (size_t)nc * sizeof *g->cells); if (g->cells) g->ccap = nc; }
    }
    const struct b_style *s = tbl->style;
    g->collapse = s->border_collapse == K_collapse;
    g->ns = g->collapse ? 0 : px(s->border_spacing);
    for (int pass = 0; pass < 3; pass++) grid_group(g, a, tbl, pass);
    return g;
}

/* Per-column min/max from the cells' intrinsic widths. Uses the scratch arena for the measuring. */
static void grid_measure(struct ctx *c, struct tgrid *g)
{
    for (int i = 0; i < MAXCOLS; i++) { g->cmin[i] = g->cmax[i] = 0; g->cpct[i] = -1; }
    scratch_begin(c);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < g->ncells; i++) {
            struct tcell *t = &g->cells[i];
            if ((pass == 0) != (t->cs == 1)) continue;
            const struct b_style *s = t->s;
            int ph = 0;
            for (int k = 1; k < 4; k += 2) { ph += nz(rl(&s->padding[k], -1)) + px(s->border_w[k]); }
            if (g->collapse && t->col > 0) ph -= px(s->border_w[3]);
            int mn, mx;
            intr_content(c, t->n, s, &mn, &mx);
            mn += ph; mx += ph;
            int ws = rl(&s->width, -1);
            t->wspec = -1; t->pct = -1;
            if (ws != AUTO) { int bw = s->box_sizing == K_border_box ? ws : ws + ph; t->wspec = bw; mx = imax(bw, mn); }
            else if (s->width.kind == L_PCT) t->pct = imin(100, s->width.v / V_FP);
            t->min = mn; t->max = mx;
            if (t->cs == 1) {
                g->cmin[t->col] = imax(g->cmin[t->col], mn);
                g->cmax[t->col] = imax(g->cmax[t->col], mx);
                if (t->pct >= 0) g->cpct[t->col] = imax(g->cpct[t->col], t->pct);
            } else {
                int sn = 0, sx = 0;
                for (int k = t->col; k < t->col + t->cs; k++) { sn += g->cmin[k]; sx += g->cmax[k]; }
                int extra = g->ns * (t->cs - 1);
                if (mn > sn + extra) {                           /* spread the shortfall, the rounding remainder goes to the last column */
                    int tot = mn - sn - extra, d = tot / t->cs;
                    for (int k = t->col; k < t->col + t->cs; k++) g->cmin[k] += d;
                    g->cmin[t->col + t->cs - 1] += tot - d * t->cs;
                }
                if (mx > sx + extra) {
                    int tot = mx - sx - extra, d = tot / t->cs;
                    for (int k = t->col; k < t->col + t->cs; k++) g->cmax[k] += d;
                    g->cmax[t->col + t->cs - 1] += tot - d * t->cs;
                }
                for (int k = t->col; k < t->col + t->cs; k++) if (g->cmax[k] < g->cmin[k]) g->cmax[k] = g->cmin[k];
            }
        }
    }
    scratch_end(c);
}

static void table_intr(struct ctx *c, const struct b_node *n, int *mn, int *mx)
{
    scratch_begin(c);
    struct tgrid *g = grid_build(c, &c->scratch, n);
    *mn = *mx = 0;
    if (g && g->ncols) {
        grid_measure(c, g);
        int sn = 0, sx = 0;
        for (int i = 0; i < g->ncols; i++) { sn += g->cmin[i]; sx += g->cmax[i]; }
        int sp = (g->ncols + 1) * g->ns;
        *mn = sn + sp; *mx = sx + sp;
    }
    scratch_end(c);
}

/* ---- flex: shared item collection -------------------------------------------------------------------------------- */
struct fitem {
    const struct b_node *n; const struct b_node *text; const struct b_style *s;
    int ml, mr, mt, mb, ph, pv, base, mn, mx, fin, grow, shrink, order, aml, amr, gr, gc, grs, gcs;
    struct b_box *box;
};

/* Style for an anonymous block wrapping text: inherited properties only, everything about the box reset. */
static const struct b_style *anon_style(struct b_arena *a, const struct b_style *ps)
{
    struct b_style *s = b_alloc(a, sizeof *s);
    if (!s) return ps;
    *s = *ps;
    s->display = K_block; s->float_ = K_none; s->clear = K_none; s->position = K_static_;
    s->overflow_x = s->overflow_y = K_visible;
    memset(&s->width, 0, sizeof s->width); memset(&s->height, 0, sizeof s->height);
    memset(&s->min_w, 0, sizeof s->min_w); memset(&s->max_w, 0, sizeof s->max_w);
    memset(&s->min_h, 0, sizeof s->min_h); memset(&s->max_h, 0, sizeof s->max_h);
    memset(&s->flex_basis, 0, sizeof s->flex_basis);
    for (int i = 0; i < 4; i++) {
        s->margin[i].kind = L_PX; s->margin[i].v = 0; s->padding[i].kind = L_PX; s->padding[i].v = 0;
        s->border_w[i] = 0; s->border_style[i] = K_none;
    }
    s->bg = 0; s->bg_image = 0; s->bg_repeat = s->bg_size = s->bg_pos = 0; s->bg_grad = 0; s->aspect = 0; s->flex_grow = 0; s->flex_shrink = V_FP; s->order = 0; s->align_self = K_auto;
    return s;
}

static int flex_collect(struct b_arena *a, const struct b_node *parent, struct fitem **out)
{
    int cap = 0, n = 0;
    struct fitem *arr = 0;
    for (const struct b_node *ch = parent->first; ch; ch = ch->next) {
        const struct b_style *s;
        const struct b_node *tx = 0;
        if (ch->type == B_NODE_ELEMENT) { s = ch->style; if (!s || s->display == K_none || out_of_flow(s)) continue; }
        else if (ch->type == B_NODE_TEXT) {
            int blank = 1;
            for (uint32_t i = 0; i < ch->len; i++) if (!b_isspace((unsigned char)ch->text[i])) { blank = 0; break; }
            if (blank) continue;
            s = style_of(parent); tx = ch;
            if (s) s = anon_style(a, s);
        } else continue;
        if (n >= MAXFLEX) break;
        if (n == cap) { struct fitem *p = arr_grow(a, arr, n, &cap, sizeof *p); if (!p) break; arr = p; }
        memset(&arr[n], 0, sizeof arr[n]);
        arr[n].n = tx ? 0 : ch; arr[n].text = tx; arr[n].s = s;
        arr[n].grow = s->flex_grow; arr[n].shrink = s->flex_shrink; arr[n].order = s->order;
        n++;
    }
    /* stable sort by order */
    for (int i = 1; i < n; i++) {
        struct fitem t = arr[i];
        int j = i - 1;
        while (j >= 0 && arr[j].order > t.order) { arr[j + 1] = arr[j]; j--; }
        arr[j + 1] = t;
    }
    *out = arr;
    return n;
}

static void flex_intr(struct ctx *c, const struct b_node *n, const struct b_style *s, int *mn, int *mx)
{
    scratch_begin(c);
    struct fitem *it;
    int cnt = flex_collect(&c->scratch, n, &it);
    int row = s->flex_dir == K_row || s->flex_dir == K_row_reverse;
    int gap = px(row ? s->column_gap : s->row_gap);
    *mn = *mx = 0;
    for (int i = 0; i < cnt; i++) {
        int a, b;
        if (it[i].n) intr_box(c, it[i].n, it[i].s, &a, &b);
        else { struct ist st = { c, 0, 0, 0, 0 }; i_text(&st, it[i].text->text, it[i].text->len, it[i].s); i_endline(&st); a = st.mn; b = st.mx; }
        if (row) {
            *mx += b + (i ? gap : 0);
            if (s->flex_wrap == K_nowrap) *mn += a + (i ? gap : 0); else *mn = imax(*mn, a);
        } else { *mn = imax(*mn, a); *mx = imax(*mx, b); }
    }
    scratch_end(c);
}

static void intr_content(struct ctx *c, const struct b_node *n, const struct b_style *s, int *mn, int *mx)
{
    *mn = *mx = 0;
    if (c->depth > MAXDEPTH) return;
    c->depth++;
    scratch_begin(c);
    if (s->display == K_table || s->display == K_inline_table) table_intr(c, n, mn, mx);
    else if (s->display == K_flex || s->display == K_inline_flex || s->display == K_grid || s->display == K_inline_grid) flex_intr(c, n, s, mn, mx);
    else {
        struct ist st = { c, 0, 0, 0, 0 };
        const char *ct = n->type == B_NODE_ELEMENT ? ctl_text(c, n) : 0;
        if (ct) i_text(&st, ct, strlen(ct), s);
        else i_walk(&st, n);
        i_endline(&st);
        *mn = st.mn; *mx = st.mx;
    }
    scratch_end(c);
    c->depth--;
}

static void intr_box(struct ctx *c, const struct b_node *n, const struct b_style *s, int *mn, int *mx)
{
    *mn = *mx = 0;
    if (s->display == K_none) return;
    int mar = 0;
    for (int k = 1; k < 4; k += 2) mar += nz(rl(&s->margin[k], -1));
    if (IS_REPL(n)) {
        int w, h, known;
        img_size(c, n, s, -1, &w, &h, &known);
        *mn = *mx = w + mar;
        return;
    }
    int ph = 0;
    for (int k = 1; k < 4; k += 2) ph += nz(rl(&s->padding[k], -1)) + px(s->border_w[k]);
    int cmn, cmx, cw = AUTO, ch = AUTO;
    int ws = rl(&s->width, -1);
    if (ws == AUTO && ctl_size(n, s, &cw, &ch) && cw != AUTO) cmn = cmx = cw;
    else intr_content(c, n, s, &cmn, &cmx);
    if (ws != AUTO) { cmn = cmx = s->box_sizing == K_border_box ? imax(ws - ph, 0) : ws; }
    int mw = rl(&s->max_w, -1), nw = rl(&s->min_w, -1);
    if (mw != AUTO) { int v = s->box_sizing == K_border_box ? mw - ph : mw; cmx = imin(cmx, v); cmn = imin(cmn, v); }
    if (nw != AUTO) { int v = s->box_sizing == K_border_box ? nw - ph : nw; cmx = imax(cmx, v); cmn = imax(cmn, v); }
    *mn = cmn + ph + mar; *mx = cmx + ph + mar;
}

/* ---- table layout ------------------------------------------------------------------------------------------------ */
static void table_fill(struct flow *f, const struct b_node *n)
{
    struct ctx *c = f->c;
    struct tgrid *g = grid_build(c, c->a, n);
    if (!g) return;
    int ns = g->ns, y = 0;
    if (g->caption) {                                        /* caption above the rows */
        struct b_box *cb = layout_box(c, 0, g->caption, g->caption->style, f->cw, -1, AUTO, 0, 0, 0, 0);
        cb->x = nz(cb->mar[3]); cb->y = nz(cb->mar[0]);
        y = cb->y + cb->h + nz(cb->mar[2]);
        append(c, f->box, cb);
    }
    if (g->ncols == 0) { f->y = y; return; }
    grid_measure(c, g);
    int ncols = g->ncols, sp = (ncols + 1) * ns, alloc = f->cw - sp;
    if (alloc < 0) alloc = 0;
    /* percentage columns first */
    int fixed = 0, omin = 0, omax = 0;
    for (int i = 0; i < ncols; i++) {
        if (g->cpct[i] >= 0) { g->cw[i] = imax(g->cmin[i], (int)((int64_t)alloc * g->cpct[i] / 100)); fixed += g->cw[i]; }
        else { omin += g->cmin[i]; omax += g->cmax[i]; }
    }
    int rem = alloc - fixed;
    for (int i = 0; i < ncols; i++) {
        if (g->cpct[i] >= 0) continue;
        if (rem >= omax) {
            int extra = rem - omax;
            int share = omax > 0 ? (int)((int64_t)extra * g->cmax[i] / omax) : 0;
            if (omax == 0) { int no = 0; for (int k = 0; k < ncols; k++) if (g->cpct[k] < 0) no++; share = no ? extra / no : 0; }
            g->cw[i] = g->cmax[i] + share;
        } else if (rem > omin && omax > omin) {
            g->cw[i] = g->cmin[i] + (int)((int64_t)(g->cmax[i] - g->cmin[i]) * (rem - omin) / (omax - omin));
        } else g->cw[i] = g->cmin[i];
    }
    if (rem >= omax && omax >= 0) {                     /* give rounding leftovers to the last auto column */
        int sum = 0, last = -1;
        for (int i = 0; i < ncols; i++) { sum += g->cw[i]; if (g->cpct[i] < 0) last = i; }
        if (last >= 0 && sum < alloc) g->cw[last] += alloc - sum;
    }
    int colx[MAXCOLS + 1];
    colx[0] = ns;
    for (int i = 0; i < ncols; i++) colx[i + 1] = colx[i] + g->cw[i] + ns;
    /* lay out the cells */
    for (int i = 0; i < g->ncells; i++) {
        struct tcell *t = &g->cells[i];
        int w = colx[t->col + t->cs] - ns - colx[t->col];
        int lf = 0;
        if (g->collapse) { if (t->col > 0) lf |= LF_NO_LEFT_BORDER; if (t->row > 0) lf |= LF_NO_TOP_BORDER; }
        t->box = layout_box(c, 0, t->n, t->s, f->cw, -1, w, 0, 0, 0, lf);
        t->box->flags |= BF_CELL;
        t->h = t->box->h;
        if (t->rs == 1) g->rows[t->row].h = imax(g->rows[t->row].h, t->h);
    }
    for (int i = 0; i < g->ncells; i++) {
        struct tcell *t = &g->cells[i];
        if (t->rs <= 1) continue;
        int last = imin(t->row + t->rs, g->nrows) - 1, tot = 0;
        for (int r = t->row; r <= last; r++) tot += g->rows[r].h;
        tot += ns * (last - t->row);
        if (t->h > tot) g->rows[last].h += t->h - tot;
    }
    int ry = y + ns;
    for (int r = 0; r < g->nrows; r++) { g->rows[r].y = ry; ry += g->rows[r].h + ns; }
    for (int r = 0; r < g->nrows; r++) {
        struct trow *row = &g->rows[r];
        struct b_box *rb = newbox(c, BK_BLOCK);
        rb->flags = BF_ROW; rb->node = row->n; rb->style = row->s;
        rb->x = 0; rb->y = row->y; rb->w = f->cw; rb->h = row->h;
        append(c, f->box, rb);
        for (int i = 0; i < g->ncells; i++) {
            struct tcell *t = &g->cells[i];
            if (t->row != r) continue;
            int last = imin(t->row + t->rs, g->nrows) - 1;
            int hh = g->rows[last].y + g->rows[last].h - row->y;
            struct b_box *cb = t->box;
            int used = 0;
            for (const struct b_box *ch = cb->first; ch; ch = ch->next) if (!(ch->flags & BF_FLOAT)) used = imax(used, ch->y + ch->h);
            int diff = hh - cb->bor[0] - cb->pad[0] - cb->bor[2] - cb->pad[2] - used;
            if (diff > 0) {
                int va = t->s->vertical_align, sh = va == K_middle ? diff / 2 : va == K_bottom ? diff : 0;
                if (sh) for (struct b_box *ch = cb->first; ch; ch = ch->next) ch->y += sh;
            }
            if (hh > cb->h) cb->h = hh;
            cb->x = colx[t->col]; cb->y = 0;
            append(c, rb, cb);
        }
    }
    f->y = ry;
}

/* ---- flex layout ------------------------------------------------------------------------------------------------- */
static int ai_of(const struct b_style *container, const struct b_style *item)
{
    if (item->align_self != K_auto) return item->align_self;
    return container->align_items;
}

/* ---- grid (columns only): display:grid lays its items out as rows of grid-template-columns tracks ------------------ */
#define MAXTRACKS 256                                    /* columns */
struct gtr { int fr, w, min, a; };
#define GN_MAX 48
struct gnl { int n; struct { char nm[28]; int line; } e[GN_MAX]; };                 /* named grid lines of one axis: name and 1-based line number */
static struct gnl *gt_gn;                                 /* where gt_list records the [names] it meets (NULL: nowhere) */

static void gn_add(struct gnl *g, const char *nm, size_t l, int line)
{
    if (!g || !l || l >= sizeof g->e[0].nm || g->n >= GN_MAX) return;
    memcpy(g->e[g->n].nm, nm, l); g->e[g->n].nm[l] = 0; g->e[g->n].line = line; g->n++;
}

/* the line named nm (l bytes), the nth one of that name (1 = first); 0 when there is none */
static int gn_find(const struct gnl *g, const char *nm, size_t l, int nth)
{
    if (!g) return 0;
    for (int i = 0; i < g->n; i++)
        if (strlen(g->e[i].nm) == l && !memcmp(g->e[i].nm, nm, l) && --nth <= 0) return g->e[i].line;
    return 0;
}                       /* fr > 0: flexible (x1000); a: auto (as big as its items, then stretched); else fixed size w */

static const char *gt_skip(const char *p) { while (*p == ' ' || *p == '\t' || *p == '\n' || *p == ',') p++; return p; }

/* one number with optional fraction (x1000) and a unit; returns the end or 0 */
static const char *gt_num(const char *p, long long *num, char *unit)
{
    int neg = 0;
    long long v = 0, frac = 0, div = 1;
    if (*p == '-') { neg = 1; p++; }
    if (!(*p >= '0' && *p <= '9') && *p != '.') return 0;
    while (*p >= '0' && *p <= '9') { if (v < 100000000) v = v * 10 + (*p - '0'); p++; }
    if (*p == '.') { p++; while (*p >= '0' && *p <= '9') { if (div < 1000) { frac = frac * 10 + (*p - '0'); div *= 10; } p++; } }
    *num = (v * 1000 + (frac * 1000) / div) * (neg ? -1 : 1);
    int k = 0;
    while (((*p >= 'a' && *p <= 'z') || *p == '%') && k < 6) unit[k++] = *p++;
    unit[k] = 0;
    return p;
}

#define GRID_MAX 500000
static int gt_clamp(long long v) { return v > GRID_MAX ? GRID_MAX : v < -GRID_MAX ? -GRID_MAX : (int)v; }      /* a track never needs more; sums of tracks stay in an int */
static int gt_len(long long num, const char *unit, const struct b_style *s, int cw)
{
    if (!strcmp(unit, "%")) return gt_clamp((int64_t)cw * num / 100000);
    if (!strcmp(unit, "em") || !strcmp(unit, "rem")) return gt_clamp((int64_t)px(s->font_px) * num / 1000);
    return gt_clamp(num / 1000);
}

static const char *gt_close(const char *p)               /* p just after '(' : the matching ')' */
{
    int d = 1;
    while (*p && d) { if (*p == '(') d++; else if (*p == ')') d--; if (d) p++; }
    return p;
}

static int gt_list(const char *p, const char *end, const struct b_style *s, int cw, int gap, struct gtr *t, int n, int depth, int cap)
{
    while (n < cap) {
        p = gt_skip(p);
        if (p >= end || !*p) break;
        long long num; char unit[8];
        struct gtr g = { 0, 0, 0, 0 };
        if (!strncmp(p, "repeat(", 7) && depth < 2) {
            const char *a = p + 7, *e = gt_close(a);
            a = gt_skip(a);
            int cnt = 1, autofit = 0;
            if (!strncmp(a, "auto-fill", 9) || !strncmp(a, "auto-fit", 8)) { autofit = 1; while (*a && *a != ',') a++; }
            else { const char *q = gt_num(a, &num, unit); if (q) { cnt = (int)(num / 1000); a = q; } while (*a && *a != ',') a++; }
            if (*a == ',') a++;
            struct gtr in[MAXTRACKS];
            struct gnl ig;
            struct gnl *outer = gt_gn;
            ig.n = 0; gt_gn = outer ? &ig : 0;
            int ni = gt_list(a, e, s, cw, gap, in, 0, depth + 1, MAXTRACKS);
            gt_gn = outer;
            if (autofit) {
                int mw = 0;
                for (int i = 0; i < ni; i++) mw += imax(in[i].min, in[i].fr ? 0 : in[i].w);
                int per = mw + gap * ni;
                cnt = per > 0 ? imax(1, (cw + gap) / per) : 1;
            }
            if (outer) for (int r = 0; r < cnt && r < MAXTRACKS; r++) for (int i = 0; i < ig.n; i++) gn_add(outer, ig.e[i].nm, strlen(ig.e[i].nm), n + r * ni + ig.e[i].line);
            for (int r = 0; r < cnt && n < cap; r++) for (int i = 0; i < ni && n < cap; i++) t[n++] = in[i];
            p = *e ? e + 1 : e;
            continue;
        }
        if (!strncmp(p, "minmax(", 7)) {
            const char *a = p + 7, *e = gt_close(a);
            long long n1, n2; char u1[8], u2[8];
            const char *q = gt_num(gt_skip(a), &n1, u1);
            if (q) g.min = gt_len(n1, u1, s, cw);
            while (*a && *a != ',' && a < e) a++;
            if (*a == ',') a++;
            q = gt_num(gt_skip(a), &n2, u2);
            if (q && !strcmp(u2, "fr")) g.fr = gt_clamp(n2);
            else if (q) g.w = imax(g.min, gt_len(n2, u2, s, cw));
            else g.a = 1;                                  /* auto, max-content, ... */
            t[n++] = g;
            p = *e ? e + 1 : e;
            continue;
        }
        const char *q = gt_num(p, &num, unit);
        if (q) {
            if (!strcmp(unit, "fr")) g.fr = gt_clamp(num); else g.w = gt_len(num, unit, s, cw);
            p = q;
        } else {                                           /* auto, min-content, fit-content(...), a line name */
            if (*p == '[') {                               /* line names: [a b] sit on the line before the next track */
                p++;
                for (;;) {
                    while (*p == ' ' || *p == '	') p++;
                    if (!*p || *p == ']') break;
                    const char *w = p;
                    while (*p && *p != ' ' && *p != '	' && *p != ']') p++;
                    gn_add(gt_gn, w, (size_t)(p - w), n + 1);
                }
                if (*p) p++;
                continue;
            }
            g.a = 1;
            while (*p && *p != ' ' && *p != '(') p++;
            if (*p == '(') p = gt_close(p + 1) + (*gt_close(p + 1) ? 1 : 0);
        }
        t[n++] = g;
    }
    return n;
}

/* ---- CSS grid ------------------------------------------------------------------------------------------------------
 * Tracks come from grid-template-columns/-rows (px, %, em, fr, auto, minmax(), repeat(), auto-fill/auto-fit) and grid-auto-rows; items are
 * placed by grid-column/-row (line numbers, negative lines, span), grid-area (name from grid-template-areas, or "r / c / r / c") or automatically,
 * row by row. justify-/align-items and -self place an item inside its cell. grid-auto-flow: column / dense and grid-auto-columns add implicit columns. Named lines ([a b] in the templates, and a-start / a-end of the areas) work in grid-column/-row/-area. Not done: implicit columns for explicit placements. */
#define MAXGR 1000                                       /* rows */
#define GRID_PROBES 4000000                              /* cells looked at while placing items: the work a hostile grid can ask for */

static int cg_area(const char *a, const char *nm, size_t nl, int *r0, int *c0, int *r1, int *c1)   /* nm NULL: the size of the template (rows, columns) in *r1, *c1 */
{
    int r = 0, found = 0, mc = 0;
    while (*a) {
        if (*a != '"' && *a != '\'') { a++; continue; }
        char q = *a++;
        int c = 0;
        while (*a && *a != q) {
            if (*a == ' ') { a++; continue; }
            const char *w = a;
            while (*a && *a != q && *a != ' ') a++;
            if (nm && (size_t)(a - w) == nl && !strncmp(w, nm, nl)) {
                if (!found) { *r0 = *r1 = r; *c0 = *c1 = c; found = 1; }
                else { *r0 = imin(*r0, r); *r1 = imax(*r1, r); *c0 = imin(*c0, c); *c1 = imax(*c1, c); }
            }
            c++;
        }
        mc = imax(mc, c);
        if (*a) a++;
        r++;
    }
    if (!nm) { *r1 = r; *c1 = mc; return r > 0; }
    return found;
}

/* one grid line: "3", "-1", "span 2", an area name (its start line, or its end line when isend), "" / "auto" */
static void cg_line(const char *p, int col, int isend, const char *areas, const struct gnl *gn, int *line, int *span)
{
    long long n; char u[8];
    *line = *span = 0;
    if (!p) return;
    while (*p == ' ') p++;
    if (!strncmp(p, "span", 4)) { const char *q = gt_num(gt_skip(p + 4), &n, u); *span = q ? imax(1, (int)(n / 1000)) : 1; return; }
    if (gt_num(p, &n, u)) { *line = (int)(n / 1000); return; }
    if (!*p || !strncmp(p, "auto", 4)) return;
    size_t l = 0;
    while (p[l] && p[l] != ' ' && p[l] != '/') l++;
    {                                                       /* a named line: "a", "a 2" (the second one), or the implicit a-start / a-end of [a-start] ... [a-end] */
        const char *q = gt_skip(p + l);
        int nth = 1;
        long long k; char u2[8];
        if (*q && *q != '/' && gt_num(q, &k, u2) && k >= 1000) nth = (int)(k / 1000);
        int ln = gn_find(gn, p, l, nth);
        if (!ln) {
            char nb[40];
            if (l + 7 < sizeof nb) { memcpy(nb, p, l); memcpy(nb + l, isend ? "-end" : "-start", isend ? 5 : 7); ln = gn_find(gn, nb, l + (isend ? 4 : 6), nth); }
        }
        if (ln) { *line = ln; return; }
    }
    if (!areas) {
        return;
    }
    int r0, c0, r1, c1;
    if (l > 6 && !strncmp(p + l - 6, "-start", 6) && cg_area(areas, p, l - 6, &r0, &c0, &r1, &c1)) { *line = col ? c0 + 1 : r0 + 1; return; }       /* area implicit lines */
    if (l > 4 && !strncmp(p + l - 4, "-end", 4) && cg_area(areas, p, l - 4, &r0, &c0, &r1, &c1)) { *line = col ? c1 + 2 : r1 + 2; return; }
    if (cg_area(areas, p, l, &r0, &c0, &r1, &c1)) *line = (col ? (isend ? c1 + 2 : c0 + 1) : (isend ? r1 + 2 : r0 + 1));
}

/* start index (-1 = auto) and span of an item on one axis; nt = explicit tracks on it */
static int cg_axis(const char *st, const char *en, const char *areas, const struct gnl *gn, int col, int nt, int *len)
{
    int sl, ss, el, es, span, start = -1;
    if (st && (!en || !en[0] || !strncmp(en, "auto", 4))) {                  /* "grid-column: name" is "name / name" */
        const char *q = st;
        while (*q == ' ') q++;
        if (((*q | 32) >= 'a' && (*q | 32) <= 'z') && strncmp(q, "span", 4) && strncmp(q, "auto", 4)) en = q;
    }
    cg_line(st, col, 0, areas, gn, &sl, &ss);
    cg_line(en, col, 1, areas, gn, &el, &es);
    if (sl < 0) sl = nt + 2 + sl;
    if (el < 0) el = nt + 2 + el;
    span = ss ? ss : es ? es : 1;
    if (sl > 0) { start = sl - 1; if (el > 0 && !es && !ss) { if (el > sl) span = el - sl; else if (el < sl) { start = el - 1; span = sl - el; } } }
    else if (el > 0) start = imax(0, el - 1 - span);
    if (col) { if (span > nt) span = nt; if (start >= 0 && start + span > nt) start = nt - span; }
    *len = imax(1, imin(span, MAXGR));
    return start;
}

static int cg_al(int kw)                                 /* 0 stretch, 1 start, 2 center, 3 end */
{
    if (kw == K_center) return 2;
    if (kw == K_end || kw == K_flex_end) return 3;
    if (kw == K_start || kw == K_flex_start || kw == K_baseline) return 1;
    return 0;
}

static void grid_fill2(struct flow *f, const struct b_node *n)
{
    struct ctx *c = f->c;
    const struct b_style *s = f->st;
    struct fitem *it;
    for (const struct b_node *ch = n->first; ch; ch = ch->next)
        if (ch->type == B_NODE_ELEMENT && ch->style && NSTY(ch)->display != K_none && out_of_flow(NSTY(ch))) abs_register(f, ch, NSTY(ch));
    int cnt = flex_collect(c->a, n, &it);
    if (!cnt) return;
    const char *ar = s->grid_areas;
    int cgap = imin(imax(px(s->column_gap), 0), GRID_MAX), rgap = imin(imax(px(s->row_gap), 0), GRID_MAX);
    struct gtr ct[MAXTRACKS], au[MAXTRACKS], ac[MAXTRACKS];
    struct gtr *rt = b_alloc(&c->scratch, (size_t)MAXGR * sizeof *rt);       /* the row, occupancy and position tables live in the scratch arena */
    int *rh = b_alloc(&c->scratch, (size_t)(MAXGR + 1) * sizeof *rh), *ry = b_alloc(&c->scratch, (size_t)(MAXGR + 1) * sizeof *ry);
    if (!rt || !rh || !ry) return;
    struct gnl gcn, grn;
    gcn.n = grn.n = 0;
    gt_gn = &gcn;
    int nc = s->grid_cols ? gt_list(s->grid_cols, s->grid_cols + strlen(s->grid_cols), s, f->cw, cgap, ct, 0, 0, MAXTRACKS) : 0;
    gt_gn = &grn;
    int nr = s->grid_rows ? gt_list(s->grid_rows, s->grid_rows + strlen(s->grid_rows), s, imax(f->defh, 0), rgap, rt, 0, 0, MAXGR) : 0;
    gt_gn = 0;
    int na = s->grid_auto_rows ? gt_list(s->grid_auto_rows, s->grid_auto_rows + strlen(s->grid_auto_rows), s, imax(f->defh, 0), rgap, au, 0, 0, MAXTRACKS) : 0;
    int nac = s->grid_auto_cols ? gt_list(s->grid_auto_cols, s->grid_auto_cols + strlen(s->grid_auto_cols), s, f->cw, cgap, ac, 0, 0, MAXTRACKS) : 0;
    int colflow = s->grid_flow & 1, dense = (s->grid_flow & 2) != 0;
    if (ar) {                                              /* the areas give a template of their own size when the tracks are not listed */
        int ar_r, ar_c, d0, d1;
        cg_area(ar, 0, 0, &d0, &d1, &ar_r, &ar_c);
        for (; nc < ar_c && nc < MAXTRACKS; nc++) { memset(&ct[nc], 0, sizeof ct[nc]); ct[nc].fr = 1000; }
        for (; nr < ar_r && nr < MAXGR; nr++) { memset(&rt[nr], 0, sizeof rt[nr]); rt[nr].a = 1; }
    }
    int ncx = nc;                                         /* the explicit columns: with auto-flow: column none means all columns are implicit */
    if (!nc) { memset(&ct[0], 0, sizeof ct[0]); ct[0].a = 1; nc = 1; }
    /* placement */
    int rows = nr, auto_rows = 0, auto_cols = 0, auto_rmax = 1, rowcap, nc0 = colflow ? ncx : nc, ncs = nc;
    long budget = GRID_PROBES;
    for (int i = 0; i < cnt; i++) {
        struct fitem *q = &it[i];
        const struct b_style *is = q->s;
        const char *st[4] = { is->gpl[0], is->gpl[1], is->gpl[2], is->gpl[3] }, *ga = is->grid_area;
        char part[4][64];
        if (ga && ar) {
            const char *sl = strchr(ga, '/');
            if (!sl) { st[0] = ga; st[1] = st[2] = st[3] = 0; int r0, c0, r1, c1; size_t l = strlen(ga); while (l && ga[l - 1] == ' ') l--;
                if (cg_area(ar, ga, l, &r0, &c0, &r1, &c1)) { q->gr = r0; q->gc = c0; q->grs = r1 - r0 + 1; q->gcs = c1 - c0 + 1; st[0] = 0; }
                else q->gr = q->gc = -1, q->grs = q->gcs = 1;
                if (!st[0] && q->gr >= 0) goto placed; }
        }
        if (ga && strchr(ga, '/')) {                       /* row-start / column-start / row-end / column-end */
            const char *p = ga;
            for (int k = 0; k < 4; k++) {
                const char *e = strchr(p, '/');
                size_t l = e ? (size_t)(e - p) : strlen(p);
                if (l > 63) l = 63;
                memcpy(part[k], p, l); part[k][l] = 0;
                p = e ? e + 1 : p + l;
            }
            st[2] = part[0]; st[0] = part[1]; st[3] = part[2]; st[1] = part[3];
        }
        q->gc = cg_axis(st[0], st[1], ar, &gcn, 1, nc, &q->gcs);
        q->gr = cg_axis(st[2], st[3], ar, &grn, 0, nr, &q->grs);
        if (q->gr >= MAXGR) q->gr = MAXGR - 1;
    placed:
        if (q->gr >= 0 && q->gc >= 0) rows = imax(rows, imin(q->gr + q->grs, MAXGR));
        else { auto_rows += imin(q->grs, MAXGR); auto_cols += q->gcs; auto_rmax = imax(auto_rmax, imin(q->grs, MAXGR)); }
    }
    if (colflow) {                                        /* auto-flow: column fills each column top to bottom (the explicit rows, or one) and adds columns */
        rows = imin(imax(rows, auto_rmax), MAXGR);
        rowcap = imin(MAXGR, rows + 1);
        ncs = imin(MAXTRACKS, nc + auto_cols + 1);
    } else rowcap = imin(MAXGR, rows + auto_rows + 1);                /* no placement can need more rows than that */
    uint8_t *occ = b_alloc(&c->scratch, (size_t)rowcap * (size_t)ncs);
    if (!occ) return;
    for (int i = 0; i < cnt; i++) {
        struct fitem *q = &it[i];
        if (q->gr < 0 || q->gc < 0) continue;
        for (int r = q->gr; r < imin(q->gr + q->grs, rowcap); r++) for (int k = q->gc; k < q->gc + q->gcs && k < nc; k++) occ[(size_t)r * (size_t)ncs + (size_t)k] = 1;
    }
    int cr = 0, cc = 0, used = nc;
    for (int i = 0; colflow && i < cnt; i++) {
        struct fitem *q = &it[i];
        if (q->gr >= 0 && q->gc >= 0) continue;
        int defr = q->gr >= 0, defc = q->gc >= 0;
        q->grs = imin(q->grs, rows); q->gcs = imin(q->gcs, ncs);
        if (dense) cr = cc = 0;
        if (defc) { if (q->gc < cc) cr = 0; cc = q->gc; }
        else if (defr) { if (q->gr < cr) cc++; cr = q->gr; }
        for (;;) {
            if (!defr && cr + q->grs > rows) { if (defc) { cr = imax(rows - q->grs, 0); break; } cr = 0; cc++; }
            if (cc + q->gcs > ncs) { cc = ncs - q->gcs; break; }
            int free_ = 1;
            for (int r = cr; r < imin(cr + q->grs, rowcap) && free_ && budget > 0; r++) for (int k = cc; k < cc + q->gcs; k++) { budget--; if (occ[(size_t)r * (size_t)ncs + (size_t)k]) { free_ = 0; break; } }
            if (free_ || budget <= 0) break;
            if (defr) cc++; else cr++;
        }
        q->gr = cr; q->gc = cc;
        for (int r = cr; r < imin(cr + q->grs, rowcap); r++) for (int k = cc; k < cc + q->gcs && k < ncs; k++) occ[(size_t)r * (size_t)ncs + (size_t)k] = 1;
        used = imax(used, cc + q->gcs);
        cr += q->grs;
    }
    for (int i = 0; !colflow && i < cnt; i++) {
        struct fitem *q = &it[i];
        if (q->gr >= 0 && q->gc >= 0) continue;
        q->gcs = imin(q->gcs, nc);
        if (q->gc >= 0) { if (q->gc < cc) cr++; cc = q->gc; }
        else if (q->gr >= 0) { cr = q->gr; cc = 0; }
        for (;;) {
            if (cc + q->gcs > nc) { cc = 0; if (q->gc >= 0) cc = q->gc; cr++; }
            if (cr >= rowcap - 1) { cr = rowcap - 1; break; }
            int free_ = 1;
            for (int r = cr; r < imin(cr + q->grs, rowcap) && free_ && budget > 0; r++) for (int k = cc; k < cc + q->gcs; k++) { budget--; if (occ[(size_t)r * (size_t)ncs + (size_t)k]) { free_ = 0; break; } }
            if (free_ || budget <= 0) break;
            if (q->gc >= 0) cr++; else cc++;
        }
        q->gr = cr; q->gc = cc;
        for (int r = cr; r < imin(cr + q->grs, rowcap); r++) for (int k = cc; k < cc + q->gcs && k < nc; k++) occ[(size_t)r * (size_t)ncs + (size_t)k] = 1;
        rows = imax(rows, imin(cr + q->grs, rowcap));
        cc += q->gcs;
    }
    for (int k = nc0; k < used && k < MAXTRACKS; k++) { if (nac) ct[k] = ac[(k - nc0) % nac]; else { memset(&ct[k], 0, sizeof ct[k]); ct[k].a = 1; } }
    nc = imin(used, MAXTRACKS);
    for (int r = nr; r < rows; r++) { if (na) rt[r] = au[(r - nr) % na]; else { memset(&rt[r], 0, sizeof rt[r]); rt[r].a = 1; } }
    nr = rows;
    /* item sizes and the column widths */
    int cwid[MAXTRACKS];
    for (int i = 0; i < cnt; i++) {
        struct fitem *q = &it[i];
        const struct b_style *is = q->s;
        q->ml = nz(rl(&is->margin[3], f->cw)); q->mr = nz(rl(&is->margin[1], f->cw));
        q->mt = nz(rl(&is->margin[0], f->cw)); q->mb = nz(rl(&is->margin[2], f->cw));
        q->ph = 0;
        for (int k = 1; k < 4; k += 2) q->ph += nz(rl(&is->padding[k], f->cw)) + px(is->border_w[k]);
        int mn = 0, mx = 0;
        if (q->n) intr_content(c, q->n, is, &mn, &mx);
        else { scratch_begin(c); struct ist st = { c, 0, 0, 0, 0 }; i_text(&st, q->text->text, q->text->len, is); i_endline(&st); mn = st.mn; mx = st.mx; scratch_end(c); }
        int w = rl(&is->width, f->cw);
        q->mn = mn + q->ph + q->ml + q->mr;
        q->mx = (w != AUTO ? (is->box_sizing == K_border_box ? w : w + q->ph) : mx + q->ph) + q->ml + q->mr;
    }
    {
        int sumfix = 0, sumfr = 0, nauto = 0;
        for (int k = 0; k < nc; k++) {
            cwid[k] = ct[k].fr ? ct[k].min : ct[k].a ? ct[k].min : ct[k].w;
            if (ct[k].a) for (int i = 0; i < cnt; i++) if (it[i].gc == k && it[i].gcs == 1) cwid[k] = imax(cwid[k], it[i].mx);
            if (ct[k].fr) sumfr += ct[k].fr; else { sumfix += cwid[k]; nauto += ct[k].a; }
        }
        int rem = f->cw - cgap * (nc - 1) - sumfix;
        if (sumfr) { for (int k = 0; k < nc; k++) if (ct[k].fr) cwid[k] = imax(ct[k].min, (int)((int64_t)imax(rem, 0) * ct[k].fr / sumfr)); }
        else if (rem > 0 && nauto) { int per = rem / nauto; for (int k = 0; k < nc; k++) if (ct[k].a) cwid[k] += per; }
        else if (rem < 0) {                                /* too wide: the auto columns give way */
            int tot = 0;
            for (int k = 0; k < nc; k++) if (ct[k].a) tot += cwid[k];
            for (int k = 0; k < nc && tot > 0; k++) if (ct[k].a) cwid[k] = imax(ct[k].min, cwid[k] + (int)((int64_t)rem * cwid[k] / tot));
        }
    }
    int cx[MAXTRACKS + 1];
    cx[0] = 0;
    for (int k = 0; k < nc; k++) cx[k + 1] = cx[k] + cwid[k] + cgap;
    /* boxes at their column width, then the row heights */
    for (int r = 0; r < nr; r++) rh[r] = rt[r].fr || rt[r].a ? rt[r].min : rt[r].w;
    for (int i = 0; i < cnt; i++) {
        struct fitem *q = &it[i];
        const struct b_style *is = q->s;
        int W = cx[q->gc + q->gcs] - cgap - cx[q->gc];
        int ja = cg_al(is->justify_self != K_auto ? is->justify_self : s->justify_items);
        int stretch = ja == 0 && rl(&is->width, W) == AUTO;
        q->box = layout_box(c, 0, q->n ? q->n : q->text, is, W, -1, stretch ? imax(W - q->ml - q->mr, 0) : AUTO, !stretch && rl(&is->width, W) == AUTO, 0, 0, 0);
        if (q->grs == 1) rh[q->gr] = imax(rh[q->gr], q->box->h + q->mt + q->mb);
    }
    for (int r = 0; r < nr; r++) rh[r] = imin(imax(rh[r], 0), GRID_MAX);
    for (int i = 0; i < cnt; i++) {                        /* an item spanning rows grows the last one when the rows are too short for it */
        struct fitem *q = &it[i];
        if (q->grs < 2) continue;
        int have = rgap * (q->grs - 1), last = imin(q->gr + q->grs, nr) - 1;
        for (int r = q->gr; r <= last; r++) have += rh[r];
        int need = q->box->h + q->mt + q->mb;
        if (need > have) rh[last] = imin(rh[last] + (need - have), GRID_MAX);
    }
    {                                                      /* a definite height is shared out by fr rows (or, without any, the auto rows) */
        int fixed = 0, sumfr = 0, nauto = 0;
        for (int r = 0; r < nr; r++) { if (rt[r].fr) sumfr += rt[r].fr; else { fixed += rh[r]; nauto += rt[r].a; } }
        int rem = f->defh - rgap * (nr - 1) - fixed;
        if (f->defh >= 0 && sumfr) { for (int r = 0; r < nr; r++) if (rt[r].fr) rh[r] = imax(rh[r], (int)((int64_t)imax(rem, 0) * rt[r].fr / sumfr)); }
        else if (f->defh >= 0 && nauto && rem > 0) { int per = rem / nauto; for (int r = 0; r < nr; r++) if (rt[r].a) rh[r] += per; }
    }
    for (int r = 0; r < nr; r++) rh[r] = imin(imax(rh[r], 0), GRID_MAX);
    ry[0] = 0;
    for (int r = 0; r < nr; r++) ry[r + 1] = ry[r] + rh[r] + rgap;
    for (int i = 0; i < cnt; i++) {
        struct fitem *q = &it[i];
        struct b_box *b = q->box;
        const struct b_style *is = q->s;
        int W = cx[q->gc + q->gcs] - cgap - cx[q->gc], H = ry[imin(q->gr + q->grs, nr)] - rgap - ry[q->gr];
        int ja = cg_al(is->justify_self != K_auto ? is->justify_self : s->justify_items);
        int al = cg_al(is->align_self != K_auto ? is->align_self : s->align_items);
        int dx = 0, dy = 0;
        if (al == 0 && rl(&is->height, H) == AUTO) b->h = imax(H - q->mt - q->mb, 0);
        else if (al == 2) dy = (H - q->mt - q->mb - b->h) / 2;
        else if (al == 3) dy = H - q->mt - q->mb - b->h;
        if (ja == 2) dx = (W - q->ml - q->mr - b->w) / 2;
        else if (ja == 3) dx = W - q->ml - q->mr - b->w;
        b->x = cx[q->gc] + q->ml + imax(dx, 0); b->y = ry[q->gr] + q->mt + imax(dy, 0);
        append(c, f->box, b);
    }
    f->y = imax(ry[nr] - rgap, 0);
}

static void grid_fill(struct flow *f, const struct b_node *n)
{
    scratch_begin(f->c);
    grid_fill2(f, n);
    scratch_end(f->c);
}

static void flex_fill(struct flow *f, const struct b_node *n)
{
    struct ctx *c = f->c;
    const struct b_style *s = f->st;
    struct fitem *it;
    for (const struct b_node *ch = n->first; ch; ch = ch->next)                    /* absolute children of a flex container are not flex items */
        if (ch->type == B_NODE_ELEMENT && ch->style && NSTY(ch)->display != K_none && out_of_flow(NSTY(ch))) abs_register(f, ch, NSTY(ch));
    int cnt = flex_collect(c->a, n, &it);
    if (!cnt) return;
    int row = s->flex_dir == K_row || s->flex_dir == K_row_reverse;
    int rev = (s->flex_dir == K_row_reverse || s->flex_dir == K_column_reverse);
    if (rev) for (int i = 0, j = cnt - 1; i < j; i++, j--) { struct fitem t = it[i]; it[i] = it[j]; it[j] = t; }
    int gm = px(row ? s->column_gap : s->row_gap), gc = px(row ? s->row_gap : s->column_gap);
    int just = s->justify;
    if (rev) { if (just == K_flex_start || just == K_start) just = K_flex_end; else if (just == K_flex_end || just == K_end) just = K_flex_start; }

    if (row) {
        for (int i = 0; i < cnt; i++) {
            struct fitem *q = &it[i];
            const struct b_style *is = q->s;
            q->ml = rl(&is->margin[3], f->cw); q->mr = rl(&is->margin[1], f->cw);
            q->aml = q->ml == AUTO; q->amr = q->mr == AUTO;
            q->ml = nz(q->ml); q->mr = nz(q->mr);
            q->mt = nz(rl(&is->margin[0], f->cw)); q->mb = nz(rl(&is->margin[2], f->cw));
            q->ph = 0;
            for (int k = 1; k < 4; k += 2) q->ph += nz(rl(&is->padding[k], f->cw)) + px(is->border_w[k]);
            int mn = 0, mx = 0;
            if (q->n) intr_content(c, q->n, is, &mn, &mx);
            else { scratch_begin(c); struct ist st = { c, 0, 0, 0, 0 }; i_text(&st, q->text->text, q->text->len, is); i_endline(&st); mn = st.mn; mx = st.mx; scratch_end(c); }
            int bs = rl(&is->flex_basis, f->cw);
            if (bs == AUTO) bs = rl(&is->width, f->cw);
            int bb;                                        /* border-box main size */
            if (bs != AUTO) bb = (is->box_sizing == K_border_box) ? bs : bs + q->ph; else bb = mx + q->ph;
            q->base = bb; q->mn = mn + q->ph; q->mx = mx + q->ph;
            q->fin = bb;
        }
        /* split into lines */
        int i = 0, y = 0;
        while (i < cnt) {
            int j = i, sum = 0;
            while (j < cnt) {
                int outer = it[j].base + it[j].ml + it[j].mr;
                if (s->flex_wrap != K_nowrap && j > i && sum + gm + outer > f->cw) break;
                sum += (j > i ? gm : 0) + outer;
                j++;
            }
            int free = f->cw - sum;
            if (free > 0) {
                int tg = 0;
                for (int k = i; k < j; k++) tg += it[k].grow;
                if (tg > 0) for (int k = i; k < j; k++) it[k].fin = it[k].base + (int)((int64_t)free * it[k].grow / tg);
            } else if (free < 0) {
                int64_t ts = 0;
                for (int k = i; k < j; k++) ts += (int64_t)it[k].shrink * it[k].base;
                if (ts > 0) for (int k = i; k < j; k++) {
                    int cut = (int)((int64_t)(-free) * it[k].shrink * it[k].base / ts);
                    it[k].fin = imax(it[k].base - cut, imin(it[k].mn, it[k].base));
                }
            }
            int used = 0, naut = 0, cross = 0;
            for (int k = i; k < j; k++) {
                struct fitem *q = &it[k];
                q->box = layout_box(c, 0, q->n ? q->n : q->text, q->s, f->cw, -1, q->fin, 0, 0, 0, 0);
                used += q->fin + q->ml + q->mr;
                naut += q->aml + q->amr;
                cross = imax(cross, q->box->h + q->mt + q->mb);
            }
            used += gm * (j - i - 1);
            int fr = f->cw - used;
            if (fr < 0) fr = 0;
            int x = 0, extra = 0, nn = j - i;
            if (naut) { /* auto margins absorb the free space */ }
            else if (just == K_flex_end || just == K_end) x = fr;
            else if (just == K_center) x = fr / 2;
            else if (just == K_space_between && nn > 1) extra = fr / (nn - 1);
            else if (just == K_space_around) { extra = fr / nn; x = extra / 2; }
            else if (just == K_space_evenly) { extra = fr / (nn + 1); x = extra; }
            if (i == 0 && j == cnt && f->defh >= 0 && s->flex_wrap == K_nowrap) cross = imax(cross, f->defh);
            for (int k = i; k < j; k++) {
                struct fitem *q = &it[k];
                if (q->aml) x += naut ? fr / naut : 0;
                x += q->ml;
                struct b_box *b = q->box;
                int al = ai_of(s, q->s), outer_h = b->h + q->mt + q->mb, dy = 0;
                if (al == K_stretch && rl(&q->s->height, -1) == AUTO) b->h = cross - q->mt - q->mb;
                else if (al == K_center) dy = (cross - outer_h) / 2;
                else if (al == K_flex_end || al == K_end) dy = cross - outer_h;
                b->x = x; b->y = y + q->mt + dy;
                append(c, f->box, b);
                x += b->w + q->mr + gm + extra;
                if (q->amr) x += naut ? fr / naut : 0;
            }
            y += cross + (j < cnt ? gc : 0);
            i = j;
        }
        f->y = y;
    } else {
        int y = 0, total = 0, tg = 0;
        for (int i = 0; i < cnt; i++) {
            struct fitem *q = &it[i];
            const struct b_style *is = q->s;
            q->ml = nz(rl(&is->margin[3], f->cw)); q->mr = nz(rl(&is->margin[1], f->cw));
            q->mt = nz(rl(&is->margin[0], f->cw)); q->mb = nz(rl(&is->margin[2], f->cw));
            int al = ai_of(s, is);
            int stretch = al == K_stretch && rl(&is->width, f->cw) == AUTO;
            q->box = layout_box(c, 0, q->n ? q->n : q->text, is, f->cw, -1, stretch ? f->cw - q->ml - q->mr : AUTO, !stretch, 0, 0, 0);
            total += q->box->h + q->mt + q->mb;
            tg += q->grow;
        }
        total += gm * (cnt - 1);
        int fr = f->defh >= 0 ? f->defh - total : 0;
        if (fr > 0 && tg > 0) for (int i = 0; i < cnt; i++) it[i].box->h += (int)((int64_t)fr * it[i].grow / tg);
        if (fr > 0 && tg == 0) {
            if (just == K_flex_end || just == K_end) y = fr;
            else if (just == K_center) y = fr / 2;
        }
        for (int i = 0; i < cnt; i++) {
            struct fitem *q = &it[i];
            struct b_box *b = q->box;
            int al = ai_of(s, q->s), ow = b->w + q->ml + q->mr, dx = 0;
            if (al == K_center) dx = (f->cw - ow) / 2;
            else if (al == K_flex_end || al == K_end) dx = f->cw - ow;
            b->x = q->ml + dx; b->y = y + q->mt;
            append(c, f->box, b);
            y += b->h + q->mt + q->mb + gm;
        }
        f->y = imax(y - (cnt ? gm : 0), 0);
        if (f->defh >= 0 && f->y < f->defh && tg == 0 && fr <= 0) f->y = f->y;
    }
}

/* ---- the box -------------------------------------------------------------------------------------------------------- */
static struct b_box *layout_box(struct ctx *c, struct flow *pf, const struct b_node *n, const struct b_style *s,
                                int cbw, int cbh, int forced_bw, int shrink, int x_est, int y_est, int lflags)
{
    int mk = c->mk_valid, mkn = c->mk_n;
    c->mk_valid = 0;
    if (IS_REPL(n)) return build_img(c, n, s, cbw, forced_bw == AUTO && !shrink);
    struct b_box *b = newbox(c, BK_BLOCK);
    b->node = n; b->style = s;
    int d = s->display;
    int is_table = d == K_table || d == K_inline_table, is_flex = d == K_flex || d == K_inline_flex || d == K_grid || d == K_inline_grid;
    if (is_table) b->flags |= BF_TABLE;
    if (is_flex) b->flags |= BF_FLEX;
    if (cbw < 0) cbw = 0;
    int m[4], p[4], bd[4];
    for (int i = 0; i < 4; i++) { m[i] = rl(&s->margin[i], cbw); p[i] = nz(rl(&s->padding[i], cbw)); bd[i] = px(s->border_w[i]); if (p[i] < 0) p[i] = 0; }
    if (lflags & LF_NO_LEFT_BORDER) bd[3] = 0;
    if (lflags & LF_NO_TOP_BORDER) bd[0] = 0;
    int ph = p[1] + p[3] + bd[1] + bd[3], pv = p[0] + p[2] + bd[0] + bd[2];
    int bbox = s->box_sizing == K_border_box;
    int wspec = rl(&s->width, cbw), hspec = rl(&s->height, cbh);
    int ctlw = AUTO, ctlh = AUTO, hasctl = ctl_size(n, s, &ctlw, &ctlh);
    if (s->aspect > 0 && wspec == AUTO && hspec != AUTO && forced_bw == AUTO && !shrink)          /* aspect-ratio: width from a given height */
        wspec = (int)((int64_t)hspec * s->aspect / 4096);
    int cw;
    if (forced_bw != AUTO) cw = forced_bw - ph;
    else if (wspec != AUTO) cw = bbox ? wspec - ph : wspec;
    else if (hasctl && ctlw != AUTO) cw = ctlw;
    else if (shrink || is_table) {
        int mn, mx;
        intr_content(c, n, s, &mn, &mx);
        int avail = cbw - nz(m[1]) - nz(m[3]) - ph;
        cw = avail < mn ? mn : imin(avail, mx);
    } else cw = cbw - nz(m[1]) - nz(m[3]) - ph;
    if (forced_bw == AUTO) {
        int mw = rl(&s->max_w, cbw), nw = rl(&s->min_w, cbw);
        if (mw != AUTO) { int v = bbox ? mw - ph : mw; if (cw > v) cw = v; }
        if (nw != AUTO) { int v = bbox ? nw - ph : nw; if (cw < v) cw = v; }
    }
    if (cw < 0) cw = 0;
    int ml = m[3], mr = m[1];
    if (forced_bw == AUTO) {
        int free = cbw - cw - ph - nz(ml) - nz(mr);
        if (free > 0) {
            if (ml == AUTO && mr == AUTO) { ml = free / 2; mr = free - ml; }
            else if (ml == AUTO) ml = free;
            else if (mr == AUTO) mr = free;
        }
    }
    ml = nz(ml); mr = nz(mr);
    int mt = nz(m[0]), mb = nz(m[2]);

    int root = !pf || shrink || forced_bw != AUTO || s->overflow_x != K_visible || s->overflow_y != K_visible ||
               s->float_ != K_none || is_table || is_flex || d == K_inline_block;
    int topcol = !root && p[0] == 0 && bd[0] == 0;
    int botcol = !root && p[2] == 0 && bd[2] == 0 && hspec == AUTO;

    struct bfc own;
    memset(&own, 0, sizeof own);
    struct flow f;
    memset(&f, 0, sizeof f);
    f.c = c; f.box = b; f.st = s; f.cw = cw; f.top_open = topcol;
    f.defh = hspec == AUTO ? -1 : imax(0, bbox ? hspec - pv : hspec);
    if (root) { f.bfc = &own; f.ox = f.oy = 0; }
    else { f.bfc = pf->bfc; f.ox = pf->ox + x_est + bd[3] + p[3]; f.oy = pf->oy + y_est + bd[0] + p[0]; }
    f.ibase = c->nitems;
    if (mk && d == K_list_item && s->list_inside) f.inside_mk = mkn;
    struct cbinfo cbi = { 0, 0, c->cb };
    int is_cb = s->position != K_static_ || (n->tag == B_T_html && !c->icb);        /* the root is the initial containing block */
    if (is_cb) { c->cb = &cbi; if (!c->icb) c->icb = &cbi; }
    if (c->depth <= MAXDEPTH) {
        c->depth++;
        int sd = c->nitems;
        if (is_table) table_fill(&f, n);
        else if (is_flex) { if (d == K_grid || d == K_inline_grid) grid_fill(&f, n); else flex_fill(&f, n); }
        else flow_fill(&f, n);
        c->nitems = sd;
        c->depth--;
    }
    int hc = f.y, mb_eff = mb;
    if (botcol) mb_eff = mcoll(mb, f.pend_mb); else hc += f.pend_mb;
    if (root) hc = imax(hc, own.bottom - f.oy);
    if (hspec != AUTO) hc = f.defh;
    else if (hasctl && ctlh != AUTO) hc = imax(hc, ctlh);
    if (s->aspect > 0 && hspec == AUTO) {                                   /* aspect-ratio: height from the width (content may still grow it) */
        int ah = bbox ? (int)((int64_t)(cw + ph) * 4096 / s->aspect) - pv : (int)((int64_t)cw * 4096 / s->aspect);
        hc = imax(hc, ah);
    }
    int hmax = rl(&s->max_h, cbh), hmin = rl(&s->min_h, cbh);
    if (hmax != AUTO) hc = imin(hc, bbox ? hmax - pv : hmax);
    if (hmin != AUTO) hc = imax(hc, bbox ? hmin - pv : hmin);
    if (hc < 0) hc = 0;
    b->w = cw + ph; b->h = hc + pv;
    b->mar[0] = (int16_t)(topcol ? mcoll(mt, f.esc_mt) : mt);
    b->mar[1] = (int16_t)mr; b->mar[2] = (int16_t)mb_eff; b->mar[3] = (int16_t)ml;
    for (int i = 0; i < 4; i++) { b->pad[i] = (int16_t)p[i]; b->bor[i] = (int16_t)bd[i]; }
    if (is_cb) {
        if (cbi.head) abs_flush(c, b, &cbi);                /* fixed boxes met meanwhile queue on the root list being walked */
        c->cb = cbi.up;
        if (c->icb == &cbi) c->icb = 0;
    }
    return b;
}

/* ---- entry points ------------------------------------------------------------------------------------------------ */
static void extent(const struct b_box *b, int ox, int *maxx)
{
    int x = ox + b->x + b->w + nz(b->mar[1]);
    if (b->kind != BK_LINE && x > *maxx) *maxx = x;
    int cx = ox + b->x + b_box_content_x(b);
    for (const struct b_box *ch = b->first; ch; ch = ch->next) extent(ch, cx, maxx);
}

static int box_page_x(const struct b_box *b)
{
    int x = b->x, guard = 0;
    for (const struct b_box *q = b->parent; q && guard++ < 256; q = q->parent) x += q->x + b_box_content_x(q);
    return x;
}

/* the box of a sticky entry goes where the scroll puts it: its natural place, moved by what its offsets ask, kept inside its container */
static int stick_axis(int n, int vs, int vlen, int size, int a_start, int a_end, int lo, int hi)
{
    int p = n;
    if (a_end != AUTO && p + size > vs + vlen - a_end) p = vs + vlen - a_end - size;
    if (a_start != AUTO && p < vs + a_start) p = vs + a_start;
    if (hi < n) hi = n;                                                 /* already sticking out of its container: it does not slide further */
    if (lo > n) lo = n;
    if (p > hi) p = hi;
    if (p < lo) p = lo;
    return p;
}
static void sticky_apply(const struct b_layout *L, const struct b_sticky *k, int sx, int sy)
{
    int vsx = sx, vsy = sy, vw = 0, vh = 0, dx = 0, dy = 0;
    if (k->sc) { vsx = k->sc->scroll_x; vsy = k->sc->scroll; vw = k->sc->view_w; vh = k->sc->view_h; if (k->direct) { dx = vsx; dy = vsy; } }
    else { vw = L->viewport_w; vh = L->viewport_h; }
    int py = stick_axis(k->ay, vsy, vh, k->box->h, k->off[0], k->off[2], k->loy, k->hiy);
    int px = stick_axis(k->ax, vsx, vw, k->box->w, k->off[3], k->off[1], k->lox, k->hix);
    k->box->y = k->y0 + (py - k->ay) - dy;
    k->box->x = k->x0 + (px - k->ax) - dx;
}

int b_scroller_set(struct b_scroller *s, int y)
{
    int mx = s->content_h - s->view_h;
    if (y > mx) y = mx;
    if (y < 0) y = 0;
    int d = s->scroll - y;
    if (!d) return 0;
    for (struct b_box *c = s->box->first; c; c = c->next) if (c->pos != BP_FIXED) c->y += d;
    s->scroll = y;
    for (const struct b_sticky *k = s->stk; k; k = k->snext) sticky_apply(0, k, 0, 0);
    return 1;
}

int b_scroller_setx(struct b_scroller *s, int x)
{
    int mx = s->content_w - s->view_w;
    if (x > mx) x = mx;
    if (x < 0) x = 0;
    int d = s->scroll_x - x;
    if (!d) return 0;
    for (struct b_box *c = s->box->first; c; c = c->next) if (c->pos != BP_FIXED) c->x += d;
    s->scroll_x = x;
    for (const struct b_sticky *k = s->stk; k; k = k->snext) sticky_apply(0, k, 0, 0);
    return 1;
}

int b_scroller_move(struct b_scroller *s, int dx, int dy)
{
    int a = dy ? b_scroller_set(s, s->scroll + dy) : 0;
    int b = dx ? b_scroller_setx(s, s->scroll_x + dx) : 0;
    return a | b;
}

static int box_page_y(const struct b_box *b)
{
    int y = b->y, guard = 0;
    for (const struct b_box *q = b->parent; q && guard++ < 256; q = q->parent) y += q->y + b_box_content_y(q);
    return y;
}

static void collect_scrollers(struct b_layout *L, struct b_box *b, int depth, struct b_scroller *cur)
{
    if (depth > 64) return;
    const struct b_style *s = b->style;
    if (b != L->root && b->kind == BK_BLOCK && !b->pos && s && s->position == K_sticky && b->parent) {
        int off[4];
        for (int i = 0; i < 4; i++) off[i] = rl(&s->off[i], i & 1 ? L->viewport_w : L->viewport_h);
        if (off[0] != AUTO || off[1] != AUTO || off[2] != AUTO || off[3] != AUTO) {
            struct b_sticky *k = b_alloc(&L->arena, sizeof *k);
            if (k) {
                const struct b_box *p = b->parent;
                int ox = 0, oy = 0;                                      /* origin of the space: the page, or the padding edge of the scroll box */
                if (cur) { ox = box_page_x(cur->box) + cur->box->bor[3]; oy = box_page_y(cur->box) + cur->box->bor[0]; }
                memcpy(k->off, off, sizeof off);
                k->box = b; k->sc = cur; k->x0 = b->x; k->y0 = b->y;
                k->ax = box_page_x(b) - ox; k->ay = box_page_y(b) - oy;
                k->direct = cur && p == cur->box;
                k->loy = box_page_y(p) + p->bor[0] + p->pad[0] - oy; k->lox = box_page_x(p) + p->bor[3] + p->pad[3] - ox;
                if (k->direct) { k->hiy = cur->content_h - p->pad[2] - b->h - nz(b->mar[2]); k->hix = cur->content_w - p->pad[1] - b->w - nz(b->mar[1]); }
                else {
                    k->hiy = box_page_y(p) + p->h - p->bor[2] - p->pad[2] - b->h - nz(b->mar[2]) - oy;
                    k->hix = box_page_x(p) + p->w - p->bor[1] - p->pad[1] - b->w - nz(b->mar[1]) - ox;
                }
                k->next = L->sticky; L->sticky = k;
                if (cur) { k->snext = cur->stk; cur->stk = k; }
            }
        }
    }
    int sy_on = s && (s->overflow_y == K_auto || s->overflow_y == K_scroll), sx_on = s && (s->overflow_x == K_auto || s->overflow_x == K_scroll);
    if (b != L->root && b->kind == BK_BLOCK && (sy_on || sx_on)) {
        int ext = 0, extx = 0;
        for (const struct b_box *c = b->first; c; c = c->next) {
            if (c->pos == BP_FIXED) continue;
            int e = c->y + c->h + nz(c->mar[2]);
            if (e > ext) ext = e;
            if (sx_on) extent(c, 0, &extx);
        }
        int vh = b->h - b->bor[0] - b->bor[2], vw = b->w - b->bor[1] - b->bor[3];
        int ch = b->pad[0] + ext + b->pad[2], cw = b->pad[3] + extx + b->pad[1];
        if (!sy_on || ch < vh) ch = vh;
        if (!sx_on || cw < vw) cw = vw;
        if ((ch > vh || cw > vw) && vh > 0 && vw > 0) {
            struct b_scroller *sc = b_alloc(&L->arena, sizeof *sc);
            if (sc) {
                sc->box = b; sc->content_h = ch; sc->view_h = vh; sc->scroll = 0; sc->content_w = cw; sc->view_w = vw; sc->scroll_x = 0;
                sc->next = L->scrollers; L->scrollers = sc; sc->stk = 0; cur = sc;
            }
        }
    }
    for (struct b_box *c = b->first; c; c = c->next) collect_scrollers(L, c, depth + 1, cur);
}

static void number_text(struct b_box *b, int depth, int *seq)
{
    if (b->kind == BK_TEXT) b->aux = (*seq)++;
    if (depth > 2 * MAXDEPTH + 8) return;
    for (struct b_box *ch = b->first; ch; ch = ch->next) number_text(ch, depth + 1, seq);
}

int b_layout_document(struct b_layout *L, const struct b_mem *mem, struct b_styles *st, int viewport_w, int viewport_h,
                      const struct b_layout_env *env, size_t mem_limit)
{
    memset(L, 0, sizeof *L);
    b_arena_init(&L->arena, mem, mem_limit);
    L->viewport_w = viewport_w; L->viewport_h = viewport_h;
    struct ctx *c = b_alloc(&L->arena, sizeof *c);
    if (!c) return -1;
    c->L = L; c->a = &L->arena; c->env = env; c->vw = viewport_w; c->vh = viewport_h;
    struct b_node *html = st->doc->html;
    if (!html || !html->style) return 0;
    struct b_box *root = layout_box(c, 0, html, html->style, viewport_w, viewport_h, AUTO, 0, 0, 0, 0);
    root->x = nz(root->mar[3]); root->y = nz(root->mar[0]);
    L->root = root;
    L->height = root->y + root->h + nz(root->mar[2]);
    L->width = viewport_w;
    int seq = 0;
    number_text(root, 0, &seq);
    int mx = 0;
    extent(root, 0, &mx);
    if (mx > L->width) L->width = mx;
    collect_scrollers(L, root, 0, 0);
    for (struct b_sticky *k = L->sticky; k; k = k->next) sticky_apply(L, k, 0, 0);
    if (c->scratch.chunks) b_arena_free(&c->scratch);
    L->cut = L->arena.oom != 0;
    return L->arena.oom ? -1 : 0;
}

void b_layout_free(struct b_layout *L) { b_arena_free(&L->arena); L->root = 0; L->fixed = 0; L->scrollers = 0; L->sticky = 0; }

void b_layout_scroll(struct b_layout *L, int sx, int sy)
{
    for (struct b_fixed *f = L->fixed; f; f = f->next) { f->box->x = f->x0 + sx; f->box->y = f->y0 + sy; }
    for (struct b_sticky *k = L->sticky; k; k = k->next) if (!k->sc) sticky_apply(L, k, sx, sy);       /* the ones inside a scroll box follow that box's scrolling, see b_scroller_set */
}

/* ---- dump for the goldens ---------------------------------------------------------------------------------------- */
static size_t dput(char *buf, size_t cap, size_t k, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) { if (k + 1 < cap) buf[k] = s[i]; k++; }
    if (cap) buf[k < cap ? k : cap - 1] = 0;
    return k;
}
static size_t dnum(char *buf, size_t cap, size_t k, int v)
{
    char t[16];
    int l = put_dec(t, v);
    return dput(buf, cap, k, t, (size_t)l);
}

static size_t dump_rec(const struct b_box *b, char *buf, size_t cap, size_t k)
{
    const char *nm = "anon";
    switch (b->kind) {
    case BK_LINE: nm = "line"; break;
    case BK_TEXT: nm = "t"; break;
    case BK_IMG: nm = "img"; break;
    case BK_MARKER: nm = "marker"; break;
    default: if (b->node) nm = b->node->name; else if (b->flags & BF_ROW) nm = "row";
    }
    k = dput(buf, cap, k, "(", 1);
    k = dput(buf, cap, k, nm, strlen(nm));
    k = dput(buf, cap, k, " ", 1); k = dnum(buf, cap, k, b->x);
    k = dput(buf, cap, k, ",", 1); k = dnum(buf, cap, k, b->y);
    k = dput(buf, cap, k, " ", 1); k = dnum(buf, cap, k, b->w);
    k = dput(buf, cap, k, "x", 1); k = dnum(buf, cap, k, b->h);
    if (b->kind == BK_TEXT || (b->kind == BK_MARKER && b->text)) {
        k = dput(buf, cap, k, " \"", 2); k = dput(buf, cap, k, b->text, b->len); k = dput(buf, cap, k, "\"", 1);
    }
    for (const struct b_box *ch = b->first; ch; ch = ch->next) { k = dput(buf, cap, k, " ", 1); k = dump_rec(ch, buf, cap, k); }
    return dput(buf, cap, k, ")", 1);
}

size_t b_layout_dump(const struct b_box *b, char *buf, size_t cap)
{
    if (cap) buf[0] = 0;
    if (!b) return 0;
    size_t k = dump_rec(b, buf, cap, 0);
    return k < cap ? k : cap - 1;
}
