/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Solitaire (the "Games" add-on): Klondike, the traditional patience game. Build the four foundations up from Ace to
 * King by suit; on the seven columns, cards go down in alternating colours and only a King may start an empty column.
 * Click the stock to turn a card (when it is empty, the waste goes back). Drag cards (a run from a column moves
 * together); double-click a card to send it to its foundation. F2 deals again. Cards and suits are drawn here.
 * Portable (host tests seed the deal). */
#include <string.h>
#include "../../gui/app/apps.h"

enum { P_STOCK, P_WASTE, P_FOUND, P_TAB = P_FOUND + 4, P_COUNT = P_TAB + 7 };
enum { C_NEW = 1 };
enum { S_PLAY, S_WON };

struct pile { uint8_t c[52], up[52]; int n; };
struct sol {
    struct pile p[P_COUNT];
    int state, moves;
    uint32_t rng;
    int drag, drag_from, drag_i, drag_x, drag_y, grab_dx, grab_dy;   /* a held run: pile, first card, pointer, grab offset */
    int last_pile, last_i; uint64_t last_ms;                         /* for double-click */
    uint64_t t0, t_end;
};
#define SO(a) ((struct sol *)(a)->state)

static int rank(int c) { return c % 13; }                /* 0 = Ace .. 12 = King */
static int suit(int c) { return c / 13; }                /* 0 spades, 1 hearts, 2 diamonds, 3 clubs */
static int red(int c) { return suit(c) == 1 || suit(c) == 2; }
static uint32_t rnd(struct sol *s) { uint32_t x = s->rng; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return s->rng = x ? x : 0x9E3779B9u; }
static void slog(struct app *a, const char *m) { if (a->env->log) a->env->log(a->env->ctx, m); }

static void deal(struct app *a)
{
    struct sol *s = SO(a);
    uint32_t seed = s->rng ? s->rng : (uint32_t)app_now(a) * 2654435761u + 7;
    memset(s, 0, sizeof *s);
    s->rng = seed;
    uint8_t deck[52];
    for (int i = 0; i < 52; i++) deck[i] = (uint8_t)i;
    for (int i = 51; i > 0; i--) { int j = (int)(rnd(s) % (uint32_t)(i + 1)); uint8_t t = deck[i]; deck[i] = deck[j]; deck[j] = t; }
    int k = 0;
    for (int col = 0; col < 7; col++)
        for (int r = 0; r <= col; r++) {
            struct pile *p = &s->p[P_TAB + col];
            p->c[p->n] = deck[k++]; p->up[p->n] = r == col; p->n++;
        }
    while (k < 52) { struct pile *p = &s->p[P_STOCK]; p->c[p->n] = deck[k++]; p->up[p->n] = 0; p->n++; }
    s->drag = 0; s->last_pile = -1;
    s->t0 = app_now(a);
    app_invalidate(a);
}

/* ---- rules -------------------------------------------------------------------------------------------------------- */
static int can_take(const struct sol *s, int from, int i)
{
    const struct pile *p = &s->p[from];
    if (from == P_STOCK || i < 0 || i >= p->n || !p->up[i]) return 0;
    if (from < P_TAB) return i == p->n - 1;                             /* waste, foundation: the top card only */
    for (int k = i + 1; k < p->n; k++)                                  /* a column: a proper run */
        if (red(p->c[k]) == red(p->c[k - 1]) || rank(p->c[k]) + 1 != rank(p->c[k - 1])) return 0;
    return 1;
}

static int can_put(const struct sol *s, int from, int i, int to)
{
    const struct pile *src = &s->p[from], *dst = &s->p[to];
    int c = src->c[i], count = src->n - i;
    if (to == from || to == P_STOCK || to == P_WASTE) return 0;
    if (to >= P_FOUND && to < P_TAB) {
        if (count != 1) return 0;
        if (!dst->n) return rank(c) == 0;
        return suit(dst->c[dst->n - 1]) == suit(c) && rank(dst->c[dst->n - 1]) + 1 == rank(c);
    }
    if (!dst->n) return rank(c) == 12;
    int t = dst->c[dst->n - 1];
    return dst->up[dst->n - 1] && red(t) != red(c) && rank(t) == rank(c) + 1;
}

static void check_won(struct app *a)
{
    struct sol *s = SO(a);
    for (int f = 0; f < 4; f++) if (s->p[P_FOUND + f].n != 13) return;
    s->state = S_WON; s->t_end = app_now(a);
    slog(a, "NTOS: solitaire: won");
}

