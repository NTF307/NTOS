/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Blocks (the "Games" add-on): pieces of four squares fall into a 10 x 20 well; move them with Left/Right (A/D),
 * turn them with Up/X (clockwise) or Z (the other way), Down drops one row, Space drops all the way. A full row
 * disappears. Every 10 rows the level goes up and pieces fall faster. P pauses, F2 starts again. The best score is
 * kept in /config/blocks.conf. Our own design and drawing (colours from the theme). Portable: host tests drive it
 * with a fake clock. */
#include <string.h>
#include "../../gui/app/apps.h"

#define BW 10
#define BH 20
#define NPIECE 7
enum { C_NEW = 1, C_PAUSE };
enum { S_READY, S_PLAY, S_PAUSED, S_OVER };

/* each piece in its own n x n box, first rotation; the others are computed */
static const uint8_t PN[NPIECE] = { 4, 2, 3, 3, 3, 3, 3 };
static const int8_t PC[NPIECE][4][2] = {
    { {0,1}, {1,1}, {2,1}, {3,1} },        /* bar */
    { {0,0}, {1,0}, {0,1}, {1,1} },        /* square */
    { {1,0}, {0,1}, {1,1}, {2,1} },        /* tee */
    { {1,0}, {2,0}, {0,1}, {1,1} },        /* step right */
    { {0,0}, {1,0}, {1,1}, {2,1} },        /* step left */
    { {0,0}, {0,1}, {1,1}, {2,1} },        /* hook left */
    { {2,0}, {0,1}, {1,1}, {2,1} },        /* hook right */
};

struct blocks {
    uint8_t well[BH][BW];                  /* 0 empty, else piece + 1 */
    int piece, rot, px, py, next;
    uint8_t bag[NPIECE]; int nbag;
    int state, score, lines, level, best, new_best;
    uint64_t next_fall;
    uint32_t rng;
};
#define BS(a) ((struct blocks *)(a)->state)

static void blog(struct app *a, const char *m) { if (a->env->log) a->env->log(a->env->ctx, m); }
static uint32_t rnd(struct blocks *b) { uint32_t x = b->rng; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return b->rng = x ? x : 0x9E3779B9u; }

static void cell(int piece, int rot, int i, int *x, int *y)
{
    int cx = PC[piece][i][0], cy = PC[piece][i][1], n = PN[piece];
    for (int r = 0; r < (rot & 3); r++) { int t = cx; cx = n - 1 - cy; cy = t; }
    *x = cx; *y = cy;
}

static int fits(const struct blocks *b, int piece, int rot, int px, int py)
{
    for (int i = 0; i < 4; i++) {
        int x, y;
        cell(piece, rot, i, &x, &y);
        x += px; y += py;
        if (x < 0 || x >= BW || y >= BH) return 0;
        if (y >= 0 && b->well[y][x]) return 0;
    }
    return 1;
}

static int fall_ms(const struct blocks *b) { int ms = 800 - (b->level - 1) * 70; return ms < 80 ? 80 : ms; }

static int take_bag(struct blocks *b)               /* every piece once per seven, in a random order */
{
    if (!b->nbag) {
        for (int i = 0; i < NPIECE; i++) b->bag[i] = (uint8_t)i;
        for (int i = NPIECE - 1; i > 0; i--) { int j = (int)(rnd(b) % (uint32_t)(i + 1)); uint8_t t = b->bag[i]; b->bag[i] = b->bag[j]; b->bag[j] = t; }
        b->nbag = NPIECE;
    }
    return b->bag[--b->nbag];
}

static void best_load(struct app *a)
{
    char v[16];
    BS(a)->best = 0;
    if (a->env->pref_get && !a->env->pref_get(a->env->ctx, "blocks", "best", v, sizeof v)) {
        int n = 0;
        for (const char *p = v; *p >= '0' && *p <= '9' && n < 100000000; p++) n = n * 10 + (*p - '0');
        BS(a)->best = n;
    }
}

