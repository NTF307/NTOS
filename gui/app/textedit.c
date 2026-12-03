/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "textedit.h"

struct te_edit {
    size_t pos, dlen, ilen, cb, ab, ca;     /* caret/anchor before, caret after */
    char *del, *ins;
    uint32_t grp;
};

enum { K_OTHER, K_INS, K_DEL_BACK, K_DEL_FWD };
#define UNDO_MAX_RECORDS 4096
#define UNDO_MAX_BYTES   (8u << 20)

/* ------------------------------------------------------------------ memory / gap buffer */
static void *mem(struct textedit *t, void *p, size_t n) { return t->mrealloc(t->mctx, p, n); }

size_t te_len(const struct textedit *t) { return t->cap - (t->ge - t->gs); }

static inline unsigned at(const struct textedit *t, size_t i)
{
    return (unsigned char)(i < t->gs ? t->buf[i] : t->buf[i + (t->ge - t->gs)]);
}

static int ensure_gap(struct textedit *t, size_t need)
{
    size_t gap = t->ge - t->gs;
    if (gap >= need) return 0;
    size_t tail = t->cap - t->ge;
    size_t ncap = t->cap + (need - gap) + t->cap / 2 + 64;
    char *nb = mem(t, t->buf, ncap);
    if (!nb) return -NTOS_ENOMEM;
    memmove(nb + ncap - tail, nb + t->ge, tail);
    t->buf = nb; t->ge = ncap - tail; t->cap = ncap;
    return 0;
}

static void move_gap(struct textedit *t, size_t pos)
{
    if (pos < t->gs) {
        size_t n = t->gs - pos;
        memmove(t->buf + t->ge - n, t->buf + pos, n);
        t->ge -= n; t->gs = pos;
    } else if (pos > t->gs) {
        size_t n = pos - t->gs;
        memmove(t->buf + t->gs, t->buf + t->ge, n);
        t->gs += n; t->ge += n;
    }
}

/* delete dlen bytes at pos, insert ilen bytes there; no undo, no caret handling */
static int raw_replace(struct textedit *t, size_t pos, size_t dlen, const char *ins, size_t ilen)
{
    if (ensure_gap(t, ilen)) return -NTOS_ENOMEM;
    move_gap(t, pos);
    t->ge += dlen;
    if (ilen) memcpy(t->buf + t->gs, ins, ilen);
    t->gs += ilen;
    t->lines_ok = 0;
    t->version++;
    return 0;
}

size_t te_copy(const struct textedit *t, size_t from, size_t to, char *out)
{
    size_t len = te_len(t);
    if (to > len) to = len;
    if (from > to) from = to;
    size_t n = to - from;
    for (size_t i = 0; i < n; i++) out[i] = (char)at(t, from + i);
    return n;
}

const char *te_flatten(struct textedit *t, size_t *len)
{
    size_t n = te_len(t);
    if (ensure_gap(t, 1)) return NULL;
    move_gap(t, n);
    t->buf[t->gs] = 0;                  /* gap is at the end: buf[n] is gap storage */
    if (len) *len = n;
    return t->buf;
}

/* ------------------------------------------------------------------ utf-8 */
static uint32_t dec(const struct textedit *t, size_t p, size_t len, size_t *n)
{
    unsigned c = at(t, p);
    if (c < 0x80) { *n = 1; return c; }
    int k = c >= 0xF0 && c < 0xF8 ? 3 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xC2 && c < 0xE0 ? 1 : 0;
    if (!k || p + (size_t)k >= len) { *n = 1; return c; }
    uint32_t cp = c & (0x3Fu >> k);
    for (int i = 1; i <= k; i++) {
        unsigned b = at(t, p + (size_t)i);
        if ((b & 0xC0) != 0x80) { *n = 1; return c; }
        cp = cp << 6 | (b & 0x3F);
    }
    *n = (size_t)k + 1;
    return cp;
}

static size_t prev_char(const struct textedit *t, size_t pos)
{
    if (!pos) return 0;
    size_t len = te_len(t), q = pos - 1;
    int back = 0;
    while (q > 0 && back < 3 && (at(t, q) & 0xC0) == 0x80) { q--; back++; }
    size_t n;
    dec(t, q, len, &n);
    return q + n == pos ? q : pos - 1;
}

static size_t next_char(const struct textedit *t, size_t pos)
{
    size_t len = te_len(t), n;
    if (pos >= len) return len;
    dec(t, pos, len, &n);
    return pos + n;
}

static int encode(uint32_t cp, char *o)
{
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | cp >> 6); o[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) { o[0] = (char)(0xE0 | cp >> 12); o[1] = (char)(0x80 | (cp >> 6 & 0x3F)); o[2] = (char)(0x80 | (cp & 0x3F)); return 3; }
    o[0] = (char)(0xF0 | cp >> 18); o[1] = (char)(0x80 | (cp >> 12 & 0x3F));
    o[2] = (char)(0x80 | (cp >> 6 & 0x3F)); o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* ------------------------------------------------------------------ line index */
static int ensure_lines(struct textedit *t)
{
    if (t->lines_ok) return 0;
    size_t len = te_len(t);
    int n = 0;
    if (!t->lines) {
        t->lines = mem(t, NULL, 64 * sizeof(uint32_t));
        if (!t->lines) { t->nlines = 1; return -NTOS_ENOMEM; }
        t->lines_cap = 64;
    }
    t->lines[n++] = 0;
    for (size_t i = 0; i < len; i++) {
        if (at(t, i) != '\n') continue;
        if (n == t->lines_cap) {
            uint32_t *nl = mem(t, t->lines, (size_t)t->lines_cap * 2 * sizeof(uint32_t));
            if (!nl) break;
            t->lines = nl; t->lines_cap *= 2;
        }
        t->lines[n++] = (uint32_t)(i + 1);
    }
    t->nlines = n;
    t->lines_ok = 1;
    return 0;
}

