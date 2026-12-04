/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Claude chat window. Transcript with streaming text (wrapped, code blocks in the monospace font), a collapsed
 * "Thinking..." row, tool cards, inline approval cards, a multi-line input (Enter sends, Shift+Enter = newline),
 * a settings sheet (model, effort, masked API key) and a Stop button. I/O goes through struct cg_backend. */
#include <string.h>
#include "claude_gui.h"
#include "../../gui/icons.h"
#include "http.h"

const struct cg_backend *cg_backend;

#define PAD 14
#define GAP 10
#define TOOLBAR_H 40
#define INPUT_H 84
#define SB_W 10
#define MAX_ROUNDS 25
#define PREVIEW_LINES 3
#define EXPAND_LINES 40
#define SSE_BUF 65536

enum { IT_USER = 1, IT_ASSIST, IT_THINK, IT_TOOL, IT_APPROVE, IT_NOTE };
enum { TS_RUN = 0, TS_DONE, TS_ERR, TS_DENIED, TS_WAIT };
enum { S_IDLE = 0, S_REQ, S_TOOLS };
enum { DEC_NONE = 0, DEC_ALLOW, DEC_DENY, DEC_ALWAYS };

struct cg_item {
    int kind;
    struct cj_buf text;                 /* user/assistant/thinking text; tool: arguments; approval: detail; note text */
    struct cj_buf res;                  /* tool result */
    char name[48], sum[96];
    int status, expanded, err, decision, ref;
    int y, h, h_w;                      /* layout cache: position, height, width it was measured at */
    size_t h_len, h_rlen; int h_exp, h_dec, h_st;
    struct ntos_rect b[3];              /* approval buttons (allow, deny, always) */
};

struct cg {
    struct cg_conf conf;
    struct cg_item *items; int n, cap;
    struct cl_hist hist; size_t mark_len; int mark_n;
    int state, round, stop, in_tick, in_req, in_tool;
    struct cl_turn turn; int have_turn;
    int tool_item[CL_MAX_BLOCKS]; int ntool;
    int tb_i, awaiting;
    char *res_own[CL_MAX_BLOCKS]; struct cl_result res[CL_MAX_BLOCKS]; int nres;
    int cur_assist, cur_think;
    int scroll, follow, content_h, view_h;
    int auto_all;
    struct textedit input; int input_ok;
    int sheet, focus, effort, key_touched; struct textedit f_model, f_key; char sheet_msg[96];
    int last_status; char last_stop[32];
    struct cj_buf body;
    struct sse_parser sse; char *sse_buf;
    char errbody[1024]; size_t errlen;
    int status;
    int notes_ok;
};
#define G(a) ((struct cg *)(a)->state)

static const char *const EFFORTS[3] = { "low", "medium", "high" };

/* ---- small helpers ------------------------------------------------------------------------------------------------ */
static void *te_ra(void *ctx, void *p, size_t n) { struct app *a = ctx; return n ? app_realloc(a, p, n) : (app_free(a, p), (void *)0); }

static void log_msg(const char *m) { if (cg_backend && cg_backend->log) cg_backend->log(cg_backend->ctx, m); }

/* never let the API key reach the screen or a log: blank out any copy of it in a string */
static void scrub(struct cg *g, char *s, size_t n)
{
    size_t kl = strlen(g->conf.key);
    if (kl < 6 || n < kl) return;
    for (size_t i = 0; i + kl <= n; i++)
        if (!memcmp(s + i, g->conf.key, kl)) { memset(s + i, '*', kl); i += kl - 1; }
}

static struct cg_item *item_new(struct app *a, int kind)
{
    struct cg *g = G(a);
    if (g->n == g->cap) {
        int nc = g->cap ? g->cap * 2 : 16;
        struct cg_item *p = app_realloc(a, g->items, (size_t)nc * sizeof *p);
        if (!p) return NULL;
        g->items = p; g->cap = nc;
    }
    struct cg_item *it = &g->items[g->n++];
    memset(it, 0, sizeof *it);
    it->kind = kind; it->ref = -1; it->h_w = -1;
    return it;
}

static void items_free(struct app *a)
{
    struct cg *g = G(a);
    for (int i = 0; i < g->n; i++) { cj_buf_free(&g->items[i].text); cj_buf_free(&g->items[i].res); }
    if (g->items) app_free(a, g->items);
    g->items = NULL; g->n = g->cap = 0;
    g->cur_assist = g->cur_think = -1; g->awaiting = -1; g->ntool = 0;
}

static struct cg_item *add_note(struct app *a, const char *text, int err)
{
    struct cg_item *it = item_new(a, IT_NOTE);
    if (!it) return NULL;
    size_t n = strlen(text);
    cj_put(&it->text, text, n);
    scrub(G(a), it->text.p, it->text.len);
    it->err = err;
    G(a)->follow = 1;
    return it;
}

/* Text for the screen: control characters never reach the font (they would draw as '?'); tabs become spaces. */
static void put_clean(struct cj_buf *b, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n') cj_putc(b, '\n');
        else if (c == '\r') continue;
        else if (c < 0x20 || c == 0x7f) cj_putc(b, ' ');
        else cj_putc(b, (char)c);
    }
}

/* ---- text layout ------------------------------------------------------------------------------------------------- */
/* Word-wrapped text. With gc == NULL it only measures. Returns the height; *trunc is set when max_lines cut it. */
static int wrap_text(struct ntos_gc *gc, const struct ntos_font *f, int x, int y, int w, const char *s, size_t len,
                     ntos_color col, int mono, int max_lines, int *trunc)
{
    if (trunc) *trunc = 0;
    if (!len) return 0;
    int lh = ntos_font_line(f), yy = y, lines = 0;
    const char *p = s, *end = s + len;
    if (w < 8) w = 8;
    for (;;) {
        const char *e = p;
        while (e < end && *e != '\n') e++;
        size_t rem = (size_t)(e - p);
        if (rem == 0) {
            if (max_lines && lines >= max_lines) { if (trunc) *trunc = 1; break; }
            yy += lh; lines++;
        }
        while (rem > 0) {
            if (max_lines && lines >= max_lines) { if (trunc) *trunc = 1; return yy - y; }
            int n = ntos_font_fit(f, p, (int)rem, w);
            if (n < 1) n = 1;
            if ((size_t)n < rem && !mono) { int k = n; while (k > 0 && p[k] != ' ') k--; if (k > 0) n = k; }
            int dn = n;
            while (dn > 0 && p[dn - 1] == ' ') dn--;
            if (gc && dn) ntos_font_draw(gc, f, x, yy, p, dn, col);
            yy += lh; lines++;
            p += n; rem -= (size_t)n;
            while (rem > 0 && *p == ' ') { p++; rem--; }
        }
        if (e >= end) break;
        p = e + 1;
    }
    return yy - y;
}

static int is_fence(const char *s, const char *end) { return end - s >= 3 && s[0] == '`' && s[1] == '`' && s[2] == '`'; }

/* Splits markdown-ish text into prose and ``` code segments. *mode is 1 inside a code block; *is_code tells which
 * kind the returned segment is. */
