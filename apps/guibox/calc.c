/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Calculator: + - × ÷, percent, square root, square, 1/x, sign, backspace, keyboard input, Ctrl+C / Ctrl+V.
 * NTOS userspace has no floating point (-mgeneral-regs-only), so numbers are decimal: a 64-bit mantissa with up to 16
 * significant digits and a power-of-ten exponent. That also means 0.1 + 0.2 is exactly 0.3, as people expect from a
 * calculator. It works like a pocket calculator: each operator applies the previous one (2 + 3 × 4 = 20); "=" again
 * repeats the last operation. */
#include <string.h>
#include "../../gui/app/apps.h"

/* ---- decimal numbers: value = m * 10^e, |m| < 10^16 after norm() -------------------------------------------------- */
struct dec { int64_t m; int e; };
#define LIM  10000000000000000LL                      /* 10^16: 16 significant digits */
#define EMAX 99

static int64_t iabs64(int64_t v) { return v < 0 ? -v : v; }

/* u128 helpers for exact products: four 32-bit limbs, most significant first */
static void mul128(uint64_t a, uint64_t b, uint32_t out[4])
{
    uint64_t al = (uint32_t)a, ah = a >> 32, bl = (uint32_t)b, bh = b >> 32;
    uint64_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    uint64_t mid = (ll >> 32) + (uint32_t)lh + (uint32_t)hl;
    uint64_t hi = hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
    out[0] = (uint32_t)(hi >> 32); out[1] = (uint32_t)hi; out[2] = (uint32_t)mid; out[3] = (uint32_t)ll;
}
static uint32_t div128(uint32_t x[4], uint32_t d)     /* x /= d; returns the remainder */
{
    uint64_t r = 0;
    for (int i = 0; i < 4; i++) { uint64_t cur = (r << 32) | x[i]; x[i] = (uint32_t)(cur / d); r = cur % d; }
    return (uint32_t)r;
}

static struct dec norm(struct dec v)
{
    if (!v.m) { v.e = 0; return v; }
    int neg = v.m < 0;
    uint64_t m = (uint64_t)iabs64(v.m);
    while (m >= (uint64_t)LIM) { uint64_t r = m % 10; m /= 10; if (r >= 5) m++; v.e++; }   /* round half up */
    while (m % 10 == 0) { m /= 10; v.e++; }                                                  /* no trailing zeros */
    v.m = neg ? -(int64_t)m : (int64_t)m;
    return v;
}

static struct dec d_add(struct dec a, struct dec b)
{
    if (!a.m) return b;
    if (!b.m) return a;
    if (a.e < b.e) { struct dec t = a; a = b; b = t; }                  /* a has the larger exponent */
    while (a.e > b.e && iabs64(a.m) < LIM) { a.m *= 10; a.e--; }       /* scale a up while it has room... */
    while (a.e > b.e) {                                                 /* ...then b down (its last digits do not count) */
        if (b.e < a.e - 20) return norm(a);
        int64_t q = b.m / 10, r = b.m % 10;
        if (r >= 5) q++; else if (r <= -5) q--;
        b.m = q; b.e++;
    }
    struct dec s = { a.m + b.m, a.e };                                  /* both below 10^17 in size: no overflow */
    return norm(s);
}
static struct dec d_neg(struct dec a) { a.m = -a.m; return a; }

static struct dec d_mul(struct dec a, struct dec b)
{
    uint32_t x[4];
    mul128((uint64_t)iabs64(a.m), (uint64_t)iabs64(b.m), x);
    int e = a.e + b.e, last = 0;
    while (x[0] || x[1] || ((uint64_t)x[2] << 32 | x[3]) >= (uint64_t)LIM) { last = (int)div128(x, 10); e++; }
    uint64_t m = (uint64_t)x[2] << 32 | x[3];
    if (last >= 5) m++;
    struct dec r = { (int64_t)m, e };
    if ((a.m < 0) != (b.m < 0)) r.m = -r.m;
    return norm(r);
}

static int d_div(struct dec a, struct dec b, struct dec *out)          /* -1: division by zero */
{
    if (!b.m) return -1;
    uint64_t n = (uint64_t)iabs64(a.m), d = (uint64_t)iabs64(b.m);
    uint64_t q = n / d, r = n % d;
    int e = a.e - b.e;
    while (q < (uint64_t)LIM / 10 && r) { q = q * 10 + (r * 10) / d; r = (r * 10) % d; e--; }   /* r < d < 10^16 */
    if (r && r * 2 >= d) q++;
    struct dec v = { (int64_t)q, e };
    if ((a.m < 0) != (b.m < 0)) v.m = -v.m;
    *out = norm(v);
    return 0;
}