static size_t line_start(const struct textedit *t, int i) { return t->lines[i]; }
static size_t line_end(const struct textedit *t, int i)
{
    return i + 1 < t->nlines ? (size_t)t->lines[i + 1] - 1 : te_len(t);
}

static int line_of(const struct textedit *t, size_t pos)
{
    int lo = 0, hi = t->nlines - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (t->lines[mid] <= pos) lo = mid; else hi = mid - 1;
    }
    return lo;
}

int te_line_count(struct textedit *t) { ensure_lines(t); return t->nlines; }

/* ------------------------------------------------------------------ metrics / layout */
struct lay { int gutter, x, w, y, h, rows, rowh; struct ntos_rect sb; int has_sb; };

static int adv8(const struct textedit *t, uint32_t cp, int x8)
{
    if (cp == '\t') return t->tab8 - (x8 % t->tab8);
    if (cp == '\r') return 0;
    if (cp < 0x20) cp = ' ';
    return ntos_font_adv8(t->font, cp);
}

static int digits(int n) { int d = 1; while (n >= 10) { n /= 10; d++; } return d; }

static struct lay layout(struct textedit *t)
{
    struct lay l;
    memset(&l, 0, sizeof l);
    ensure_lines(t);
    l.rowh = ntos_font_line(t->font);
    const int pad = 6;
    if (t->flags & TE_SINGLE) {
        l.x = t->view.x + pad; l.w = t->view.w - 2 * pad;
        l.y = t->view.y + (t->view.h - l.rowh) / 2; l.h = l.rowh; l.rows = 1;
        return l;
    }
    if (t->flags & TE_LINENUM)
        l.gutter = digits(t->nlines) * (ntos_font_adv8(t->font, '0') / 8 + 1) + 20;
    l.has_sb = 1;
    l.sb = ntos_rect_make(t->view.x + t->view.w - NTOS_SCROLL_W - 3, t->view.y + 3, NTOS_SCROLL_W, t->view.h - 6);
    l.x = t->view.x + l.gutter + pad;
    l.w = t->view.w - l.gutter - pad - NTOS_SCROLL_W - 8;
    if (l.w < 8) l.w = 8;
    l.y = t->view.y + 4; l.h = t->view.h - 8;
    l.rows = l.h / l.rowh;
    if (l.rows < 1) l.rows = 1;
    return l;
}

/* End of the visual line that starts at pos within the logical line ending at le. */
static size_t seg_end(const struct textedit *t, size_t pos, size_t le, int width_px)
{
    if (!(t->flags & TE_WRAP) || (t->flags & TE_SINGLE)) return le;
    size_t len = te_len(t);
    int x8 = 0, maxx8 = width_px * 8;
    size_t p = pos, last_break = 0;
    while (p < le) {
        size_t n;
        uint32_t cp = dec(t, p, len, &n);
        int a = adv8(t, cp, x8);
        if (x8 + a > maxx8 && p > pos) return last_break > pos ? last_break : p;
        x8 += a; p += n;
        if (cp == ' ' || cp == '\t') last_break = p;
    }
    return le;
}

static int x8_at(const struct textedit *t, size_t ss, size_t pos)
{
    size_t len = te_len(t), p = ss;
    int x8 = 0;
    while (p < pos) {
        size_t n;
        uint32_t cp = dec(t, p, len, &n);
        x8 += adv8(t, cp, x8);
        p += n;
    }
    return x8;
}

/* offset in [ss,se] nearest to x8; for a non-final wrapped segment never returns se */
static size_t offset_at_x(const struct textedit *t, size_t ss, size_t se, int final, int target8)
{
    size_t len = te_len(t), p = ss;
    int x8 = 0;
    while (p < se) {
        size_t n;
        uint32_t cp = dec(t, p, len, &n);
        int a = adv8(t, cp, x8);
        if (target8 < x8 + a / 2) return p;
        x8 += a; p += n;
    }
    if (!final && se > ss) return prev_char(t, se);
    return se;
}

struct seg { int line; int sub; size_t ss, se, le; };

static void seg_by_index(struct textedit *t, int wrap_w, int line, int sub, struct seg *s)
{
    size_t ls = line_start(t, line), le = line_end(t, line), a = ls, e = seg_end(t, a, le, wrap_w);
    for (int k = 0; k < sub && e < le; k++) { a = e; e = seg_end(t, a, le, wrap_w); }
    s->line = line; s->sub = sub; s->ss = a; s->se = e; s->le = le;
}

static int sub_count(struct textedit *t, int wrap_w, int line)
{
    if (!(t->flags & TE_WRAP) || (t->flags & TE_SINGLE)) return 1;
    size_t le = line_end(t, line), a = line_start(t, line);
    int n = 1;
    for (;;) {
        size_t e = seg_end(t, a, le, wrap_w);
        if (e >= le) return n;
        a = e; n++;
    }
}

static void locate(struct textedit *t, int wrap_w, size_t pos, struct seg *s)
{
    int line = line_of(t, pos);
    size_t le = line_end(t, line), a = line_start(t, line);
    int k = 0;
    size_t e = seg_end(t, a, le, wrap_w);
    while (pos >= e && e < le) { a = e; e = seg_end(t, a, le, wrap_w); k++; }
    s->line = line; s->sub = k; s->ss = a; s->se = e; s->le = le;
}

static int vis_next(struct textedit *t, int wrap_w, int *line, int *sub)
{
    if (*sub + 1 < sub_count(t, wrap_w, *line)) { (*sub)++; return 1; }
    if (*line + 1 < t->nlines) { (*line)++; *sub = 0; return 1; }
    return 0;
}