static int next_seg(const char *s, size_t len, size_t *pos, int *mode, const char **seg, size_t *n, int *is_code)
{
    if (*pos >= len) return 0;
    const char *end = s + len, *start = s + *pos, *stop = end;
    int fenced = 0;
    for (const char *l = start; l < end;) {
        const char *e = l;
        while (e < end && *e != '\n') e++;
        if (is_fence(l, e)) { stop = l; fenced = 1; break; }
        l = e < end ? e + 1 : end;
    }
    size_t sl = (size_t)(stop - start);
    *seg = start;
    *n = sl && start[sl - 1] == '\n' ? sl - 1 : sl;
    *is_code = *mode;
    if (fenced) {
        const char *e = stop;
        while (e < end && *e != '\n') e++;
        *pos = (size_t)((e < end ? e + 1 : end) - s);
        *mode = !*mode;
    } else *pos = len;
    return 1;
}

/* prose + code blocks; returns height */
static int draw_markdown(struct ntos_gc *gc, const struct ntos_theme *th, int x, int y, int w, const char *s, size_t len)
{
    const struct ntos_font *body = ntos_font_get(NTOS_FONT_BODY), *code = ntos_font_get(NTOS_FONT_CODE);
    size_t pos = 0, n;
    const char *seg;
    int mode = 0, is_code, yy = y, first = 1;
    while (next_seg(s, len, &pos, &mode, &seg, &n, &is_code)) {
        if (!n) continue;
        if (!first) yy += is_code ? 6 : 4;
        if (!is_code) {
            yy += wrap_text(gc, body, x, yy, w, seg, n, th->text, 0, 0, NULL);
        } else {
            int h = wrap_text(NULL, code, 0, 0, w - 20, seg, n, th->text, 1, 0, NULL);
            struct ntos_rect r = ntos_rect_make(x, yy, w, h + 16);
            if (gc) {
                ntos_round_rect(gc, &r, 6, th->surface_alt, th->border);
                wrap_text(gc, code, x + 10, yy + 8, w - 20, seg, n, th->text, 1, 0, NULL);
            }
            yy += h + 16;
        }
        first = 0;
    }
    return first ? 0 : yy - y;
}

/* ---- transcript items --------------------------------------------------------------------------------------------- */
static const char *status_text(const struct cg_item *it)
{
    switch (it->status) {
    case TS_RUN: return "running";
    case TS_ERR: return "error";
    case TS_DENIED: return "denied";
    case TS_WAIT: return "waiting for approval";
    default: return "done";
    }
}

static int count_lines(const char *s, size_t n)
{
    int c = n ? 1 : 0;
    for (size_t i = 0; i < n; i++) if (s[i] == '\n' && i + 1 < n) c++;
    return c;
}

/* Draws (gc != NULL) or measures one item at (x, y) with width w; returns its height. */
static int item_draw(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, struct cg_item *it, int x, int y, int w)
{
    const struct ntos_font *body = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION),
                           *bold = ntos_font_get(NTOS_FONT_TITLE), *code = ntos_font_get(NTOS_FONT_CODE);
    switch (it->kind) {
    case IT_USER: {
        int h = wrap_text(NULL, body, 0, 0, w - 24, it->text.p ? it->text.p : "", it->text.len, th->text, 0, 0, NULL);
        struct ntos_rect r = ntos_rect_make(x, y, w, h + 20);
        if (gc) {
            ntos_round_rect(gc, &r, 8, th->accent_soft, 0);
            wrap_text(gc, body, x + 12, y + 10, w - 24, it->text.p ? it->text.p : "", it->text.len, th->text, 0, 0, NULL);
        }
        return h + 20;
    }
    case IT_ASSIST:
        return draw_markdown(gc, th, x, y, w, it->text.p ? it->text.p : "", it->text.len);
    case IT_THINK: {
        int h = 26;
        if (gc) {
            struct ntos_rect r = ntos_rect_make(x, y, w, 24);
            if (app_hot(a, &r)) ntos_round_rect(gc, &r, 6, th->surface_alt, 0);
            ntos_font_draw(gc, cap, x + 8, y + 5, it->expanded ? "v" : ">", -1, th->text_dim);
            ntos_font_draw(gc, cap, x + 24, y + 5, "Thinking...", -1, th->text_dim);
        }
        if (it->expanded) {
            int th2 = wrap_text(gc, cap, x + 24, y + 28, w - 32, it->text.p ? it->text.p : "", it->text.len, th->text_dim, 0, 0, NULL);
            h += th2 + 6;
        }
        return h;
    }
    case IT_TOOL: {
        int inner = w - 24;
        size_t rl = it->res.len, al = it->text.len;
        while (rl && it->res.p[rl - 1] == '\n') rl--;
        while (al && it->text.p[al - 1] == '\n') al--;
        int hh = 34, tr1 = 0, tr2 = 0, body_h = 0;
        int maxl = it->expanded ? EXPAND_LINES : PREVIEW_LINES;
        int res_h = 0, arg_h = 0;
        if (it->expanded && al) arg_h = wrap_text(NULL, code, 0, 0, inner, it->text.p, al, th->text, 1, 12, &tr1);
        if (rl) res_h = wrap_text(NULL, code, 0, 0, inner, it->res.p, rl, th->text, 1, maxl, &tr2);
        body_h = (arg_h ? arg_h + 8 : 0) + (res_h ? res_h : 0) + (tr1 || tr2 || !it->expanded ? 0 : 0);
        int more = (tr2 || (!it->expanded && count_lines(it->res.p ? it->res.p : "", rl) > PREVIEW_LINES)) ? 1 : 0;
        int total = hh + (body_h ? body_h + 6 : 0) + (more ? ntos_font_line(cap) + 2 : 0) + 6;
        if (gc) {
            struct ntos_rect r = ntos_rect_make(x, y, w, total);
            ntos_round_rect(gc, &r, 8, th->surface, th->border);
            ntos_font_draw(gc, bold, x + 12, y + 9, it->name, -1, th->text);
            int nw = ntos_font_width(bold, it->name, -1);
            const char *st = status_text(it);
            int sw = ntos_font_width(cap, st, -1);
            ntos_font_draw(gc, cap, x + w - 12 - sw, y + 11, st, -1, it->status == TS_ERR || it->status == TS_DENIED ? th->link : th->text_dim);
            if (it->sum[0]) ntos_font_draw_ellipsis(gc, cap, x + 12 + nw + 10, y + 11, it->sum, -1, w - 24 - nw - 10 - sw - 10, th->text_dim);
            int yy = y + hh;
            if (arg_h) {
                wrap_text(gc, code, x + 12, yy, inner, it->text.p, al, th->text_dim, 1, 12, NULL);
                yy += arg_h + 8;
            }
            if (res_h) wrap_text(gc, code, x + 12, yy, inner, it->res.p, rl, th->text, 1, maxl, NULL);
            if (more) ntos_font_draw(gc, cap, x + 12, y + total - 6 - ntos_font_line(cap), it->expanded ? "(output truncated)" : "click to expand", -1, th->text_dim);
        }
        return total;
    }
    case IT_APPROVE: {
        int inner = w - 24;
        const struct ntos_font *fl = ntos_font_get(NTOS_FONT_BODY);
        int dh = wrap_text(NULL, code, 0, 0, inner, it->text.p ? it->text.p : "", it->text.len, th->text, 1, 5, NULL);
        int total;
        if (it->decision == DEC_NONE) total = 14 + ntos_font_line(fl) + 6 + dh + 12 + 32 + 14;
        else total = 32;
        int by = y + total - 14 - 32;
        if (it->decision == DEC_NONE) {
            static const int BW[3] = { 80, 80, 190 };
            int bx = x + 12;
            for (int i = 0; i < 3; i++) { it->b[i] = ntos_rect_make(bx, by, BW[i], 32); bx += BW[i] + 8; }
        } else memset(it->b, 0, sizeof it->b);
        if (gc) {
            struct ntos_rect r = ntos_rect_make(x, y, w, total);
            if (it->decision == DEC_NONE) {
                ntos_round_rect(gc, &r, 8, th->accent_soft, th->accent);
                ntos_font_draw_ellipsis(gc, bold, x + 12, y + 12, it->name, -1, inner, th->text);
                wrap_text(gc, code, x + 12, y + 14 + ntos_font_line(fl) + 6, inner, it->text.p ? it->text.p : "", it->text.len, th->text, 1, 5, NULL);
                app_button(a, gc, th, &it->b[0], "Allow", NTOS_UI_DEFAULT);
                app_button(a, gc, th, &it->b[1], "Deny", 0);
                app_button(a, gc, th, &it->b[2], "Always allow this session", 0);
            } else {
                ntos_round_rect(gc, &r, 8, th->surface, th->border);
                const char *t = it->decision == DEC_DENY ? "Denied" : it->decision == DEC_ALWAYS ? "Allowed (always this session)" : "Allowed";
                ntos_font_draw(gc, cap, x + 12, y + 9, t, -1, it->decision == DEC_DENY ? th->link : th->text_dim);
                int tw = ntos_font_width(cap, t, -1);
                ntos_font_draw_ellipsis(gc, cap, x + 12 + tw + 10, y + 9, it->text.p ? it->text.p : "", -1, w - 24 - tw - 10, th->text_dim);
            }
        }
        return total;
    }
    default: {
        int h = wrap_text(gc, cap, x, y, w, it->text.p ? it->text.p : "", it->text.len, it->err ? th->link : th->text_dim, 0, 0, NULL);
        return h + 2;
    }
    }
}