static int d_cmp(struct dec a, struct dec b) { struct dec t = d_add(a, d_neg(b)); return t.m < 0 ? -1 : t.m > 0; }

static int d_sqrt(struct dec a, struct dec *out)                         /* Newton's method; -1 for a negative number */
{
    if (a.m < 0) return -1;
    if (!a.m) { *out = a; return 0; }
    int digits = 0;
    for (int64_t m = a.m; m; m /= 10) digits++;
    struct dec x = { 1, (a.e + digits) / 2 }, two = { 2, 0 };            /* a first guess of the right size */
    for (int i = 0; i < 60; i++) {
        struct dec q, nx;
        d_div(a, x, &q);
        d_div(d_add(x, q), two, &nx);
        if (!d_cmp(nx, x)) break;
        x = nx;
    }
    *out = x;
    return 0;
}

static int d_bad(struct dec v) { int dg = 0; for (int64_t m = v.m; m; m /= 10) dg++; return v.m && (v.e + dg - 1 > EMAX || v.e + dg - 1 < -EMAX); }

/* text: plain digits when the number fits in 16 digits, else 1.2345e+20 */
static void d_format(struct dec v, char *out, size_t cap)
{
    char dg[24]; int n = 0;
    if (cap < 2) { if (cap) out[0] = 0; return; }
    if (!v.m) { out[0] = '0'; out[1] = 0; return; }
    for (uint64_t m = (uint64_t)iabs64(v.m); m; m /= 10) dg[n++] = (char)('0' + m % 10);   /* reversed */
    char b[48]; int k = 0;
    if (v.m < 0) b[k++] = '-';
    int point = n + v.e;                                                 /* digits before the decimal point */
    if (point > 16 || point < -5) {                                      /* scientific */
        b[k++] = dg[n - 1];
        if (n > 1) { b[k++] = '.'; for (int i = n - 2; i >= 0; i--) b[k++] = dg[i]; }
        b[k++] = 'e';
        int x = point - 1;
        b[k++] = x < 0 ? '-' : '+';
        if (x < 0) x = -x;
        if (x >= 10) b[k++] = (char)('0' + x / 10);
        b[k++] = (char)('0' + x % 10);
    } else if (point <= 0) {
        b[k++] = '0'; b[k++] = '.';
        for (int i = 0; i < -point; i++) b[k++] = '0';
        for (int i = n - 1; i >= 0; i--) b[k++] = dg[i];
    } else {
        for (int i = 0; i < point; i++) {
            b[k++] = i < n ? dg[n - 1 - i] : '0';
            int left = point - 1 - i;
            if (left > 0 && left % 3 == 0) b[k++] = ',';                 /* thousands separator */
        }
        if (n > point) { b[k++] = '.'; for (int i = n - 1 - point; i >= 0; i--) b[k++] = dg[i]; }
    }
    b[k] = 0;
    size_t l = (size_t)k < cap - 1 ? (size_t)k : cap - 1;
    memcpy(out, b, l);
    out[l] = 0;
}

static struct dec d_parse(const char *s)                                /* "-12.5", digits only otherwise */
{
    struct dec v = { 0, 0 };
    int neg = 0, frac = 0, nd = 0;
    if (*s == '-') { neg = 1; s++; }
    for (; *s; s++) {
        if (*s == '.') { frac = 1; continue; }
        if (*s < '0' || *s > '9') continue;
        if (nd >= 16) { if (!frac) v.e++; continue; }
        v.m = v.m * 10 + (*s - '0');
        if (v.m) nd++;
        if (frac) v.e--;
    }
    if (neg) v.m = -v.m;
    return norm(v);
}

/* ---- calculator state ------------------------------------------------------------------------------------------- */
enum { K_NONE, K_ADD, K_SUB, K_MUL, K_DIV };
struct calc {
    char entry[24];          /* what is being typed ("" = showing val) */
    struct dec val;          /* the shown result */
    struct dec acc;          /* left operand of the pending operator */
    int op;                  /* pending operator */
    int last_op; struct dec last_rhs;   /* for "=" again */
    int fresh;               /* the next digit starts a new number */
    char expr[64];           /* the line above the display: "12 + " */
    const char *err;         /* "Cannot divide by zero" etc.: cleared by the next key */
    int pressed; uint64_t pressed_until;   /* key flash for keyboard input */
};
#define CA(a) ((struct calc *)(a)->state)

static const char *const OPS[] = { "", "+", "-", "\xC3\x97", "\xC3\xB7" };   /* × ÷ in UTF-8 */