static int vis_prev(struct textedit *t, int wrap_w, int *line, int *sub)
{
    if (*sub > 0) { (*sub)--; return 1; }
    if (*line > 0) { (*line)--; *sub = sub_count(t, wrap_w, *line) - 1; return 1; }
    return 0;
}

/* ------------------------------------------------------------------ init / flags */
static void pick_font(struct textedit *t)
{
    t->font = ntos_font_get((t->flags & TE_MONO) ? NTOS_FONT_CODE : NTOS_FONT_BODY);
    t->tab8 = 4 * ntos_font_adv8(t->font, ' ');
    if (t->tab8 < 8) t->tab8 = 8;
}

void te_init(struct textedit *t, te_realloc_fn mrealloc, void *mctx, const struct app_clip *clip, uint32_t flags)
{
    memset(t, 0, sizeof *t);
    t->mrealloc = mrealloc; t->mctx = mctx; t->clip = clip; t->flags = flags;
    t->goal_x = -1; t->nlines = 1; t->clean_n = 0; t->no_merge = 1;
    pick_font(t);
}

static void free_edit(struct textedit *t, struct te_edit *e)
{
    if (e->del) mem(t, e->del, 0);
    if (e->ins) mem(t, e->ins, 0);
    t->undo_bytes -= e->dlen + e->ilen;
    e->del = e->ins = NULL;
}

static void undo_clear(struct textedit *t)
{
    for (int i = 0; i < t->redo_top; i++) free_edit(t, &t->undo[i]);
    t->nundo = t->redo_top = 0; t->clean_n = 0; t->no_merge = 1; t->group_open = 0;
}

void te_free(struct textedit *t)
{
    undo_clear(t);
    if (t->undo) mem(t, t->undo, 0);
    if (t->lines) mem(t, t->lines, 0);
    if (t->buf) mem(t, t->buf, 0);
    memset(t, 0, sizeof *t);
}

void te_set_flags(struct textedit *t, uint32_t flags)
{
    t->flags = flags;
    pick_font(t);
    t->top_sub = 0; t->scroll_x = 0;
}

int te_set_text(struct textedit *t, const char *s, size_t n)
{
    undo_clear(t);
    if (raw_replace(t, 0, te_len(t), s, n)) return -NTOS_ENOMEM;
    t->caret = t->anchor = 0;
    t->top_line = t->top_sub = t->scroll_x = 0; t->goal_x = -1;
    return 0;
}

/* ------------------------------------------------------------------ undoable edits */
static int push_edit(struct textedit *t, struct te_edit *rec, int kind)
{
    /* drop redo history */
    if (t->redo_top > t->nundo) {
        for (int i = t->nundo; i < t->redo_top; i++) free_edit(t, &t->undo[i]);
        t->redo_top = t->nundo;
        if (t->clean_n > t->nundo) t->clean_n = -1;
    }
    struct te_edit *top = t->nundo ? &t->undo[t->nundo - 1] : NULL;
    if (top && !t->no_merge && top->grp == rec->grp && t->nundo != t->clean_n) {
        if (kind == K_INS && !top->dlen && top->ilen && !rec->dlen && top->pos + top->ilen == rec->pos &&
            top->ilen < 200 && !(top->ins[top->ilen - 1] == ' ' && rec->ins[0] != ' ')) {
            char *ni = mem(t, top->ins, top->ilen + rec->ilen);
            if (ni) {
                memcpy(ni + top->ilen, rec->ins, rec->ilen);
                top->ins = ni; top->ilen += rec->ilen; top->ca = rec->ca;
                t->undo_bytes += rec->ilen;
                mem(t, rec->ins, 0);
                return 0;
            }
        } else if (kind == K_DEL_BACK && !top->ilen && top->dlen && !rec->ilen && rec->pos + rec->dlen == top->pos) {
            char *nd = mem(t, NULL, top->dlen + rec->dlen);
            if (nd) {
                memcpy(nd, rec->del, rec->dlen); memcpy(nd + rec->dlen, top->del, top->dlen);
                mem(t, top->del, 0); mem(t, rec->del, 0);
                top->del = nd; top->dlen += rec->dlen; top->pos = rec->pos; top->ca = rec->ca;
                t->undo_bytes += rec->dlen;
                return 0;
            }
        } else if (kind == K_DEL_FWD && !top->ilen && top->dlen && !rec->ilen && rec->pos == top->pos) {
            char *nd = mem(t, top->del, top->dlen + rec->dlen);
            if (nd) {
                memcpy(nd + top->dlen, rec->del, rec->dlen);
                top->del = nd; top->dlen += rec->dlen; top->ca = rec->ca;
                t->undo_bytes += rec->dlen;
                mem(t, rec->del, 0);
                return 0;
            }
        }
    }
    /* cap history */
    while (t->nundo > 0 && (t->nundo >= UNDO_MAX_RECORDS || t->undo_bytes > UNDO_MAX_BYTES)) {
        free_edit(t, &t->undo[0]);
        memmove(&t->undo[0], &t->undo[1], (size_t)(t->nundo - 1) * sizeof(struct te_edit));
        t->nundo--; t->redo_top--;
        t->clean_n = t->clean_n > 0 ? t->clean_n - 1 : -1;
    }
    if (t->nundo == t->undo_cap) {
        int nc = t->undo_cap ? t->undo_cap * 2 : 64;
        struct te_edit *nu = mem(t, t->undo, (size_t)nc * sizeof(struct te_edit));
        if (!nu) return -NTOS_ENOMEM;
        t->undo = nu; t->undo_cap = nc;
    }
    t->undo[t->nundo++] = *rec;
    t->redo_top = t->nundo;
    t->undo_bytes += rec->dlen + rec->ilen;
    t->no_merge = 0;
    return 1;
}