static int item_height(struct app *a, const struct ntos_theme *th, struct cg_item *it, int w)
{
    if (it->h_w == w && it->h_len == it->text.len && it->h_rlen == it->res.len && it->h_exp == it->expanded &&
        it->h_dec == it->decision && it->h_st == it->status && it->kind != IT_APPROVE)
        return it->h;
    it->h = item_draw(a, NULL, th, it, 0, 0, w);
    it->h_w = w; it->h_len = it->text.len; it->h_rlen = it->res.len; it->h_exp = it->expanded; it->h_dec = it->decision; it->h_st = it->status;
    return it->h;
}

/* geometry */
static struct ntos_rect tr_rect(struct app *a)
{
    struct ntos_rect c = a->content;
    return ntos_rect_make(c.x, c.y + TOOLBAR_H, c.w, c.h - TOOLBAR_H - INPUT_H);
}
static struct ntos_rect input_rect(struct app *a)
{
    struct ntos_rect c = a->content;
    return ntos_rect_make(c.x + PAD, c.y + c.h - INPUT_H + 10, c.w - 2 * PAD - 88, INPUT_H - 20);
}
static struct ntos_rect send_rect(struct app *a)
{
    struct ntos_rect c = a->content;
    return ntos_rect_make(c.x + c.w - PAD - 76, c.y + c.h - INPUT_H + 10, 76, 34);
}
static struct ntos_rect tb_rect(struct app *a, int i)           /* 0 = New chat, 1 = Settings */
{
    struct ntos_rect c = a->content;
    static const int W[2] = { 92, 92 };
    int x = c.x + c.w - PAD;
    for (int k = 1; k >= i; k--) x -= W[k] + (k == 1 ? 0 : 8);
    return ntos_rect_make(x, c.y + 6, W[i], 28);
}

/* lays out every item (and paints those in view when gc != NULL); fills content_h */
static void walk(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct cg *g = G(a);
    struct ntos_rect tr = tr_rect(a);
    int w = tr.w - 2 * PAD - SB_W, x = tr.x + PAD, y = PAD;
    g->view_h = tr.h;
    for (int i = 0; i < g->n; i++) {
        struct cg_item *it = &g->items[i];
        int h = item_height(a, th, it, w);
        it->y = y;
        int sy = tr.y + y - g->scroll;
        if (it->kind == IT_APPROVE && it->decision == DEC_NONE) item_draw(a, NULL, th, it, x, sy, w);   /* button rects */
        if (gc && sy + h > tr.y && sy < tr.y + tr.h) item_draw(a, gc, th, it, x, sy, w);
        y += h + GAP;
    }
    g->content_h = y + PAD - GAP;
}

static void clamp_scroll(struct cg *g)
{
    int mx = g->content_h - g->view_h;
    if (mx < 0) mx = 0;
    if (g->follow || g->scroll > mx) g->scroll = mx;
    if (g->scroll < 0) g->scroll = 0;
}

/* ---- streaming events -> transcript ------------------------------------------------------------------------------- */
static void ev_text(void *u, const char *s, size_t n)
{
    struct app *a = u;
    struct cg *g = G(a);
    if (g->cur_assist < 0) {
        struct cg_item *it = item_new(a, IT_ASSIST);
        if (!it) return;
        g->cur_assist = g->n - 1;
    }
    g->cur_think = -1;
    put_clean(&g->items[g->cur_assist].text, s, n);
    a->dirty = 1;
}
static void ev_think(void *u, const char *s, size_t n)
{
    struct app *a = u;
    struct cg *g = G(a);
    if (g->cur_think < 0) {
        if (!item_new(a, IT_THINK)) return;
        g->cur_think = g->n - 1;
        g->cur_assist = -1;
    }
    put_clean(&g->items[g->cur_think].text, s, n);
    a->dirty = 1;
}
static void ev_tool(void *u, const char *name)
{
    struct app *a = u;
    struct cg *g = G(a);
    struct cg_item *it = item_new(a, IT_TOOL);
    if (!it) return;
    app_copy(it->name, sizeof it->name, name ? name : "tool");
    it->status = TS_RUN;
    if (g->ntool < CL_MAX_BLOCKS) g->tool_item[g->ntool++] = g->n - 1;
    g->cur_assist = g->cur_think = -1;
    a->dirty = 1;
}
static void ev_notice(void *u, const char *m) { (void)u; (void)m; }

/* ---- HTTP response sink ------------------------------------------------------------------------------------------- */
static int on_sse(void *u, const struct sse_event *e)
{
    struct app *a = u;
    cl_turn_event(&G(a)->turn, e->event, e->data, e->data_len);
    return 0;
}
static int st_status(void *u, int status) { G((struct app *)u)->status = status; return 0; }
static int st_data(void *u, const void *d, size_t n)
{
    struct app *a = u;
    struct cg *g = G(a);
    if (g->status == 200) return sse_feed(&g->sse, d, n);
    size_t room = sizeof g->errbody - 1 - g->errlen;
    if (n > room) n = room;
    memcpy(g->errbody + g->errlen, d, n);
    g->errlen += n;
    g->errbody[g->errlen] = 0;
    return 0;
}
static int st_pump(void *u)
{
    struct app *a = u;
    struct cg *g = G(a);
    if (!app_pump(a)) return 1;              /* the window was closed */
    return g->stop;
}

/* "message" of an {"error": {...}} body, or the raw text */
static void error_text(const char *body, size_t n, char *out, size_t cap)
{
    struct cj_tok t[64];
    out[0] = 0;
    int k = n ? cj_parse(body, n, t, 64) : -1;
    if (k > 0 && t[0].type == CJ_OBJ) {
        int e = cj_get(body, t, 0, "error");
        if (e >= 0 && t[e].type == CJ_OBJ) {
            int m = cj_get(body, t, e, "message");
            if (m >= 0 && t[m].type == CJ_STR && cj_str(body, t, m, out, cap) >= 0) return;
        }
    }
    size_t c = n < cap - 1 ? n : cap - 1;
    memcpy(out, body, c);
    out[c] = 0;
}