/* move the run from[i..] onto to; 1 if done */
static int move(struct app *a, int from, int i, int to)
{
    struct sol *s = SO(a);
    if (s->state != S_PLAY || !can_take(s, from, i) || !can_put(s, from, i, to)) return 0;
    struct pile *src = &s->p[from], *dst = &s->p[to];
    for (int k = i; k < src->n; k++) { dst->c[dst->n] = src->c[k]; dst->up[dst->n] = 1; dst->n++; }
    src->n = i;
    if (from >= P_TAB && src->n && !src->up[src->n - 1]) src->up[src->n - 1] = 1;   /* turn the card underneath */
    s->moves++;
    check_won(a);
    app_invalidate(a);
    return 1;
}

static void stock_click(struct app *a)
{
    struct sol *s = SO(a);
    struct pile *st = &s->p[P_STOCK], *w = &s->p[P_WASTE];
    if (s->state != S_PLAY) return;
    if (st->n) { w->c[w->n] = st->c[--st->n]; w->up[w->n] = 1; w->n++; }
    else while (w->n) { st->c[st->n] = w->c[--w->n]; st->up[st->n] = 0; st->n++; }    /* the waste goes back, face down */
    s->moves++;
    app_invalidate(a);
}

static int to_foundation(struct app *a, int from, int i)
{
    for (int f = 0; f < 4; f++) if (move(a, from, i, P_FOUND + f)) return 1;
    return 0;
}

/* ---- layout ------------------------------------------------------------------------------------------------------- */
#define GAP 10
#define BAR_H 28
static int card_w(struct app *a) { int w = (a->content.w - 8 * GAP) / 7; return w > 90 ? 90 : w < 30 ? 30 : w; }
static int card_h(struct app *a) { return card_w(a) * 7 / 5; }
static int left_x(struct app *a) { return a->content.x + (a->content.w - 7 * card_w(a) - 6 * GAP) / 2; }
static int col_x(struct app *a, int col) { return left_x(a) + col * (card_w(a) + GAP); }
static int top_y(struct app *a) { return a->content.y + BAR_H + 6; }
static int tab_y(struct app *a) { return top_y(a) + card_h(a) + 16; }

static struct ntos_rect pile_rect(struct app *a, int p)                 /* where the pile's first card goes */
{
    int col = p == P_STOCK ? 0 : p == P_WASTE ? 1 : p < P_TAB ? 3 + (p - P_FOUND) : p - P_TAB;
    return ntos_rect_make(col_x(a, col), p < P_TAB ? top_y(a) : tab_y(a), card_w(a), card_h(a));
}

static struct ntos_rect card_rect(struct app *a, int p, int i)
{
    struct sol *s = SO(a);
    struct ntos_rect r = pile_rect(a, p);
    if (p >= P_TAB) {
        int down = card_h(a) / 10, upo = card_h(a) / 4;
        int room = a->content.y + a->content.h - 8 - r.h - r.y, need = 0;   /* squeeze long columns to fit */
        for (int k = 0; k < s->p[p].n - 1; k++) need += s->p[p].up[k] ? upo : down;
        int num = need > room && need > 0 ? room : need, den = need > 0 ? need : 1;
        int y = 0;
        for (int k = 0; k < i; k++) y += (s->p[p].up[k] ? upo : down);
        r.y += need > room ? y * num / den : y;
    }
    return r;
}

static int hit(struct app *a, int x, int y, int *pile, int *idx)        /* the topmost card (or empty pile) under x, y */
{
    struct sol *s = SO(a);
    for (int p = 0; p < P_COUNT; p++) {
        for (int i = s->p[p].n - 1; i >= 0; i--) {
            if (p < P_TAB && i != s->p[p].n - 1) break;                  /* only the top of the upper piles */
            struct ntos_rect r = card_rect(a, p, i);
            if (ntos_rect_contains(&r, x, y)) { *pile = p; *idx = i; return 1; }
        }
        struct ntos_rect r = pile_rect(a, p);
        if (!s->p[p].n && ntos_rect_contains(&r, x, y)) { *pile = p; *idx = -1; return 1; }
    }
    return 0;
}

/* ---- painting ----------------------------------------------------------------------------------------------------- */
static void disc(struct ntos_gc *gc, int cx, int cy, int r, ntos_color c)
{
    struct ntos_rect d = ntos_rect_make(cx - r, cy - r, 2 * r, 2 * r);
    ntos_round_rect(gc, &d, r, c, 0);
}

static void tri(struct ntos_gc *gc, int cx, int top, int h, int half, int down, ntos_color c)   /* a filled triangle, apex up or down */
{
    for (int k = 0; k < h; k++) {
        int w = half * (down ? h - k : k + 1) / h;
        struct ntos_rect l = ntos_rect_make(cx - w, top + k, 2 * w, 1);
        ntos_fill_rect(gc, &l, c);
    }
}