static void game_over(struct app *a)
{
    struct blocks *b = BS(a);
    b->state = S_OVER;
    if (b->score > b->best) {
        b->best = b->score; b->new_best = 1;
        if (a->env->pref_set) { char v[16] = ""; app_cat_u(v, sizeof v, (unsigned)b->score); a->env->pref_set(a->env->ctx, "blocks", "best", v); }
        blog(a, "NTOS: blocks: game over, new best score");
    } else blog(a, "NTOS: blocks: game over");
}

static void spawn(struct app *a)
{
    struct blocks *b = BS(a);
    b->piece = b->next; b->next = take_bag(b);
    b->rot = 0; b->px = (BW - PN[b->piece]) / 2; b->py = 0;
    if (!fits(b, b->piece, b->rot, b->px, b->py)) game_over(a);
}

static void new_game(struct app *a)
{
    struct blocks *b = BS(a);
    uint32_t seed = b->rng ? b->rng : (uint32_t)app_now(a) * 2654435761u + 1;
    memset(b, 0, sizeof *b);
    b->rng = seed; b->level = 1;
    best_load(a);
    b->next = take_bag(b);
    spawn(a);
    b->state = S_READY;
    app_invalidate(a);
}

static void clear_rows(struct app *a)
{
    static const int PTS[5] = { 0, 100, 300, 500, 800 };
    struct blocks *b = BS(a);
    int n = 0;
    for (int y = BH - 1; y >= 0; y--) {
        int full = 1;
        for (int x = 0; x < BW; x++) if (!b->well[y][x]) { full = 0; break; }
        if (!full) continue;
        memmove(&b->well[1][0], &b->well[0][0], (size_t)y * BW);
        memset(&b->well[0][0], 0, BW);
        n++; y++;                                        /* look at the same row again: the one above moved in */
    }
    if (!n) return;
    b->score += PTS[n] * b->level;
    b->lines += n;
    int lv = 1 + b->lines / 10;
    if (lv != b->level) { b->level = lv; blog(a, "NTOS: blocks: level up"); }
}

static void lock_piece(struct app *a)
{
    struct blocks *b = BS(a);
    for (int i = 0; i < 4; i++) {
        int x, y;
        cell(b->piece, b->rot, i, &x, &y);
        x += b->px; y += b->py;
        if (y < 0) { game_over(a); return; }             /* stuck above the top */
        b->well[y][x] = (uint8_t)(b->piece + 1);
    }
    clear_rows(a);
    spawn(a);
}

static int move(struct blocks *b, int dx, int dy)
{
    if (!fits(b, b->piece, b->rot, b->px + dx, b->py + dy)) return 0;
    b->px += dx; b->py += dy;
    return 1;
}

static void turn(struct blocks *b, int dir)            /* dir 1 clockwise, 3 the other way; a few nudges off walls */
{
    static const int8_t KICK[][2] = { {0,0}, {-1,0}, {1,0}, {-2,0}, {2,0}, {0,-1} };
    int r = (b->rot + dir) & 3;
    for (unsigned k = 0; k < sizeof KICK / sizeof KICK[0]; k++)
        if (fits(b, b->piece, r, b->px + KICK[k][0], b->py + KICK[k][1])) { b->rot = r; b->px += KICK[k][0]; b->py += KICK[k][1]; return; }
}

static int drop_rows(const struct blocks *b)
{
    int d = 0;
    while (fits(b, b->piece, b->rot, b->px, b->py + d + 1)) d++;
    return d;
}

static void begin(struct app *a)
{
    struct blocks *b = BS(a);
    if (b->state == S_READY || b->state == S_PAUSED) { b->state = S_PLAY; b->next_fall = app_now(a) + (uint64_t)fall_ms(b); }
}

/* ---- painting --------------------------------------------------------------------------------------------------- */
#define SIDE_W 132
static int cell_px(struct app *a)
{
    int ch = (a->content.h - 24) / BH, cw = (a->content.w - SIDE_W - 36) / BW, c = ch < cw ? ch : cw;
    return c < 8 ? 8 : c;
}