static void turn_end_cleanup(struct cg *g)
{
    if (g->have_turn) { cl_turn_free(&g->turn); g->have_turn = 0; }
    g->nres = 0;
}

static void finish_chat(struct app *a)
{
    struct cg *g = G(a);
    g->state = S_IDLE;
    g->awaiting = -1;
    g->follow = 1;
    a->dirty = 1;
}

static void rollback(struct cg *g) { g->hist.msgs.len = g->mark_len; g->hist.n = g->mark_n; }

static const char *SYSTEM_PROMPT =
    "You are Claude, running in a chat window inside NTOS, a tiny hobby operating system with a RAM file system. "
    "You can read_file, write_file, list_dir and run_command (a small shell: ls cat cp mv rm mkdir echo and the programs in /sys/bin). "
    "Keep answers short; the screen is small.";

/* One request/response round. Leaves the state machine in S_TOOLS (tool calls to run), S_REQ (never) or S_IDLE. */
static void do_request(struct app *a)
{
    struct cg *g = G(a);
    const struct cg_backend *be = cg_backend;
    g->in_req = 1;
    g->stop = 0; g->status = 0; g->errlen = 0; g->errbody[0] = 0; g->ntool = 0;
    g->cur_assist = g->cur_think = -1;
    struct cl_cfg cfg = { g->conf.model[0] ? g->conf.model : CL_DEFAULT_MODEL, g->conf.effort, CL_MAX_TOKENS, SYSTEM_PROMPT };
    cl_build_request(&g->body, &cfg, &g->hist);
    struct cl_events ev = { a, ev_text, ev_think, ev_tool, ev_notice };
    cl_turn_init(&g->turn, &ev);
    g->have_turn = 1;
    g->sse_buf = app_alloc(a, SSE_BUF);
    if (!g->sse_buf) { add_note(a, "Out of memory.", 1); rollback(g); turn_end_cleanup(g); g->in_req = 0; finish_chat(a); return; }
    sse_init(&g->sse, g->sse_buf, SSE_BUF, on_sse, a);
    struct cg_stream st = { a, st_status, st_data, st_pump };
    char err[160] = "";
    int rc = be->request(be->ctx, &g->conf, g->body.p, g->body.len, &st, err, sizeof err);
    app_free(a, g->sse_buf);
    g->sse_buf = NULL;
    g->in_req = 0;
    g->last_status = g->status;
    struct cl_turn *t = &g->turn;
    char msg[640];
    if (a->quit) { turn_end_cleanup(g); return; }
    g->last_stop[0] = 0;
    app_copy(g->last_stop, sizeof g->last_stop, t->stop_reason);

    if (rc == -2 || g->stop) {                                  /* Stop pressed */
        for (int i = 0; i < t->nblocks; i++) if (t->blocks[i].type == CLB_TEXT && t->blocks[i].text.len) t->blocks[i].closed = 1;
        int kept = cl_hist_add_assistant(&g->hist, t, 1);
        if (kept <= 0) rollback(g);
        add_note(a, "Stopped.", 0);
        for (int i = 0; i < g->ntool; i++) if (g->items[g->tool_item[i]].status == TS_RUN) g->items[g->tool_item[i]].status = TS_DENIED;
        turn_end_cleanup(g);
        finish_chat(a);
        return;
    }
    if (rc < 0) {
        app_copy(msg, sizeof msg, "Request failed: ");
        app_cat(msg, sizeof msg, err[0] ? err : "connection error");
        add_note(a, msg, 1);
        rollback(g); turn_end_cleanup(g); finish_chat(a);
        return;
    }
    if (g->status != 200) {
        char em[256];
        error_text(g->errbody, g->errlen, em, sizeof em);
        app_copy(msg, sizeof msg, "HTTP ");
        app_cat_u(msg, sizeof msg, (uint64_t)g->status);
        if (em[0]) { app_cat(msg, sizeof msg, ": "); app_cat(msg, sizeof msg, em); }
        if (g->status == 401 || g->status == 403) app_cat(msg, sizeof msg, "  (check your API key in Settings)");
        add_note(a, msg, 1);
        rollback(g); turn_end_cleanup(g); finish_chat(a);
        return;
    }
    {   /* usage line for the logs (never the key) */
        char m[160];
        app_copy(m, sizeof m, "NTOS: claude-gui turn stop=");
        app_cat(m, sizeof m, t->stop_reason[0] ? t->stop_reason : "-");
        app_cat(m, sizeof m, " in="); app_cat_u(m, sizeof m, t->in_tokens);
        app_cat(m, sizeof m, " out="); app_cat_u(m, sizeof m, t->out_tokens);
        log_msg(m);
    }
    if (t->errored) {
        app_copy(msg, sizeof msg, "API error (");
        app_cat(msg, sizeof msg, t->err_type);
        app_cat(msg, sizeof msg, "): ");
        app_cat(msg, sizeof msg, t->err_msg);
        add_note(a, msg, 1);
        rollback(g); turn_end_cleanup(g); finish_chat(a);
        return;
    }
    int tool_use = !strcmp(t->stop_reason, "tool_use");
    int truncated = !strcmp(t->stop_reason, "max_tokens");
    if (!strcmp(t->stop_reason, "refusal")) add_note(a, "Claude declined to answer this request (stop reason: refusal).", 1);
    if (truncated) add_note(a, "The reply was cut off: it reached the maximum length (max_tokens). No tool was run.", 1);
    if (!t->done && !tool_use) {
        add_note(a, "The response ended early.", 1);
        cl_hist_add_assistant(&g->hist, t, 1);
        turn_end_cleanup(g); finish_chat(a);
        return;
    }
    cl_hist_add_assistant(&g->hist, t, truncated || !t->done);
    if (!tool_use || !t->done) {
        if (!truncated && t->done && !strcmp(t->stop_reason, "end_turn")) log_msg("NTOS: claude-gui ok");
        turn_end_cleanup(g); finish_chat(a);
        return;
    }
    g->state = S_TOOLS;
    g->tb_i = 0; g->nres = 0; g->awaiting = -1;
}

/* ---- tool execution (one step per tick so the window stays alive and approvals can wait) -------------------------- */
static char tool_out[CL_TOOL_OUT_MAX + 128];

static void set_summary(struct cg_item *it, const struct cl_call *c)
{
    const char *s = c->path ? c->path : c->command ? c->command : "";
    size_t n = 0;
    while (s[n] && s[n] != '\n' && n < sizeof it->sum - 1) n++;
    memcpy(it->sum, s, n);
    it->sum[n] = 0;
}

static void fill_args(struct cg_item *it, const struct cl_call *c)
{
    cj_buf_reset(&it->text);
    if (c->tool == CL_T_RUN_COMMAND) { cj_puts(&it->text, "$ "); put_clean(&it->text, c->command ? c->command : "", c->command ? strlen(c->command) : 0); }
    else {
        cj_puts(&it->text, "path: "); put_clean(&it->text, c->path ? c->path : "", c->path ? strlen(c->path) : 0);
        if (c->tool == CL_T_WRITE_FILE) { cj_puts(&it->text, "\n"); put_clean(&it->text, c->content ? c->content : "", c->content ? strlen(c->content) : 0); }
    }
}