static void pip(struct ntos_gc *gc, int st, int cx, int cy, int sz, ntos_color c)   /* a suit symbol about sz px tall */
{
    int r = sz / 4 > 1 ? sz / 4 : 1;
    switch (st) {
    case 1:                                                             /* heart */
        disc(gc, cx - r, cy - r / 2, r, c); disc(gc, cx + r, cy - r / 2, r, c);
        tri(gc, cx, cy - r / 2, sz / 2 + r / 2, 2 * r, 1, c);
        break;
    case 2:                                                             /* diamond */
        tri(gc, cx, cy - sz / 2, sz / 2, sz * 3 / 8, 0, c); tri(gc, cx, cy, sz / 2, sz * 3 / 8, 1, c);
        break;
    case 0:                                                             /* spade */
        tri(gc, cx, cy - sz / 2, sz / 2 + r / 2, 2 * r, 0, c);
        disc(gc, cx - r, cy + r / 3, r, c); disc(gc, cx + r, cy + r / 3, r, c);
        { struct ntos_rect st2 = ntos_rect_make(cx - 1, cy, 2, sz / 2); ntos_fill_rect(gc, &st2, c); }
        break;
    default:                                                            /* club */
        disc(gc, cx, cy - r, r, c); disc(gc, cx - r - 1, cy + r / 2, r, c); disc(gc, cx + r + 1, cy + r / 2, r, c);
        { struct ntos_rect st2 = ntos_rect_make(cx - 1, cy, 2, sz / 2); ntos_fill_rect(gc, &st2, c); }
        break;
    }
}

static void draw_card(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, struct ntos_rect r, int c, int up)
{
    (void)a;
    if (!up) {
        ntos_round_rect(gc, &r, 6, th->accent, th->border);
        struct ntos_rect in = ntos_rect_inset(r, 5);
        ntos_round_rect(gc, &in, 4, th->accent_hover, 0);
        return;
    }
    ntos_round_rect(gc, &r, 6, th->surface, th->border);
    static const char *const R[13] = { "A", "2", "3", "4", "5", "6", "7", "8", "9", "10", "J", "Q", "K" };
    ntos_color col = red(c) ? th->danger : th->text;
    const struct ntos_font *f = ntos_font_get(r.w >= 60 ? NTOS_FONT_TITLE : NTOS_FONT_CAPTION);
    ntos_font_draw(gc, f, r.x + 5, r.y + 3, R[rank(c)], -1, col);
    int small = r.w / 6;
    pip(gc, suit(c), r.x + r.w - 6 - small / 2, r.y + 4 + small / 2, small, col);
    pip(gc, suit(c), r.x + r.w / 2, r.y + r.h / 2 + r.h / 10, r.w * 2 / 5, col);
}

static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct sol *s = SO(a);
    ntos_fill_rect(gc, &a->content, th->surface_alt);
    const struct ntos_font *body = ntos_font_get(NTOS_FONT_BODY);
    char t[64] = "Moves: ";
    app_cat_u(t, sizeof t, (unsigned)s->moves);
    uint64_t secs = ((s->state == S_WON ? s->t_end : app_now(a)) - s->t0) / 1000;
    app_cat(t, sizeof t, "    Time: ");
    app_cat_u(t, sizeof t, (unsigned)(secs / 60));
    app_cat(t, sizeof t, secs % 60 < 10 ? ":0" : ":");
    app_cat_u(t, sizeof t, (unsigned)(secs % 60));
    ntos_font_draw(gc, body, a->content.x + 12, a->content.y + 6, t, -1, th->text);
    if (s->state == S_WON) {
        const char *w = "You won! F2 deals again";
        ntos_font_draw(gc, body, a->content.x + a->content.w - 12 - ntos_font_width(body, w, -1), a->content.y + 6, w, -1, th->accent);
    }
    for (int p = 0; p < P_COUNT; p++) {                                  /* empty places */
        struct ntos_rect r = pile_rect(a, p);
        ntos_round_rect(gc, &r, 6, 0, th->border);
        if (p >= P_FOUND && p < P_TAB) pip(gc, p - P_FOUND, r.x + r.w / 2, r.y + r.h / 2, r.w / 3, th->border);
    }
    for (int p = 0; p < P_COUNT; p++) {
        const struct pile *pl = &s->p[p];
        int first = p < P_TAB ? (pl->n > 2 ? pl->n - 2 : 0) : 0;          /* upper piles: the top card (and one under it) */
        for (int i = first; i < pl->n; i++) {
            if (s->drag && p == s->drag_from && i >= s->drag_i) break;
            draw_card(a, gc, th, p < P_TAB ? pile_rect(a, p) : card_rect(a, p, i), pl->c[i], pl->up[i]);
        }
    }
    if (s->drag) {                                                       /* the held run follows the pointer */
        const struct pile *pl = &s->p[s->drag_from];
        int upo = card_h(a) / 4;
        for (int i = s->drag_i; i < pl->n; i++) {
            struct ntos_rect r = ntos_rect_make(s->drag_x - s->grab_dx, s->drag_y - s->grab_dy + (i - s->drag_i) * upo, card_w(a), card_h(a));
            draw_card(a, gc, th, r, pl->c[i], 1);
        }
    }
}