static struct ntos_rect board_rect(struct app *a)
{
    int c = cell_px(a);
    return ntos_rect_make(a->content.x + 12, a->content.y + (a->content.h - c * BH) / 2, c * BW, c * BH);
}

static void draw_cell(struct ntos_gc *gc, const struct ntos_theme *th, int x, int y, int c, int piece)
{
    struct ntos_rect q = ntos_rect_make(x + 1, y + 1, c - 2, c - 2);
    ntos_round_rect(gc, &q, c / 6, th->count[piece % 8], 0);
}

static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct blocks *b = BS(a);
    ntos_fill_rect(gc, &a->content, th->bg);
    const struct ntos_font *body = ntos_font_get(NTOS_FONT_BODY);
    struct ntos_rect r = board_rect(a);
    int c = cell_px(a);
    ntos_fill_rect(gc, &r, th->surface_alt);
    struct ntos_rect ro = ntos_rect_inset(r, -1);
    ntos_rect_outline(gc, &ro, th->border);
    for (int y = 0; y < BH; y++)
        for (int x = 0; x < BW; x++)
            if (b->well[y][x]) draw_cell(gc, th, r.x + x * c, r.y + y * c, c, b->well[y][x] - 1);
    if (b->state != S_OVER) {
        int g = drop_rows(b);
        for (int i = 0; i < 4; i++) {                    /* where it will land */
            int x, y;
            cell(b->piece, b->rot, i, &x, &y);
            if (b->py + y + g < 0) continue;
            struct ntos_rect q = ntos_rect_make(r.x + (b->px + x) * c + 2, r.y + (b->py + y + g) * c + 2, c - 4, c - 4);
            ntos_rect_outline(gc, &q, th->text_dim);
        }
        for (int i = 0; i < 4; i++) {
            int x, y;
            cell(b->piece, b->rot, i, &x, &y);
            if (b->py + y >= 0) draw_cell(gc, th, r.x + (b->px + x) * c, r.y + (b->py + y) * c, c, b->piece);
        }
    }
    /* the side: next piece, score, rows, level, best */
    int sx = r.x + r.w + 20, sy = r.y, lh = ntos_font_height(body);
    ntos_font_draw(gc, body, sx, sy, "Next", -1, th->text_dim);
    struct ntos_rect nb = ntos_rect_make(sx, sy + lh + 6, 4 * c, 3 * c);
    ntos_fill_rect(gc, &nb, th->surface_alt);
    int n = PN[b->next], ox = nb.x + (nb.w - n * c) / 2, oy = nb.y + (nb.h - (n == 4 ? 2 : n) * c) / 2 - (n == 4 ? c : 0);
    for (int i = 0; i < 4; i++) { int x, y; cell(b->next, 0, i, &x, &y); draw_cell(gc, th, ox + x * c, oy + y * c, c, b->next); }
    static const char *const L[4] = { "Score", "Rows", "Level", "Best" };
    int v[4] = { b->score, b->lines, b->level, b->best };
    int y = nb.y + nb.h + 18;
    for (int i = 0; i < 4; i++) {
        char t[16] = "";
        app_cat_u(t, sizeof t, (unsigned)v[i]);
        ntos_font_draw(gc, body, sx, y, L[i], -1, th->text_dim);
        ntos_font_draw(gc, body, sx, y + lh + 2, t, -1, th->text);
        y += 2 * lh + 14;
    }
    const char *msg = b->state == S_READY ? "Press an arrow key" : b->state == S_PAUSED ? "Paused: press P"
                    : b->state == S_OVER ? (b->new_best ? "New best! F2 plays again" : "Game over: F2 plays again") : 0;
    if (msg) {
        int w = ntos_font_width(body, msg, -1) + 24, h = lh + 16;
        struct ntos_rect m = ntos_rect_make(r.x + (r.w - w) / 2, r.y + (r.h - h) / 2, w, h);
        ntos_round_rect(gc, &m, NTOS_CTRL_RADIUS, th->surface, th->border);
        ntos_font_draw(gc, body, m.x + 12, m.y + 8, msg, -1, th->text);
    }
}