static void tools_finish(struct app *a)
{
    struct cg *g = G(a);
    if (g->nres) cl_hist_add_tool_results(&g->hist, g->res, g->nres);
    for (int i = 0; i < g->nres; i++) app_free(a, g->res_own[i]);
    g->nres = 0;
    turn_end_cleanup(g);
    g->round++;
    if (g->round >= MAX_ROUNDS) { add_note(a, "Stopped after 25 tool rounds.", 1); finish_chat(a); return; }
    g->state = S_REQ;
}

static void add_result(struct app *a, const struct cl_block *b, const char *text, size_t n, int is_err)
{
    struct cg *g = G(a);
    if (g->nres >= CL_MAX_BLOCKS) return;
    char *own = app_alloc(a, n + 1);
    if (!own) return;
    memcpy(own, text, n);
    own[n] = 0;
    g->res_own[g->nres] = own;
    g->res[g->nres] = (struct cl_result){ b->id, own, n, is_err };
    g->nres++;
}

static int tool_pump(void *u)
{
    struct app *a = u;
    if (!app_pump(a)) return 1;                                 /* the window was closed */
    return G(a)->stop;
}

static void cancel_tools(struct app *a)
{
    struct cg *g = G(a);
    struct cl_turn *t = &g->turn;
    if (g->awaiting >= 0 && g->items[g->awaiting].decision == DEC_NONE) g->items[g->awaiting].decision = DEC_DENY;
    for (int i = g->tb_i; i < t->nblocks; i++) {
        const struct cl_block *b = &t->blocks[i];
        if (b->type != CLB_TOOL_USE || !b->id) continue;
        add_result(a, b, "cancelled by the user", 21, 1);
    }
    for (int i = 0; i < g->ntool; i++) {
        int st = g->items[g->tool_item[i]].status;
        if (st == TS_RUN || st == TS_WAIT) g->items[g->tool_item[i]].status = TS_DENIED;
    }
    if (g->nres) cl_hist_add_tool_results(&g->hist, g->res, g->nres);
    for (int i = 0; i < g->nres; i++) app_free(a, g->res_own[i]);
    g->nres = 0;
    turn_end_cleanup(g);
    add_note(a, "Stopped.", 0);
    finish_chat(a);
}

static void tools_step(struct app *a)
{
    struct cg *g = G(a);
    struct cl_turn *t = &g->turn;
    while (g->tb_i < t->nblocks && (t->blocks[g->tb_i].type != CLB_TOOL_USE || !t->blocks[g->tb_i].id)) g->tb_i++;
    if (g->tb_i >= t->nblocks) { tools_finish(a); return; }
    int ord = 0;
    for (int i = 0; i < g->tb_i; i++) if (t->blocks[i].type == CLB_TOOL_USE) ord++;
    struct cl_block *b = &t->blocks[g->tb_i];
    struct cg_item *it = ord < g->ntool ? &g->items[g->tool_item[ord]] : NULL;
    struct cl_call c;
    char msg[160];
    int is_err = 0;
    size_t n;
    if (cl_call_parse(b->name ? b->name : "", b->text.p ? b->text.p : "", b->text.len, &c, msg, sizeof msg) < 0) {
        n = 0;
        app_copy(tool_out, sizeof tool_out, "invalid tool call: ");
        app_cat(tool_out, sizeof tool_out, msg);
        n = strlen(tool_out);
        is_err = 1;
        if (it) { put_clean(&it->res, tool_out, n); it->status = TS_ERR; app_copy(it->sum, sizeof it->sum, "(invalid input)"); }
        add_result(a, b, tool_out, n, 1);
        g->tb_i++;
        return;
    }
    if (it) { set_summary(it, &c); fill_args(it, &c); }
    int ok = 1;
    if (cl_tool_needs_approval(c.tool) && !g->auto_all) {
        if (g->awaiting < 0) {
            struct cg_item *ap = item_new(a, IT_APPROVE);
            if (!ap) { cl_call_free(&c); return; }
            it = ord < g->ntool ? &g->items[g->tool_item[ord]] : NULL;    /* the array may have moved */
            app_copy(ap->name, sizeof ap->name, c.tool == CL_T_WRITE_FILE ? "Allow Claude to write this file?" : "Allow Claude to run this command?");
            { const char *d = c.tool == CL_T_WRITE_FILE ? c.path : c.command; put_clean(&ap->text, d, strlen(d)); }
            ap->ref = ord;
            if (it) it->status = TS_WAIT;
            g->awaiting = g->n - 1;
            g->follow = 1;
            a->dirty = 1;
            cl_call_free(&c);
            return;                                                     /* wait for the user */
        }
        int d = g->items[g->awaiting].decision;
        if (d == DEC_NONE) { cl_call_free(&c); return; }
        ok = d != DEC_DENY;
        g->awaiting = -1;
    }
    if (!ok) {
        is_err = 1;
        app_copy(tool_out, sizeof tool_out, "the user denied this action");
        n = strlen(tool_out);
        if (it) { put_clean(&it->res, tool_out, n); it->status = TS_DENIED; }
    } else {
        g->stop = 0; g->in_tool = 1;
        n = cg_backend->run_tool(cg_backend->ctx, &c, tool_out, CL_TOOL_OUT_MAX, &is_err, tool_pump, a);
        g->in_tool = 0;
        if (a->quit) { cl_call_free(&c); return; }
        n = cl_truncate(tool_out, n);
        tool_out[n] = 0;
        scrub(g, tool_out, n);
        if (it) { put_clean(&it->res, tool_out, n); it->status = is_err ? TS_ERR : TS_DONE; }
    }
    add_result(a, b, tool_out, n, is_err);
    cl_call_free(&c);
    g->tb_i++;
    g->follow = 1;
    a->dirty = 1;
    if (g->stop) cancel_tools(a);                               /* Stop was pressed while the command ran */
}

static void tick(struct app *a, uint64_t now)
{
    struct cg *g = G(a);
    (void)now;
    if (g->in_tick || g->in_req) return;
    g->in_tick = 1;
    for (int guard = 0; guard < 4 * MAX_ROUNDS * (CL_MAX_BLOCKS + 2) && !a->quit; guard++) {
        if (g->state == S_REQ) do_request(a);
        else if (g->state == S_TOOLS) {
            tools_step(a);
            if (g->state == S_TOOLS && g->awaiting >= 0 && g->items[g->awaiting].decision == DEC_NONE) break;   /* waiting for the user */
        } else break;
    }
    g->in_tick = 0;
    a->wants_blink = 1;
}

/* ---- user actions ------------------------------------------------------------------------------------------------- */
static int busy(const struct cg *g) { return g->state != S_IDLE; }

static void open_sheet(struct app *a, const char *msg)
{
    struct cg *g = G(a);
    g->sheet = 1; g->focus = g->conf.key[0] ? 0 : 2; g->key_touched = 0;
    te_set_text(&g->f_model, g->conf.model, strlen(g->conf.model));
    te_select_all(&g->f_model);
    te_set_text(&g->f_key, "", 0);
    g->effort = 1;
    for (int i = 0; i < 3; i++) if (!strcmp(g->conf.effort, EFFORTS[i])) g->effort = i;
    app_copy(g->sheet_msg, sizeof g->sheet_msg, msg ? msg : "");
    a->dirty = 1;
}