static struct dec current(struct calc *c) { return c->entry[0] ? d_parse(c->entry) : c->val; }

static void show(struct calc *c, struct dec v)
{
    if (d_bad(v)) { c->err = "Overflow"; v.m = 0; v.e = 0; }
    c->val = v; c->entry[0] = 0; c->fresh = 1;
}

static int apply(struct calc *c, int op, struct dec l, struct dec r, struct dec *out)
{
    switch (op) {
    case K_ADD: *out = d_add(l, r); return 0;
    case K_SUB: *out = d_add(l, d_neg(r)); return 0;
    case K_MUL: *out = d_mul(l, r); return 0;
    case K_DIV: if (d_div(l, r, out) < 0) { c->err = "Cannot divide by zero"; return -1; } return 0;
    default: *out = r; return 0;
    }
}

static void clear_all(struct calc *c)
{
    memset(c, 0, sizeof *c);
    c->fresh = 1;
}

static void expr_set(struct calc *c, struct dec l, int op, const struct dec *r)
{
    char a[40];
    d_format(l, a, sizeof a);
    c->expr[0] = 0;
    app_cat(c->expr, sizeof c->expr, a);
    app_cat(c->expr, sizeof c->expr, " ");
    app_cat(c->expr, sizeof c->expr, OPS[op]);
    app_cat(c->expr, sizeof c->expr, " ");
    if (r) { d_format(*r, a, sizeof a); app_cat(c->expr, sizeof c->expr, a); app_cat(c->expr, sizeof c->expr, " ="); }
}

/* the calculator's keys: a 4 x 6 grid */
enum { B_PCT, B_SQRT, B_SQR, B_INV, B_CE, B_C, B_BACK, B_DIV, B_7, B_8, B_9, B_MUL, B_4, B_5, B_6, B_SUB,
       B_1, B_2, B_3, B_ADD, B_NEG, B_0, B_DOT, B_EQ, B_COUNT };
static const char *const LABEL[B_COUNT] = { "%", "sqrt", "x\xC2\xB2", "1/x", "CE", "C", "\xC2\xAB", "\xC3\xB7",
                                            "7", "8", "9", "\xC3\x97", "4", "5", "6", "-", "1", "2", "3", "+",
                                            "+/-", "0", ".", "=" };

static void digit(struct calc *c, char ch)
{
    if (c->fresh) { c->entry[0] = 0; c->fresh = 0; }
    size_t n = strlen(c->entry);
    int nd = 0, dot = 0;
    for (size_t i = 0; i < n; i++) { if (c->entry[i] >= '0' && c->entry[i] <= '9') nd++; if (c->entry[i] == '.') dot = 1; }
    if (ch == '.') {
        if (dot) return;
        if (!n || (n == 1 && c->entry[0] == '-')) { app_cat(c->entry, sizeof c->entry, "0"); n = strlen(c->entry); }
    } else if (nd >= 16) return;
    if (ch != '.' && n == 1 && c->entry[0] == '0') n = 0;               /* no leading zeros */
    if (ch != '.' && n == 2 && c->entry[0] == '-' && c->entry[1] == '0') n = 1;
    if (n + 1 < sizeof c->entry) { c->entry[n] = ch; c->entry[n + 1] = 0; }
}