/* ---- input -------------------------------------------------------------------------------------------------------- */
static int event(struct app *a, const struct ntos_event *e)
{
    struct sol *s = SO(a);
    int p, i;
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        if (!hit(a, e->x, e->y, &p, &i)) return 0;
        if (p == P_STOCK) { stock_click(a); return 1; }
        int dbl = p == s->last_pile && i == s->last_i && a->now - s->last_ms <= (uint64_t)a->dbl_ms;
        s->last_pile = p; s->last_i = i; s->last_ms = a->now;
        if (dbl && i >= 0 && i == s->p[p].n - 1 && to_foundation(a, p, i)) { s->last_pile = -1; return 1; }
        if (i >= 0 && can_take(s, p, i)) {
            struct ntos_rect r = card_rect(a, p, i);
            s->drag = 1; s->drag_from = p; s->drag_i = i;
            s->drag_x = e->x; s->drag_y = e->y; s->grab_dx = e->x - r.x; s->grab_dy = e->y - r.y;
            app_invalidate(a);
        }
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_MOVE && s->drag) { s->drag_x = e->x; s->drag_y = e->y; app_invalidate(a); return 1; }
    if (e->type == NTOS_EV_MOUSE_UP && e->button == NTOS_BTN_LEFT && s->drag) {
        s->drag = 0;
        int cx = e->x - s->grab_dx + card_w(a) / 2, cy = e->y - s->grab_dy + card_h(a) / 3;   /* the held card's middle */
        int done = 0;
        for (int to = P_FOUND; to < P_COUNT && !done; to++) {
            struct ntos_rect r = pile_rect(a, to);
            if (to >= P_TAB) { r.h = a->content.y + a->content.h - r.y; }                    /* a whole column */
            r = ntos_rect_inset(r, -GAP / 2);
            if (ntos_rect_contains(&r, cx, cy)) done = move(a, s->drag_from, s->drag_i, to);
        }
        app_invalidate(a);
        return 1;
    }
    return 0;
}

static void command(struct app *a, int cmd) { if (cmd == C_NEW) { SO(a)->rng = 0; deal(a); } }

static void tick(struct app *a, uint64_t now)
{
    static uint64_t last;
    if (SO(a)->state == S_PLAY && now / 1000 != last / 1000) app_invalidate(a);   /* the clock */
    last = now;
}

static int init(struct app *a, const char *arg) { (void)arg; deal(a); slog(a, "NTOS: solitaire: started"); return 0; }

static const struct app_menu_item game_items[] = { { "New game", "F2", C_NEW, 0x3B, 0 } };
static const struct app_menu menus[] = { { "Game", game_items, 1 } };

/* for the host tests */
void sol_seed(struct app *a, uint32_t seed) { SO(a)->rng = seed ? seed : 1; deal(a); }
int  sol_pile(struct app *a, int p, uint8_t *cards, uint8_t *up)
{
    struct sol *s = SO(a);
    if (cards) memcpy(cards, s->p[p].c, (size_t)s->p[p].n);
    if (up) memcpy(up, s->p[p].up, (size_t)s->p[p].n);
    return s->p[p].n;
}
int  sol_move(struct app *a, int from, int i, int to) { return move(a, from, i, to); }
void sol_stock(struct app *a) { stock_click(a); }
void sol_card_center(struct app *a, int p, int i, int *x, int *y)
{
    struct ntos_rect r = i < 0 || p < P_TAB ? pile_rect(a, p) : card_rect(a, p, i);
    *x = r.x + r.w / 2; *y = r.y + (p >= P_TAB && i >= 0 && i < SO(a)->p[p].n - 1 ? 6 : r.h / 2);
}
int  sol_state(struct app *a, int *moves) { if (moves) *moves = SO(a)->moves; return SO(a)->state; }
void sol_set(struct app *a, int p, const uint8_t *cards, const uint8_t *up, int n)       /* arrange a position */
{
    struct sol *s = SO(a);
    memcpy(s->p[p].c, cards, (size_t)n); memcpy(s->p[p].up, up, (size_t)n); s->p[p].n = n;
}

const struct app_def app_solitaire = {
    .id = "solitaire", .name = "Solitaire", .width = 640, .height = 520,
    .state_size = sizeof(struct sol), .menus = menus, .nmenus = 1,
    .init = init, .paint = paint, .event = event, .command = command, .tick = tick,
};