static void save_sheet(struct app *a)
{
    struct cg *g = G(a);
    size_t n;
    const char *m = te_flatten(&g->f_model, &n);
    char model[64];
    size_t c = m ? (n < sizeof model - 1 ? n : sizeof model - 1) : 0;
    if (m) memcpy(model, m, c);
    model[c] = 0;
    while (c && model[c - 1] == ' ') model[--c] = 0;
    app_copy(g->conf.model, sizeof g->conf.model, model[0] ? model : CL_DEFAULT_MODEL);
    app_copy(g->conf.effort, sizeof g->conf.effort, EFFORTS[g->effort]);
    if (g->key_touched) {
        const char *k = te_flatten(&g->f_key, &n);
        if (k && n) {
            size_t kc = n < sizeof g->conf.key - 1 ? n : sizeof g->conf.key - 1;
            while (kc && (k[kc - 1] == ' ' || k[kc - 1] == '\n')) kc--;
            memcpy(g->conf.key, k, kc);
            g->conf.key[kc] = 0;
        }
    }
    te_set_text(&g->f_key, "", 0);
    int r = cg_backend->conf_save ? cg_backend->conf_save(cg_backend->ctx, &g->conf) : 0;
    g->sheet = 0;
    if (r < 0) add_note(a, "Could not save the settings; they last for this session only.", 1);
    a->dirty = 1;
}

static void send_message(struct app *a)
{
    struct cg *g = G(a);
    if (busy(g)) return;
    size_t n;
    const char *s = te_flatten(&g->input, &n);
    if (!s) return;
    while (n && (s[n - 1] == '\n' || s[n - 1] == ' ')) n--;
    size_t st = 0;
    while (st < n && (s[st] == '\n' || s[st] == ' ')) st++;
    if (st >= n) return;
    if (!g->conf.key[0]) { open_sheet(a, "Enter your Anthropic API key to start chatting."); return; }
    if (cg_backend->net_ready && cg_backend->net_ready(cg_backend->ctx) < 0) { add_note(a, "The network is not configured.", 1); return; }
    char *text = app_alloc(a, n - st + 1);
    if (!text) return;
    memcpy(text, s + st, n - st);
    text[n - st] = 0;
    struct cg_item *it = item_new(a, IT_USER);
    if (it) put_clean(&it->text, text, n - st);
    g->mark_len = g->hist.msgs.len; g->mark_n = g->hist.n;
    cl_hist_add_user_text(&g->hist, text);
    app_free(a, text);
    te_set_text(&g->input, "", 0);
    g->state = S_REQ; g->round = 0; g->follow = 1;
    a->dirty = 1;
}

static void decide(struct app *a, int d)
{
    struct cg *g = G(a);
    if (g->awaiting < 0) return;
    struct cg_item *ap = &g->items[g->awaiting];
    if (ap->decision != DEC_NONE) return;
    ap->decision = d;
    if (d == DEC_ALWAYS) g->auto_all = 1;
    if (ap->ref >= 0 && ap->ref < g->ntool) g->items[g->tool_item[ap->ref]].status = TS_RUN;
    a->dirty = 1;
}

static void new_chat(struct app *a)
{
    struct cg *g = G(a);
    if (busy(g)) return;
    items_free(a);
    cl_hist_clear(&g->hist);
    g->scroll = 0; g->follow = 1;
    a->dirty = 1;
}

static void stop_now(struct app *a)
{
    struct cg *g = G(a);
    if (!busy(g)) return;
    if (g->state == S_TOOLS && !g->in_tool) { cancel_tools(a); return; }
    g->stop = 1;                                                /* a running request or command notices it in its pump */
}

/* ---- painting ----------------------------------------------------------------------------------------------------- */
static void paint_sheet(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th);

static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct cg *g = G(a);
    const struct ntos_font *body = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION);
    struct ntos_rect c = a->content;
    ntos_fill_rect(gc, &c, th->bg);
    /* toolbar */
    struct ntos_rect tb = ntos_rect_make(c.x, c.y, c.w, TOOLBAR_H);
    ntos_fill_rect(gc, &tb, th->surface);
    ntos_hline(gc, tb.x, tb.y + tb.h - 1, tb.w, th->border);
    char line[160];
    app_copy(line, sizeof line, g->conf.model[0] ? g->conf.model : CL_DEFAULT_MODEL);
    app_cat(line, sizeof line, "   effort: ");
    app_cat(line, sizeof line, g->conf.effort[0] ? g->conf.effort : "medium");
    ntos_font_draw_ellipsis(gc, cap, c.x + PAD, c.y + (TOOLBAR_H - ntos_font_height(cap)) / 2, line, -1, c.w - 2 * PAD - 200, th->text_dim);
    struct ntos_rect nb = tb_rect(a, 0), sb = tb_rect(a, 1);
    app_button(a, gc, th, &nb, "New chat", busy(g) ? NTOS_UI_DISABLED : 0);
    app_button(a, gc, th, &sb, "Settings", 0);
    /* transcript */
    struct ntos_rect tr = tr_rect(a);
    struct ntos_rect old = ntos_gc_push_clip(gc, &tr);
    walk(a, NULL, th);
    clamp_scroll(g);
    walk(a, gc, th);
    if (g->n == 0) {
        const char *m1 = g->conf.key[0] ? "Ask Claude anything." : "Add your API key in Settings to start chatting.";
        ntos_font_draw(gc, body, tr.x + (tr.w - ntos_font_width(body, m1, -1)) / 2, tr.y + tr.h / 2 - 10, m1, -1, th->text_dim);
    }
    ntos_gc_restore_clip(gc, old);
    if (g->content_h > g->view_h) {
        struct ntos_rect sbr = ntos_rect_make(tr.x + tr.w - SB_W - 2, tr.y + 4, SB_W, tr.h - 8);
        ntos_ui_scrollbar(gc, th, &sbr, g->scroll, g->view_h, g->content_h);
    }
    /* input */
    struct ntos_rect in = tr_rect(a);
    ntos_hline(gc, c.x, in.y + in.h, c.w, th->border);
    struct ntos_rect ir = input_rect(a);
    struct ntos_rect frame = ntos_rect_inset(ir, -1);
    ntos_round_rect(gc, &frame, NTOS_CTRL_RADIUS, th->bg, th->border);
    struct ntos_rect inner = ntos_rect_inset(ir, 4);
    te_set_view(&g->input, &inner);
    te_paint(&g->input, gc, th, !g->sheet && !a->nov, a->blink_on);
    if (!te_len(&g->input))
        ntos_font_draw(gc, cap, inner.x + 4, inner.y + 4, "Message Claude. Enter sends, Shift+Enter adds a line.", -1, th->text_disabled);
    struct ntos_rect snd = send_rect(a);
    if (busy(g)) app_button(a, gc, th, &snd, "Stop", 0);
    else app_button(a, gc, th, &snd, "Send", NTOS_UI_DEFAULT);
    if (g->sheet) paint_sheet(a, gc, th);
}