/* ---- input ------------------------------------------------------------------------------------------------------ */
static void toggle_pause(struct app *a)
{
    struct blocks *b = BS(a);
    if (b->state == S_PLAY) b->state = S_PAUSED;
    else if (b->state == S_PAUSED) begin(a);
}

static int event(struct app *a, const struct ntos_event *e)
{
    struct blocks *b = BS(a);
    if (e->type != NTOS_EV_KEY_DOWN) return 0;
    if (e->key == 0x13) { toggle_pause(a); app_invalidate(a); return 1; }   /* P */
    if (b->state == S_OVER || b->state == S_PAUSED) return 0;
    switch (e->key) {
    case 0x50: case 0x04: begin(a); move(b, -1, 0); break;               /* Left, A */
    case 0x4F: case 0x07: begin(a); move(b, 1, 0); break;                /* Right, D */
    case 0x52: case 0x1A: case 0x1B: begin(a); turn(b, 1); break;        /* Up, W, X */
    case 0x1D: begin(a); turn(b, 3); break;                              /* Z */
    case 0x51: case 0x16:                                                /* Down, S: one row, a point */
        begin(a);
        if (move(b, 0, 1)) { b->score++; b->next_fall = app_now(a) + (uint64_t)fall_ms(b); }
        else { lock_piece(a); b->next_fall = app_now(a) + (uint64_t)fall_ms(b); }
        break;
    case 0x2C: {                                                         /* Space: all the way, two points a row */
        begin(a);
        int d = drop_rows(b);
        b->py += d; b->score += 2 * d;
        lock_piece(a);
        b->next_fall = app_now(a) + (uint64_t)fall_ms(b);
        break;
    }
    default: return 0;
    }
    app_invalidate(a);
    return 1;
}

static void command(struct app *a, int cmd)
{
    if (cmd == C_NEW) new_game(a);
    else if (cmd == C_PAUSE) { toggle_pause(a); app_invalidate(a); }
}

static void tick(struct app *a, uint64_t now)
{
    struct blocks *b = BS(a);
    if (b->state != S_PLAY || now < b->next_fall) return;
    if (!move(b, 0, 1)) lock_piece(a);                   /* resting since the last fall: it stays */
    b->next_fall = now + (uint64_t)fall_ms(b);
    app_invalidate(a);
}

static int init(struct app *a, const char *arg) { (void)arg; new_game(a); blog(a, "NTOS: blocks: started"); return 0; }

static const struct app_menu_item game_items[] = { { "New game", "F2", C_NEW, 0x3B, 0 }, { "Pause", "P", C_PAUSE, 0, 0 } };
static const struct app_menu menus[] = { { "Game", game_items, 2 } };

/* for the host tests */
void blocks_seed(struct app *a, uint32_t seed) { BS(a)->rng = seed ? seed : 1; new_game(a); }
void blocks_info(struct app *a, int *state, int *score, int *lines, int *level, int *piece, int *px, int *py, int *rot)
{
    struct blocks *b = BS(a);
    if (state) *state = b->state;
    if (score) *score = b->score;
    if (lines) *lines = b->lines;
    if (level) *level = b->level;
    if (piece) *piece = b->piece;
    if (px) *px = b->px;
    if (py) *py = b->py;
    if (rot) *rot = b->rot;
}
int  blocks_cell(struct app *a, int x, int y) { return x >= 0 && x < BW && y >= 0 && y < BH ? BS(a)->well[y][x] : -1; }
void blocks_set_cell(struct app *a, int x, int y, int v) { if (x >= 0 && x < BW && y >= 0 && y < BH) BS(a)->well[y][x] = (uint8_t)v; }
void blocks_set_piece(struct app *a, int piece, int rot, int px, int py) { struct blocks *b = BS(a); b->piece = piece % NPIECE; b->rot = rot & 3; b->px = px; b->py = py; }

const struct app_def app_blocks = {
    .id = "blocks", .name = "Blocks", .width = 400, .height = 520,
    .state_size = sizeof(struct blocks), .menus = menus, .nmenus = 1,
    .init = init, .paint = paint, .event = event, .command = command, .tick = tick,
};