static void press(struct app *a, int b)
{
    struct calc *c = CA(a);
    if (c->err) { int keep = b == B_C || b == B_CE || (b >= B_7 && b != B_DIV && b != B_MUL && b != B_SUB && b != B_ADD && b != B_EQ && b != B_NEG); clear_all(c); if (!keep) { app_invalidate(a); return; } }
    struct dec cur = current(c), r;
    switch (b) {
    case B_0: case B_1: case B_2: case B_3: case B_4: case B_5: case B_6: case B_7: case B_8: case B_9: {
        static const char D[B_COUNT] = { [B_0] = '0', [B_1] = '1', [B_2] = '2', [B_3] = '3', [B_4] = '4', [B_5] = '5',
                                         [B_6] = '6', [B_7] = '7', [B_8] = '8', [B_9] = '9' };
        if (c->last_op && !c->op && c->fresh) c->expr[0] = 0, c->last_op = 0;   /* a new calculation after "=" */
        digit(c, D[b]);
        break;
    }
    case B_DOT: digit(c, '.'); break;
    case B_BACK:
        if (!c->fresh && c->entry[0]) {
            size_t n = strlen(c->entry);
            c->entry[n - 1] = 0;
            if (!c->entry[0] || !strcmp(c->entry, "-")) { c->entry[0] = 0; c->val.m = 0; c->val.e = 0; c->fresh = 1; }
        }
        break;
    case B_CE: c->entry[0] = 0; c->val.m = 0; c->val.e = 0; c->fresh = 1; break;
    case B_C: clear_all(c); break;
    case B_NEG:
        if (c->entry[0] && !c->fresh) {
            if (c->entry[0] == '-') memmove(c->entry, c->entry + 1, strlen(c->entry));
            else if (strlen(c->entry) + 1 < sizeof c->entry) { memmove(c->entry + 1, c->entry, strlen(c->entry) + 1); c->entry[0] = '-'; }
        } else show(c, d_neg(cur)), c->fresh = 1;
        break;
    case B_ADD: case B_SUB: case B_MUL: case B_DIV: {
        int op = b == B_ADD ? K_ADD : b == B_SUB ? K_SUB : b == B_MUL ? K_MUL : K_DIV;
        if (c->op && !c->fresh) {                                        /* 2 + 3 + ...: work out 2 + 3 first */
            if (apply(c, c->op, c->acc, cur, &r) < 0) break;
            show(c, r);
            cur = r;
        }
        c->acc = cur; c->op = op; c->fresh = 1; c->last_op = 0;
        expr_set(c, cur, op, 0);
        break;
    }
    case B_EQ: {
        struct dec l, rhs;
        int op;
        if (c->op) { l = c->acc; rhs = cur; op = c->op; }
        else if (c->last_op) { l = cur; rhs = c->last_rhs; op = c->last_op; }   /* = again: repeat */
        else { c->expr[0] = 0; show(c, cur); break; }
        if (apply(c, op, l, rhs, &r) < 0) break;
        expr_set(c, l, op, &rhs);
        c->last_op = op; c->last_rhs = rhs; c->op = K_NONE;
        show(c, r);
        break;
    }
    case B_PCT: {                                                        /* 50 + 10% = 55; 50 × 10% = 5 */
        struct dec hundred = { 1, 2 }, p;
        d_div(cur, hundred, &p);
        if (c->op == K_ADD || c->op == K_SUB) p = d_mul(c->acc, p);
        show(c, p);
        c->fresh = 0;                                                    /* an operand, not a result */
        break;
    }
    case B_SQRT: if (d_sqrt(cur, &r) < 0) c->err = "Invalid input"; else show(c, r); break;
    case B_SQR: show(c, d_mul(cur, cur)); break;
    case B_INV: { struct dec one = { 1, 0 }; if (d_div(one, cur, &r) < 0) c->err = "Cannot divide by zero"; else show(c, r); break; }
    default: break;
    }
    app_invalidate(a);
}

/* ---- layout and painting ---------------------------------------------------------------------------------------- */
#define PAD 8
#define DISP_H 84

static struct ntos_rect key_rect(struct app *a, int b)
{
    struct ntos_rect m = a->content;
    int gw = m.w - 2 * PAD, gh = m.h - DISP_H - 2 * PAD;
    int col = b % 4, row = b / 4, kw = (gw - 3 * 4) / 4, kh = (gh - 5 * 4) / 6;
    return ntos_rect_make(m.x + PAD + col * (kw + 4), m.y + DISP_H + PAD + row * (kh + 4), kw, kh);
}

static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct calc *c = CA(a);
    struct ntos_rect m = a->content;
    ntos_fill_rect(gc, &m, th->bg);
    const struct ntos_font *big = ntos_font_get(NTOS_FONT_HEADING), *cap = ntos_font_get(NTOS_FONT_CAPTION);
    char txt[48];
    if (c->err) { txt[0] = 0; app_cat(txt, sizeof txt, c->err); }
    else if (c->entry[0]) {                                              /* typed: show it as typed, with separators */
        struct dec v = d_parse(c->entry);
        const char *dot = strchr(c->entry, '.');
        d_format(v, txt, sizeof txt);
        if (dot) {                                                       /* keep "12." and "0.50" while typing */
            char *td = strchr(txt, '.');
            if (td) *td = 0;
            if (c->entry[0] == '-' && !v.m) { txt[0] = 0; app_cat(txt, sizeof txt, "-0"); }
            app_cat(txt, sizeof txt, dot);
        }
    } else d_format(c->val, txt, sizeof txt);
    int tw = ntos_font_width(big, txt, -1);
    ntos_font_draw(gc, cap, m.x + m.w - PAD - ntos_font_width(cap, c->expr, -1), m.y + 12, c->expr, -1, th->text_dim);
    ntos_font_draw(gc, big, m.x + m.w - PAD - tw, m.y + DISP_H - 40, txt, -1, th->text);
    for (int b = 0; b < B_COUNT; b++) {
        struct ntos_rect r = key_rect(a, b);
        uint32_t st = (c->pressed == b + 1 && a->now < c->pressed_until) ? NTOS_UI_PRESSED : 0;
        if (b == B_EQ) st |= NTOS_UI_DEFAULT;
        app_button(a, gc, th, &r, LABEL[b], st);
    }
}