/* ---- settings sheet ----------------------------------------------------------------------------------------------- */
#define SHEET_W 440
#define SHEET_H 320
static struct ntos_rect sheet_rect(struct app *a)
{
    struct ntos_rect c = a->content;
    int w = SHEET_W < c.w - 20 ? SHEET_W : c.w - 20;
    return ntos_rect_make(c.x + (c.w - w) / 2, c.y + (c.h - SHEET_H) / 2 > c.y ? c.y + (c.h - SHEET_H) / 2 : c.y + 4, w, SHEET_H);
}
static struct ntos_rect sheet_field(struct app *a, int i)       /* 0 model, 2 key */
{
    struct ntos_rect s = sheet_rect(a);
    return ntos_rect_make(s.x + 20, s.y + (i == 0 ? 74 : 212), s.w - 40, 34);
}
static struct ntos_rect sheet_effort(struct app *a, int i)
{
    struct ntos_rect s = sheet_rect(a);
    int w = (s.w - 40 - 16) / 3;
    return ntos_rect_make(s.x + 20 + i * (w + 8), s.y + 144, w, 34);
}
static struct ntos_rect sheet_btn(struct app *a, int i)         /* 0 Save, 1 Cancel */
{
    struct ntos_rect s = sheet_rect(a);
    return ntos_rect_make(s.x + s.w - 20 - 88 - i * 96 - (i ? 0 : 0), s.y + s.h - 50, 88, 32);
}

static void paint_sheet(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct cg *g = G(a);
    const struct ntos_font *body = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION),
                           *head = ntos_font_get(NTOS_FONT_HEADING);
    struct ntos_rect c = a->content;
    ntos_fill_rect(gc, &c, th->shadow);
    struct ntos_rect s = sheet_rect(a);
    ntos_round_rect(gc, &s, 10, th->bg, th->border);
    ntos_font_draw(gc, head, s.x + 20, s.y + 16, "Claude settings", -1, th->text);
    ntos_font_draw(gc, cap, s.x + 20, s.y + 56, "Model", -1, th->text_dim);
    struct ntos_rect mf = sheet_field(a, 0);
    ntos_round_rect(gc, &mf, NTOS_CTRL_RADIUS, th->surface, g->focus == 0 ? th->accent : th->border);
    struct ntos_rect mi = ntos_rect_inset(mf, 4);
    te_set_view(&g->f_model, &mi);
    te_paint(&g->f_model, gc, th, g->focus == 0, a->blink_on);
    ntos_font_draw(gc, cap, s.x + 20, s.y + 126, "Effort", -1, th->text_dim);
    for (int i = 0; i < 3; i++) {
        struct ntos_rect r = sheet_effort(a, i);
        int sel = g->effort == i;
        ntos_round_rect(gc, &r, NTOS_CTRL_RADIUS, sel ? th->accent_soft : th->surface, sel ? th->accent : (g->focus == 1 && sel) ? th->accent : th->border);
        int tw = ntos_font_width(body, EFFORTS[i], -1);
        ntos_font_draw(gc, body, r.x + (r.w - tw) / 2, r.y + (r.h - ntos_font_height(body)) / 2, EFFORTS[i], -1, th->text);
    }
    ntos_font_draw(gc, cap, s.x + 20, s.y + 194, "API key", -1, th->text_dim);
    struct ntos_rect kf = sheet_field(a, 2);
    ntos_round_rect(gc, &kf, NTOS_CTRL_RADIUS, th->surface, g->focus == 2 ? th->accent : th->border);
    /* masked: one dot per character, never the characters */
    size_t kl = te_len(&g->f_key);
    int cnt = 0;
    {
        char tmp[8];
        (void)tmp;
        const char *k = kl ? te_flatten(&g->f_key, &kl) : NULL;
        const char *p = k, *end = k ? k + kl : NULL;
        while (k && ntos_utf8_next(&p, end)) cnt++;
    }
    int maxd = (kf.w - 24) / 12, shown = cnt < maxd ? cnt : maxd;
    for (int i = 0; i < shown; i++) {
        struct ntos_rect d = ntos_rect_make(kf.x + 12 + i * 12, kf.y + kf.h / 2 - 3, 6, 6);
        ntos_round_rect(gc, &d, 3, th->text, 0);
    }
    if (cnt == 0 && g->conf.key[0])
        ntos_font_draw(gc, cap, kf.x + 12, kf.y + (kf.h - ntos_font_height(cap)) / 2, "A key is saved. Type to replace it.", -1, th->text_dim);
    else if (cnt == 0)
        ntos_font_draw(gc, cap, kf.x + 12, kf.y + (kf.h - ntos_font_height(cap)) / 2, "Paste your Anthropic API key", -1, th->text_disabled);
    if (g->focus == 2 && a->blink_on) {
        struct ntos_rect cr = ntos_rect_make(kf.x + 12 + shown * 12, kf.y + 8, 2, kf.h - 16);
        ntos_fill_rect(gc, &cr, th->text);
    }
    if (g->sheet_msg[0]) ntos_font_draw_ellipsis(gc, cap, s.x + 20, s.y + 256, g->sheet_msg, -1, s.w - 40, th->link);
    else ntos_font_draw_ellipsis(gc, cap, s.x + 20, s.y + 256, "Kept across restarts in plain text on the boot disk (/config).", -1, s.w - 40, th->text_dim);
    struct ntos_rect sv = sheet_btn(a, 0), cn = sheet_btn(a, 1);
    cn.x -= 0;
    app_button(a, gc, th, &sv, "Save", NTOS_UI_DEFAULT);
    cn.x = sv.x - 96;
    app_button(a, gc, th, &cn, "Cancel", 0);
}

static int sheet_event(struct app *a, const struct ntos_event *e)
{
    struct cg *g = G(a);
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        struct ntos_rect sv = sheet_btn(a, 0), cn = sheet_btn(a, 1);
        cn.x = sv.x - 96;
        if (ntos_rect_contains(&sv, e->x, e->y)) { save_sheet(a); return 1; }
        if (ntos_rect_contains(&cn, e->x, e->y)) { g->sheet = 0; te_set_text(&g->f_key, "", 0); return 1; }
        struct ntos_rect mf = sheet_field(a, 0), kf = sheet_field(a, 2);
        if (ntos_rect_contains(&mf, e->x, e->y)) { g->focus = 0; te_event(&g->f_model, e, a->now); return 1; }
        if (ntos_rect_contains(&kf, e->x, e->y)) { g->focus = 2; return 1; }
        for (int i = 0; i < 3; i++) { struct ntos_rect r = sheet_effort(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { g->effort = i; g->focus = 1; return 1; } }
        return 1;
    }
    if (e->type == NTOS_EV_KEY_DOWN) {
        if (e->key == KEY_ESC) { g->sheet = 0; te_set_text(&g->f_key, "", 0); return 1; }
        if (e->key == KEY_TAB) { g->focus = (g->focus + ((e->mods & NTOS_MOD_SHIFT) ? 2 : 1)) % 3; return 1; }
        if (e->key == KEY_ENTER || e->key == 0x58) { save_sheet(a); return 1; }
        if (g->focus == 1) {
            if (e->key == KEY_LEFT || e->key == KEY_RIGHT) g->effort = (g->effort + (e->key == KEY_RIGHT ? 1 : 2)) % 3;
            return 1;
        }
        if (g->focus == 0) te_event(&g->f_model, e, a->now);
        else {
            unsigned r = te_event(&g->f_key, e, a->now);
            if (r & TE_CHANGED) g->key_touched = 1;
        }
        return 1;
    }
    return 1;
}