static int edit(struct textedit *t, size_t from, size_t to, const char *s, size_t n, int kind)
{
    size_t len = te_len(t);
    if (to > len) to = len;
    if (from > to) from = to;
    size_t dlen = to - from;
    if (!dlen && !n) return 0;
    struct te_edit rec;
    memset(&rec, 0, sizeof rec);
    rec.pos = from; rec.dlen = dlen; rec.ilen = n; rec.cb = t->caret; rec.ab = t->anchor; rec.grp = t->group_open;
    if (dlen) {
        rec.del = mem(t, NULL, dlen);
        if (!rec.del) return -NTOS_ENOMEM;
        te_copy(t, from, to, rec.del);
    }
    if (n) {
        rec.ins = mem(t, NULL, n);
        if (!rec.ins) { if (rec.del) mem(t, rec.del, 0); return -NTOS_ENOMEM; }
        memcpy(rec.ins, s, n);
    }
    if (raw_replace(t, from, dlen, s, n)) {
        if (rec.del) mem(t, rec.del, 0);
        if (rec.ins) mem(t, rec.ins, 0);
        return -NTOS_ENOMEM;
    }
    t->caret = t->anchor = from + n;
    rec.ca = t->caret;
    t->goal_x = -1;
    int r = push_edit(t, &rec, kind);
    if (r == 0) { /* merged: record strings were consumed by push_edit, nothing to free */ }
    else if (r < 0) { if (rec.del) mem(t, rec.del, 0); if (rec.ins) mem(t, rec.ins, 0); }
    return 0;
}

int te_replace_range(struct textedit *t, size_t from, size_t to, const char *s, size_t n)
{
    if (t->flags & TE_READONLY) return -NTOS_EPERM;
    return edit(t, from, to, s, n, K_OTHER);
}

void te_selection(const struct textedit *t, size_t *from, size_t *to)
{
    *from = t->caret < t->anchor ? t->caret : t->anchor;
    *to = t->caret < t->anchor ? t->anchor : t->caret;
}

int te_has_selection(const struct textedit *t) { return t->caret != t->anchor; }

int te_insert(struct textedit *t, const char *s, size_t n)
{
    if (t->flags & TE_READONLY) return -NTOS_EPERM;
    size_t a, b;
    te_selection(t, &a, &b);
    int kind = (a == b && n && n <= 4 && s[0] != '\n') ? K_INS : K_OTHER;
    return edit(t, a, b, s, n, kind);
}

int te_delete_selection(struct textedit *t)
{
    if (t->flags & TE_READONLY) return -NTOS_EPERM;
    size_t a, b;
    te_selection(t, &a, &b);
    return edit(t, a, b, NULL, 0, K_OTHER);
}

void te_group_begin(struct textedit *t) { t->group_open = ++t->group_seq; t->no_merge = 1; }
void te_group_end(struct textedit *t) { t->group_open = 0; t->no_merge = 1; }

int te_can_undo(const struct textedit *t) { return t->nundo > 0; }
int te_can_redo(const struct textedit *t) { return t->redo_top > t->nundo; }
int te_dirty(const struct textedit *t) { return t->clean_n != t->nundo; }
void te_mark_clean(struct textedit *t) { t->clean_n = t->nundo; t->no_merge = 1; }

int te_undo(struct textedit *t)
{
    if (!t->nundo) return 0;
    uint32_t g = t->undo[t->nundo - 1].grp;
    do {
        struct te_edit *e = &t->undo[--t->nundo];
        raw_replace(t, e->pos, e->ilen, e->del, e->dlen);
        t->caret = e->cb; t->anchor = e->ab;
    } while (g && t->nundo > 0 && t->undo[t->nundo - 1].grp == g);
    t->no_merge = 1; t->goal_x = -1;
    return 1;
}

int te_redo(struct textedit *t)
{
    if (t->redo_top <= t->nundo) return 0;
    uint32_t g = t->undo[t->nundo].grp;
    do {
        struct te_edit *e = &t->undo[t->nundo++];
        raw_replace(t, e->pos, e->dlen, e->ins, e->ilen);
        t->caret = t->anchor = e->ca;
    } while (g && t->nundo < t->redo_top && t->undo[t->nundo].grp == g);
    t->no_merge = 1; t->goal_x = -1;
    return 1;
}

/* ------------------------------------------------------------------ selection / caret */
void te_select(struct textedit *t, size_t anchor, size_t caret)
{
    size_t len = te_len(t);
    t->anchor = anchor > len ? len : anchor;
    t->caret = caret > len ? len : caret;
    t->goal_x = -1;
}

void te_select_all(struct textedit *t) { te_select(t, 0, te_len(t)); }

void te_set_caret(struct textedit *t, size_t pos, int extend)
{
    size_t len = te_len(t);
    t->caret = pos > len ? len : pos;
    if (!extend) t->anchor = t->caret;
    t->goal_x = -1;
}

void te_copy_sel(struct textedit *t)
{
    size_t a, b;
    te_selection(t, &a, &b);
    if (a == b || !t->clip) return;
    char *tmp = mem(t, NULL, b - a);
    if (!tmp) return;
    te_copy(t, a, b, tmp);
    t->clip->set(t->clip->ctx, tmp, b - a);
    mem(t, tmp, 0);
}

void te_cut(struct textedit *t)
{
    if (t->flags & TE_READONLY) { te_copy_sel(t); return; }
    te_copy_sel(t);
    te_delete_selection(t);
}

void te_paste(struct textedit *t)
{
    if (!t->clip || (t->flags & TE_READONLY)) return;
    size_t n = t->clip->get(t->clip->ctx, NULL, 0);
    if (!n) return;
    char *tmp = mem(t, NULL, n + 1);
    if (!tmp) return;
    t->clip->get(t->clip->ctx, tmp, n);
    if (t->flags & TE_SINGLE)
        for (size_t i = 0; i < n; i++) if (tmp[i] == '\n' || tmp[i] == '\r') tmp[i] = ' ';
    te_insert(t, tmp, n);
    mem(t, tmp, 0);
}