/* ---- input ------------------------------------------------------------------------------------------------------ */
static void flash(struct app *a, int b) { struct calc *c = CA(a); c->pressed = b + 1; c->pressed_until = a->now + 120; press(a, b); }

static void copy_result(struct app *a)
{
    struct calc *c = CA(a);
    if (!a->env->clip || !a->env->clip->set) return;
    char t[48];
    d_format(current(c), t, sizeof t);
    size_t k = 0;
    for (size_t i = 0; t[i]; i++) if (t[i] != ',') t[k++] = t[i];      /* plain number for pasting elsewhere */
    t[k] = 0;
    a->env->clip->set(a->env->clip->ctx, t, k);
}

static void paste(struct app *a)
{
    struct calc *c = CA(a);
    if (!a->env->clip || !a->env->clip->get) return;
    char t[40];
    size_t n = a->env->clip->get(a->env->clip->ctx, t, sizeof t - 1);
    if (n >= sizeof t) n = sizeof t - 1;
    t[n] = 0;
    int ok = 0;
    for (size_t i = 0; t[i]; i++) if (t[i] >= '0' && t[i] <= '9') ok = 1;
    if (!ok) return;
    c->err = 0;
    show(c, d_parse(t));
    c->fresh = 0;
    app_invalidate(a);
}

static int event(struct app *a, const struct ntos_event *e)
{
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        for (int b = 0; b < B_COUNT; b++) { struct ntos_rect r = key_rect(a, b); if (ntos_rect_contains(&r, e->x, e->y)) { press(a, b); return 1; } }
        return 0;
    }
    if (e->type == NTOS_EV_MOUSE_MOVE) { app_invalidate(a); return 0; }
    if (e->type != NTOS_EV_KEY_DOWN) return 0;
    if (e->mods & NTOS_MOD_CTRL) {
        uint32_t ch = e->codepoint | 0x20;
        if (e->key == 0x06 || ch == 'c') { copy_result(a); return 1; }
        if (e->key == 0x19 || ch == 'v') { paste(a); return 1; }
        return 0;
    }
    switch (e->key) {
    case 0x28: case 0x58: flash(a, B_EQ); return 1;                    /* Enter, keypad Enter */
    case 0x2A: flash(a, B_BACK); return 1;                             /* Backspace */
    case 0x29: flash(a, B_C); return 1;                                /* Escape */
    case 0x4C: flash(a, B_CE); return 1;                               /* Delete */
    default: break;
    }
    switch (e->codepoint) {
    case '0': flash(a, B_0); return 1;  case '1': flash(a, B_1); return 1;  case '2': flash(a, B_2); return 1;
    case '3': flash(a, B_3); return 1;  case '4': flash(a, B_4); return 1;  case '5': flash(a, B_5); return 1;
    case '6': flash(a, B_6); return 1;  case '7': flash(a, B_7); return 1;  case '8': flash(a, B_8); return 1;
    case '9': flash(a, B_9); return 1;
    case '.': case ',': flash(a, B_DOT); return 1;
    case '+': flash(a, B_ADD); return 1;
    case '-': flash(a, B_SUB); return 1;
    case '*': case 'x': case 0xD7: flash(a, B_MUL); return 1;
    case '/': case 0xF7: flash(a, B_DIV); return 1;
    case '=': flash(a, B_EQ); return 1;
    case '%': flash(a, B_PCT); return 1;
    case 'r': flash(a, B_SQRT); return 1;
    default: return 0;
    }
}

static int init(struct app *a, const char *arg) { (void)arg; clear_all(CA(a)); return 0; }

static void tick(struct app *a, uint64_t now)
{
    struct calc *c = CA(a);
    if (c->pressed && now >= c->pressed_until) { c->pressed = 0; app_invalidate(a); }
}

/* for the host tests: what the display shows */
void calc_display(struct app *a, char *out, size_t cap)
{
    struct calc *c = CA(a);
    if (c->err) { size_t l = strlen(c->err) < cap - 1 ? strlen(c->err) : cap - 1; memcpy(out, c->err, l); out[l] = 0; return; }
    d_format(current(c), out, cap);
}

const struct app_def app_calc = {
    .id = "calc", .name = "Calculator", .width = 320, .height = 460,
    .state_size = sizeof(struct calc),
    .init = init, .paint = paint, .event = event, .tick = tick,
};