/* ---- events ------------------------------------------------------------------------------------------------------- */
static int event(struct app *a, const struct ntos_event *e)
{
    struct cg *g = G(a);
    if (g->sheet) return sheet_event(a, e);
    struct ntos_rect tr = tr_rect(a);
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        struct ntos_rect nb = tb_rect(a, 0), sb = tb_rect(a, 1), snd = send_rect(a), ir = input_rect(a);
        if (ntos_rect_contains(&nb, e->x, e->y)) { new_chat(a); return 1; }
        if (ntos_rect_contains(&sb, e->x, e->y)) { open_sheet(a, NULL); return 1; }
        if (ntos_rect_contains(&snd, e->x, e->y)) { if (busy(g)) stop_now(a); else send_message(a); return 1; }
        if (ntos_rect_contains(&ir, e->x, e->y)) { te_event(&g->input, e, a->now); return 1; }
        if (ntos_rect_contains(&tr, e->x, e->y)) {
            walk(a, NULL, app_theme(a));
            if (g->awaiting >= 0) {
                struct cg_item *ap = &g->items[g->awaiting];
                if (ap->decision == DEC_NONE) {
                    for (int i = 0; i < 3; i++) if (ntos_rect_contains(&ap->b[i], e->x, e->y)) { decide(a, i == 0 ? DEC_ALLOW : i == 1 ? DEC_DENY : DEC_ALWAYS); return 1; }
                }
            }
            int cy = e->y - tr.y + g->scroll;
            for (int i = 0; i < g->n; i++) {
                struct cg_item *it = &g->items[i];
                if ((it->kind == IT_THINK || it->kind == IT_TOOL) && cy >= it->y && cy < it->y + it->h) {
                    it->expanded = !it->expanded;
                    it->h_w = -1;
                    return 1;
                }
            }
        }
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_WHEEL && ntos_rect_contains(&tr, e->x, e->y)) {
        g->follow = 0;
        g->scroll -= e->wheel * 48;
        int mx = g->content_h - g->view_h;
        if (g->scroll >= mx) { g->scroll = mx > 0 ? mx : 0; g->follow = 1; }
        if (g->scroll < 0) g->scroll = 0;
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_DOWN || e->type == NTOS_EV_MOUSE_UP || e->type == NTOS_EV_MOUSE_MOVE) {
        if (g->input_ok) te_event(&g->input, e, a->now);
        return 0;
    }
    if (e->type == NTOS_EV_KEY_DOWN) {
        if (g->awaiting >= 0 && g->items[g->awaiting].decision == DEC_NONE) {
            if (e->codepoint == 'y' || e->codepoint == 'Y') { decide(a, DEC_ALLOW); return 1; }
            if (e->codepoint == 'n' || e->codepoint == 'N') { decide(a, DEC_DENY); return 1; }
            if (e->codepoint == 'a' || e->codepoint == 'A') { decide(a, DEC_ALWAYS); return 1; }
        }
        if (e->key == KEY_ESC) { stop_now(a); return 1; }
        if (e->key == KEY_PGUP || e->key == KEY_PGDN) {
            g->follow = 0;
            g->scroll += (e->key == KEY_PGDN ? 1 : -1) * (g->view_h - 40);
            int mx = g->content_h - g->view_h;
            if (g->scroll >= mx) { g->scroll = mx > 0 ? mx : 0; g->follow = 1; }
            if (g->scroll < 0) g->scroll = 0;
            return 1;
        }
        if ((e->key == KEY_ENTER || e->key == 0x58) && !(e->mods & NTOS_MOD_SHIFT)) { send_message(a); return 1; }
        te_event(&g->input, e, a->now);
        return 1;
    }
    if (e->type == NTOS_EV_KEY_UP) { te_event(&g->input, e, a->now); return 1; }
    return 0;
}

/* ---- lifecycle ---------------------------------------------------------------------------------------------------- */
static int init(struct app *a, const char *arg)
{
    struct cg *g = G(a);
    (void)arg;
    if (!cg_backend) return -1;
    g->cur_assist = g->cur_think = -1; g->awaiting = -1; g->follow = 1;
    memset(&g->conf, 0, sizeof g->conf);
    app_copy(g->conf.model, sizeof g->conf.model, CL_DEFAULT_MODEL);
    app_copy(g->conf.effort, sizeof g->conf.effort, "medium");
    app_copy(g->conf.base, sizeof g->conf.base, "https://api.anthropic.com");
    if (cg_backend->conf_load) cg_backend->conf_load(cg_backend->ctx, &g->conf);
    te_init(&g->input, te_ra, a, a->env->clip, TE_WRAP);
    te_init(&g->f_model, te_ra, a, a->env->clip, TE_SINGLE);
    te_init(&g->f_key, te_ra, a, a->env->clip, TE_SINGLE);
    g->input_ok = 1;
    a->wants_blink = 1;
    if (!g->conf.key[0]) open_sheet(a, "Enter your Anthropic API key to start chatting.");
    return 0;
}

static void done(struct app *a)
{
    struct cg *g = G(a);
    items_free(a);
    cl_hist_free(&g->hist);
    cj_buf_free(&g->body);
    if (g->have_turn) cl_turn_free(&g->turn);
    for (int i = 0; i < g->nres; i++) app_free(a, g->res_own[i]);
    if (g->input_ok) { te_free(&g->input); te_free(&g->f_model); te_free(&g->f_key); }
    memset(g->conf.key, 0, sizeof g->conf.key);
}

const struct app_def app_claude = {
    .id = "claude-gui", .name = "Claude", .width = 760, .height = 560,
    .state_size = sizeof(struct cg), .nmenus = 0,
    .init = init, .done = done, .paint = paint, .event = event, .tick = tick,
};

/* ---- introspection for tests -------------------------------------------------------------------------------------- */
void cg_info(struct app *a, struct cg_info *o)
{
    struct cg *g = G(a);
    memset(o, 0, sizeof *o);
    o->nitems = g->n; o->busy = busy(g); o->awaiting = g->awaiting >= 0 && g->items[g->awaiting].decision == DEC_NONE;
    for (int i = 0; i < g->n; i++) { o->tool_cards += g->items[i].kind == IT_TOOL; o->thinking_rows += g->items[i].kind == IT_THINK; }
    o->auto_all = g->auto_all; o->sheet_open = g->sheet; o->last_status = g->last_status;
    app_copy(o->last_stop, sizeof o->last_stop, g->last_stop);
    if (o->awaiting) memcpy(o->approve, g->items[g->awaiting].b, sizeof o->approve);
    o->send = send_rect(a); o->settings = tb_rect(a, 1); o->newchat = tb_rect(a, 0);
    o->scroll = g->scroll; o->content_h = g->content_h; o->view_h = g->view_h;
}

size_t cg_transcript(struct app *a, char *out, size_t cap)
{
    struct cg *g = G(a);
    size_t n = 0;
    for (int i = 0; i < g->n && n + 1 < cap; i++) {
        const struct cg_item *it = &g->items[i];
        const char *parts[4] = { it->kind == IT_TOOL || it->kind == IT_APPROVE ? it->name : "", it->kind == IT_TOOL ? " " : "", it->text.p ? it->text.p : "", it->res.p ? it->res.p : "" };
        for (int k = 0; k < 4; k++) {
            size_t l = strlen(parts[k]);
            if (l > cap - 1 - n) l = cap - 1 - n;
            memcpy(out + n, parts[k], l);
            n += l;
        }
        if (n + 1 < cap) out[n++] = '\n';
    }
    out[n] = 0;
    return n;
}

int cg_item_pos(struct app *a, int i, int *kind, int *y, int *h)
{
    struct cg *g = G(a);
    if (i < 0 || i >= g->n) return 0;
    *kind = g->items[i].kind;
    *y = tr_rect(a).y + g->items[i].y - g->scroll;
    *h = g->items[i].h;
    return 1;
}