static int cls(uint32_t cp)
{
    if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r') return 0;
    if ((cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || cp == '_' || cp >= 0x80) return 1;
    return 2;
}

static uint32_t cp_at(const struct textedit *t, size_t p)
{
    size_t n;
    return dec(t, p, te_len(t), &n);
}

static size_t word_left(const struct textedit *t, size_t p)
{
    while (p > 0 && cls(cp_at(t, prev_char(t, p))) == 0) p = prev_char(t, p);
    if (p > 0) {
        int c = cls(cp_at(t, prev_char(t, p)));
        while (p > 0 && cls(cp_at(t, prev_char(t, p))) == c) p = prev_char(t, p);
    }
    return p;
}

static size_t word_right(const struct textedit *t, size_t p)
{
    size_t len = te_len(t);
    if (p < len) {
        int c = cls(cp_at(t, p));
        if (c) while (p < len && cls(cp_at(t, p)) == c) p = next_char(t, p);
    }
    while (p < len && cls(cp_at(t, p)) == 0 && cp_at(t, p) != '\n') p = next_char(t, p);
    return p;
}

void te_caret_line_col(struct textedit *t, int *line, int *col)
{
    ensure_lines(t);
    int li = line_of(t, t->caret);
    size_t len = te_len(t), p = line_start(t, li);
    int c = 1;
    while (p < t->caret) { size_t n; dec(t, p, len, &n); p += n; c++; }
    if (line) *line = li + 1;
    if (col) *col = c;
}

/* ------------------------------------------------------------------ scrolling */
static void clamp_scroll(struct textedit *t)
{
    if (t->top_line >= t->nlines) { t->top_line = t->nlines - 1; t->top_sub = 0; }
    if (t->top_line < 0) t->top_line = 0;
    if (!(t->flags & TE_WRAP) || t->top_sub < 0) t->top_sub = 0;
    if (t->scroll_x < 0) t->scroll_x = 0;
}

static void scroll_rows(struct textedit *t, struct lay *l, int n)
{
    if (t->flags & TE_SINGLE) return;
    int ln = t->top_line, sb = t->top_sub;
    for (; n > 0; n--) if (!vis_next(t, l->w, &ln, &sb)) break;
    for (; n < 0; n++) if (!vis_prev(t, l->w, &ln, &sb)) break;
    t->top_line = ln; t->top_sub = sb;
}

void te_scroll_to_caret(struct textedit *t)
{
    struct lay l = layout(t);
    struct seg s;
    locate(t, l.w, t->caret, &s);
    clamp_scroll(t);
    if (!(t->flags & TE_SINGLE)) {
        if (s.line < t->top_line || (s.line == t->top_line && s.sub < t->top_sub)) {
            t->top_line = s.line; t->top_sub = s.sub;
        } else {
            int ln = t->top_line, sb = t->top_sub, d = 0;
            while (!(ln == s.line && sb == s.sub) && d < l.rows) {
                if (!vis_next(t, l.w, &ln, &sb)) break;
                d++;
            }
            if (d >= l.rows) {                      /* below the view: put the caret on the last row */
                ln = s.line; sb = s.sub;
                for (int k = 0; k < l.rows - 1; k++) if (!vis_prev(t, l.w, &ln, &sb)) break;
                t->top_line = ln; t->top_sub = sb;
            }
        }
    }
    if (!(t->flags & TE_WRAP)) {
        int x = x8_at(t, s.ss, t->caret) / 8;
        if (x < t->scroll_x) t->scroll_x = x > 24 ? x - 24 : 0;
        else if (x > t->scroll_x + l.w - 8) t->scroll_x = x - l.w + 40;
    } else t->scroll_x = 0;
    clamp_scroll(t);
}

void te_set_view(struct textedit *t, const struct ntos_rect *r) { t->view = *r; }

int te_goto_line(struct textedit *t, int line1)
{
    ensure_lines(t);
    if (line1 < 1) line1 = 1;
    if (line1 > t->nlines) line1 = t->nlines;
    t->caret = t->anchor = line_start(t, line1 - 1);
    t->goal_x = -1;
    struct lay l = layout(t);
    t->top_line = line1 - 1 > l.rows / 3 ? line1 - 1 - l.rows / 3 : 0; t->top_sub = 0;   /* roughly a third down */
    te_scroll_to_caret(t);
    return line1;
}

/* ------------------------------------------------------------------ search */
static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

int te_find(struct textedit *t, const char *needle, size_t n, unsigned flags, size_t from, size_t *at_out)
{
    size_t len;
    const char *b = te_flatten(t, &len);
    if (!b || !n || n > len) return 0;
    int cs = (flags & TE_FIND_CASE) != 0;
    if (!(flags & TE_FIND_BACK)) {
        for (size_t i = from; i + n <= len; i++) {
            size_t k = 0;
            while (k < n && (cs ? b[i + k] == needle[k] : lower((unsigned char)b[i + k]) == lower((unsigned char)needle[k]))) k++;
            if (k == n) { *at_out = i; return 1; }
        }
    } else {
        size_t end = from > len ? len : from;
        if (end < n) return 0;
        for (size_t i = end - n + 1; i-- > 0;) {
            size_t k = 0;
            while (k < n && (cs ? b[i + k] == needle[k] : lower((unsigned char)b[i + k]) == lower((unsigned char)needle[k]))) k++;
            if (k == n) { *at_out = i; return 1; }
        }
    }
    return 0;
}

int te_replace_all(struct textedit *t, const char *needle, size_t n, const char *repl, size_t rn, unsigned flags)
{
    if (!n || (t->flags & TE_READONLY)) return 0;
    /* collect matches back to front so earlier offsets stay valid */
    int count = 0;
    size_t from = te_len(t), at_;
    te_group_begin(t);
    size_t oc = t->caret, oa = t->anchor;
    while (te_find(t, needle, n, flags | TE_FIND_BACK, from, &at_)) {
        edit(t, at_, at_ + n, repl, rn, K_OTHER);
        count++;
        from = at_;
        if (from == 0) break;
    }
    te_group_end(t);
    if (!count) { t->caret = oc; t->anchor = oa; }
    return count;
}

/* ------------------------------------------------------------------ vertical movement */
static void move_v(struct textedit *t, struct lay *l, int rows, int extend)
{
    struct seg s;
    locate(t, l->w, t->caret, &s);
    if (t->goal_x < 0) t->goal_x = x8_at(t, s.ss, t->caret);
    int ln = s.line, sb = s.sub, moved = 0;
    int n = rows;
    for (; n > 0; n--) { if (!vis_next(t, l->w, &ln, &sb)) break; moved++; }
    for (; n < 0; n++) { if (!vis_prev(t, l->w, &ln, &sb)) break; moved++; }
    int goal = t->goal_x;
    if (!moved) {
        t->caret = rows < 0 ? 0 : te_len(t);
    } else {
        struct seg d;
        seg_by_index(t, l->w, ln, sb, &d);
        t->caret = offset_at_x(t, d.ss, d.se, d.se >= d.le, goal);
    }
    if (!extend) t->anchor = t->caret;
    t->goal_x = goal;
    scroll_rows(t, l, 0);
}

/* ------------------------------------------------------------------ input */
static size_t pos_at(struct textedit *t, struct lay *l, int mx, int my)
{
    if (t->flags & TE_SINGLE) {
        ensure_lines(t);
        return offset_at_x(t, 0, te_len(t), 1, (mx - l->x + t->scroll_x) * 8);
    }
    int r = (my - l->y) / l->rowh;
    if (my < l->y) r = -1;
    int ln = t->top_line, sb = t->top_sub;
    if (r < 0) { for (int i = 0; i > r; i--) if (!vis_prev(t, l->w, &ln, &sb)) break; }
    else for (int i = 0; i < r; i++) if (!vis_next(t, l->w, &ln, &sb)) return te_len(t);
    struct seg s;
    seg_by_index(t, l->w, ln, sb, &s);
    return offset_at_x(t, s.ss, s.se, s.se >= s.le, (mx - l->x + t->scroll_x) * 8);
}

static void sb_to(struct textedit *t, struct lay *l, int my)
{
    int h = l->sb.h > 0 ? l->sb.h : 1;
    int line = (int)((int64_t)(my - l->sb.y - t->sb_grab) * t->nlines / h);
    if (line < 0) line = 0;
    if (line >= t->nlines) line = t->nlines - 1;
    t->top_line = line; t->top_sub = 0;
}

static int handle_key(struct textedit *t, struct lay *l, const struct ntos_event *e)
{
    int shift = e->mods & NTOS_MOD_SHIFT, ctrl = e->mods & NTOS_MOD_CTRL, alt = e->mods & NTOS_MOD_ALT;
    int single = (t->flags & TE_SINGLE) != 0, ro = (t->flags & TE_READONLY) != 0;
    size_t len = te_len(t), a, b;
    te_selection(t, &a, &b);
    struct seg s;
    switch (e->key) {
    case 0x50:  /* left */
        if (!shift && a != b && !ctrl) t->caret = t->anchor = a;
        else te_set_caret(t, ctrl ? word_left(t, t->caret) : prev_char(t, t->caret), shift);
        t->goal_x = -1; return 1;
    case 0x4F:  /* right */
        if (!shift && a != b && !ctrl) t->caret = t->anchor = b;
        else te_set_caret(t, ctrl ? word_right(t, t->caret) : next_char(t, t->caret), shift);
        t->goal_x = -1; return 1;
    case 0x52: case 0x51:
        if (single) return 0;
        if (ctrl && !shift) { scroll_rows(t, l, e->key == 0x52 ? -1 : 1); return 1; }
        move_v(t, l, e->key == 0x52 ? -1 : 1, shift); return 1;
    case 0x4B: case 0x4E:  /* page up / down */
        if (single) return 0;
        scroll_rows(t, l, e->key == 0x4B ? -(l->rows - 1) : l->rows - 1);
        move_v(t, l, e->key == 0x4B ? -(l->rows - 1) : l->rows - 1, shift); return 1;
    case 0x4A:  /* home */
        if (ctrl) te_set_caret(t, 0, shift);
        else { locate(t, l->w, t->caret, &s); te_set_caret(t, s.ss, shift); }
        return 1;
    case 0x4D:  /* end */
        if (ctrl) te_set_caret(t, len, shift);
        else { locate(t, l->w, t->caret, &s); te_set_caret(t, s.se >= s.le ? s.se : prev_char(t, s.se), shift); }
        return 1;
    case 0x2A:  /* backspace */
        if (ro) return 1;
        if (a != b) edit(t, a, b, NULL, 0, K_OTHER);
        else if (ctrl) { size_t w = word_left(t, t->caret); edit(t, w, t->caret, NULL, 0, K_OTHER); }
        else if (t->caret > 0) { size_t p = prev_char(t, t->caret); edit(t, p, t->caret, NULL, 0, K_DEL_BACK); }
        return 1;
    case 0x4C:  /* delete */
        if (ro) return 1;
        if (a != b) edit(t, a, b, NULL, 0, K_OTHER);
        else if (ctrl) { size_t w = word_right(t, t->caret); edit(t, t->caret, w, NULL, 0, K_OTHER); }
        else if (t->caret < len) edit(t, t->caret, next_char(t, t->caret), NULL, 0, K_DEL_FWD);
        return 1;
    case 0x28: case 0x58:  /* enter */
        if (single) return 1;           /* reported as TE_ENTER by the caller */
        if (!ro) te_insert(t, "\n", 1);
        return 1;
    case 0x2B:  /* tab */
        if (single || shift) return 0;
        if (!ro) te_insert(t, "\t", 1);
        return 1;
    default: break;
    }
    if (ctrl && !alt) {
        switch (e->key) {
        case 0x04: te_select_all(t); return 1;                  /* A */
        case 0x06: te_copy_sel(t); return 1;                    /* C */
        case 0x1B: te_cut(t); return 1;                         /* X */
        case 0x19: te_paste(t); return 1;                       /* V */
        case 0x1D: if (shift) te_redo(t); else te_undo(t); return 1;   /* Z */
        case 0x1C: te_redo(t); return 1;                        /* Y */
        default: break;
        }
    }
    return 0;
}

int te_event(struct textedit *t, const struct ntos_event *e, uint64_t now_ms)
{
    struct lay l = layout(t);
    size_t oc = t->caret, oa = t->anchor;
    int otl = t->top_line, ots = t->top_sub, osx = t->scroll_x;
    unsigned over = t->version;
    int res = 0;

    if (e->type == NTOS_EV_KEY_DOWN) {
        int ctrl_alt = e->mods & (NTOS_MOD_CTRL | NTOS_MOD_ALT);
        if (e->key) {
            if (handle_key(t, &l, e)) {
                res |= TE_HANDLED;
                if ((t->flags & TE_SINGLE) && (e->key == 0x28 || e->key == 0x58)) res |= TE_ENTER;
            } else if (e->key == 0x29) res |= TE_ESCAPE;
        }
        if (e->codepoint >= 0x20 && e->codepoint != 0x7F && !ctrl_alt) {
            char tmp[4];
            int n = encode(e->codepoint, tmp);
            if (!(t->flags & TE_READONLY)) te_insert(t, tmp, (size_t)n);
            res |= TE_HANDLED;
        }
        if (res & TE_HANDLED) te_scroll_to_caret(t);
    } else if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        if (ntos_rect_contains(&t->view, e->x, e->y)) {
            res |= TE_HANDLED;
            if (l.has_sb && e->x >= l.sb.x - 3) {
                t->sb_drag = 1; t->sb_grab = 0;
                sb_to(t, &l, e->y);
            } else {
                size_t p = pos_at(t, &l, e->x, e->y);
                int dx = e->x - t->last_cx, dy = e->y - t->last_cy;
                int again = now_ms - t->last_click_ms < 450 && dx * dx + dy * dy <= 16;
                t->click_count = again ? t->click_count % 3 + 1 : 1;
                t->last_click_ms = now_ms; t->last_cx = e->x; t->last_cy = e->y;
                if (t->click_count == 1) {
                    te_set_caret(t, p, (e->mods & NTOS_MOD_SHIFT) != 0);
                    t->drag = 1;
                } else if (t->click_count == 2) {
                    size_t len = te_len(t), a = p, b = p;
                    int c = p < len ? cls(cp_at(t, p)) : 0;
                    while (a > 0 && cls(cp_at(t, prev_char(t, a))) == c && cp_at(t, prev_char(t, a)) != '\n') a = prev_char(t, a);
                    while (b < len && cls(cp_at(t, b)) == c && cp_at(t, b) != '\n') b = next_char(t, b);
                    te_select(t, a, b);
                    t->drag = 2;
                } else {
                    int li = line_of(t, p);
                    size_t b = line_end(t, li);
                    te_select(t, line_start(t, li), b < te_len(t) ? b + 1 : b);
                    t->drag = 3;
                }
            }
        }
    } else if (e->type == NTOS_EV_MOUSE_MOVE) {
        t->hover_sb = l.has_sb && ntos_rect_contains(&t->view, e->x, e->y) && e->x >= l.sb.x - 3;
        if (t->sb_drag) { sb_to(t, &l, e->y); res |= TE_HANDLED; }
        else if (t->drag) {
            size_t p = pos_at(t, &l, e->x, e->y);
            if (!(t->flags & TE_SINGLE)) {                     /* autoscroll outside the text area */
                if (e->y < l.y) scroll_rows(t, &l, -1);
                else if (e->y > l.y + l.h) scroll_rows(t, &l, 1);
            }
            if (t->drag == 1) { t->caret = p; t->goal_x = -1; }
            else {                                             /* word / line granularity */
                size_t len = te_len(t), a = p, b = p;
                if (t->drag == 2) {
                    int c = p < len ? cls(cp_at(t, p)) : 0;
                    while (a > 0 && cls(cp_at(t, prev_char(t, a))) == c && cp_at(t, prev_char(t, a)) != '\n') a = prev_char(t, a);
                    while (b < len && cls(cp_at(t, b)) == c && cp_at(t, b) != '\n') b = next_char(t, b);
                } else {
                    int li = line_of(t, p);
                    a = line_start(t, li); b = line_end(t, li); if (b < len) b++;
                }
                size_t fa = t->anchor < t->caret ? t->anchor : t->caret, fb = t->anchor < t->caret ? t->caret : t->anchor;
                /* keep the originally selected unit, extend towards the pointer */
                if (a < fa) { t->anchor = fb; t->caret = a; } else { t->anchor = fa; t->caret = b > fb ? b : fb; }
            }
            res |= TE_HANDLED;
            te_scroll_to_caret(t);
        }
    } else if (e->type == NTOS_EV_MOUSE_UP) {
        if (t->drag || t->sb_drag) res |= TE_HANDLED;
        t->drag = 0; t->sb_drag = 0;
    } else if (e->type == NTOS_EV_MOUSE_WHEEL) {
        if (ntos_rect_contains(&t->view, e->x, e->y) && !(t->flags & TE_SINGLE)) {
            scroll_rows(t, &l, -e->wheel * 3);
            res |= TE_HANDLED;
        }
    }
    clamp_scroll(t);
    if (t->version != over) res |= TE_CHANGED;
    if (oc != t->caret || oa != t->anchor || otl != t->top_line || ots != t->top_sub || osx != t->scroll_x) res |= TE_MOVED;
    return res;
}

/* ------------------------------------------------------------------ painting */
static void draw_row(struct textedit *t, struct ntos_gc *gc, const struct ntos_theme *th, struct lay *l,
                     int y, const struct seg *s, size_t sa, size_t sb, int focused, int caret_on)
{
    int x0 = l->x - t->scroll_x;
    int last = s->se >= s->le;
    if (sb > sa) {
        size_t a = sa > s->ss ? sa : s->ss, b = sb < s->se ? sb : s->se;
        ntos_color sel = focused ? th->accent_soft : th->surface_alt;
        if (a < b) {
            int xa = x0 + x8_at(t, s->ss, a) / 8, xb = x0 + x8_at(t, s->ss, b) / 8;
            struct ntos_rect r = ntos_rect_make(xa, y, xb - xa, l->rowh);
            ntos_fill_rect(gc, &r, sel);
        }
        if (last && sa <= s->le && sb > s->le) {                     /* the newline itself is selected */
            struct ntos_rect r = ntos_rect_make(x0 + x8_at(t, s->ss, s->le) / 8, y, ntos_font_adv8(t->font, ' ') / 8, l->rowh);
            ntos_fill_rect(gc, &r, sel);
        }
    }
    size_t len = te_len(t), p = s->ss;
    int x8 = 0, right = gc->clip.x + gc->clip.w;
    int ty = y + 1;
    while (p < s->se) {
        size_t n;
        uint32_t cp = dec(t, p, len, &n);
        int a = adv8(t, cp, x8);
        int px = x0 + ((x8 + 4) >> 3);
        if (px >= right) break;
        if (cp > 0x20 && px + (a >> 3) + 2 >= gc->clip.x) {
            char tmp[4];
            int k = encode(cp, tmp);
            ntos_font_draw(gc, t->font, px, ty, tmp, k, th->text);
        }
        x8 += a; p += n;
    }
    if (focused && caret_on && t->caret >= s->ss && (t->caret < s->se || (s->se >= s->le && t->caret <= s->se))) {
        int cx = x0 + x8_at(t, s->ss, t->caret) / 8;
        struct ntos_rect c = ntos_rect_make(cx, y + 1, 2, l->rowh - 2);
        ntos_fill_rect(gc, &c, th->text);
    }
}

void te_paint(struct textedit *t, struct ntos_gc *gc, const struct ntos_theme *th, int focused, int caret_on)
{
    struct lay l = layout(t);
    struct ntos_rect v = t->view;
    int single = (t->flags & TE_SINGLE) != 0;
    if (single) {
        ntos_round_rect(gc, &v, NTOS_CTRL_RADIUS, th->surface, focused ? th->accent : th->border);
    } else {
        ntos_fill_rect(gc, &v, th->surface);
    }
    struct ntos_rect inner = single ? ntos_rect_inset(v, 2) : v;
    struct ntos_rect old = ntos_gc_push_clip(gc, &inner);
    if (l.gutter) {
        struct ntos_rect g = ntos_rect_make(v.x, v.y, l.gutter, v.h);
        ntos_fill_rect(gc, &g, th->bg);
        ntos_vline(gc, v.x + l.gutter - 1, v.y, v.h, th->border);
    }
    size_t sa, sb;
    te_selection(t, &sa, &sb);
    struct ntos_rect txt = ntos_rect_make(l.x - 2, l.y, l.w + 4, l.h);
    if (single) txt = ntos_rect_make(l.x - 2, v.y + 2, l.w + 4, v.h - 4);
    struct seg s;
    int ln = t->top_line, sub = t->top_sub;
    if (ln >= t->nlines) { ln = t->nlines - 1; sub = 0; }
    seg_by_index(t, l.w, ln, sub, &s);
    int y = l.y;
    const struct ntos_font *cf = ntos_font_get(NTOS_FONT_CAPTION);
    int cur_line = line_of(t, t->caret);
    for (;;) {
        if (y >= l.y + l.h && !single) break;
        struct ntos_rect rc = ntos_gc_push_clip(gc, &txt);
        draw_row(t, gc, th, &l, y, &s, sa, sb, focused, caret_on);
        ntos_gc_restore_clip(gc, rc);
        if (l.gutter && s.sub == 0) {
            char num[12];
            int k = 0, v2 = s.line + 1;
            char rev[12];
            while (v2) { rev[k++] = (char)('0' + v2 % 10); v2 /= 10; }
            for (int i = 0; i < k; i++) num[i] = rev[k - 1 - i];
            struct ntos_rect gr = ntos_rect_make(v.x, y, l.gutter - 8, l.rowh);
            struct ntos_rect rc2 = ntos_gc_push_clip(gc, &gr);
            int w = ntos_font_width(cf, num, k);
            ntos_font_draw(gc, cf, v.x + l.gutter - 10 - w, y + (l.rowh - ntos_font_height(cf)) / 2, num, k,
                           s.line == cur_line ? th->text : th->text_dim);
            ntos_gc_restore_clip(gc, rc2);
        }
        y += l.rowh;
        if (single) break;
        /* next visual row */
        if (s.se < s.le) {
            size_t a = s.se, e2 = seg_end(t, a, s.le, l.w);
            s.sub++; s.ss = a; s.se = e2;
        } else if (s.line + 1 < t->nlines) {
            seg_by_index(t, l.w, s.line + 1, 0, &s);
        } else break;
    }
    ntos_gc_restore_clip(gc, old);
    if (l.has_sb) {
        int vis = l.rows;
        ntos_ui_scrollbar(gc, th, &l.sb, t->top_line, vis < t->nlines ? vis : t->nlines, t->nlines);
    }
}
