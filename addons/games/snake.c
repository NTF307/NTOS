/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Snake (the "Games" add-on): steer with the arrow keys or WASD, eat the dots, do not hit the walls or yourself.
 * Each dot makes the snake longer and a little faster. Space or P pauses, F2 starts again. The best score is kept in
 * /config/snake.conf. Our own design and drawing. Portable (host tests drive it with a fake clock). */
#include <string.h>
#include "../../gui/app/apps.h"

#define GW 24
#define GH 18
#define BAR_H 36
#define MAXLEN (GW * GH)
enum { C_NEW = 1, C_PAUSE };
enum { S_READY, S_PLAY, S_PAUSED, S_OVER };
enum { D_RIGHT, D_DOWN, D_LEFT, D_UP };
static const int DX[4] = { 1, 0, -1, 0 }, DY[4] = { 0, 1, 0, -1 };

struct snake {
    uint8_t x[MAXLEN], y[MAXLEN];          /* body, head first */
    int len, dir, state, score, best, new_best;
    int queue[2], nq;                      /* turns pressed between two steps */
    int food_x, food_y;
    uint64_t next;                         /* time of the next step */
    uint32_t rng;
};
#define SN(a) ((struct snake *)(a)->state)

static void slog(struct app *a, const char *m) { if (a->env->log) a->env->log(a->env->ctx, m); }

static uint32_t rnd(struct snake *s) { uint32_t x = s->rng; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return s->rng = x ? x : 0x9E3779B9u; }

static int step_ms(const struct snake *s) { int ms = 150 - s->score * 3; return ms < 60 ? 60 : ms; }

static int on_snake(const struct snake *s, int x, int y, int from)
{
    for (int i = from; i < s->len; i++) if (s->x[i] == x && s->y[i] == y) return 1;
    return 0;
}

static void place_food(struct snake *s)
{
    if (s->len >= MAXLEN) { s->food_x = s->food_y = -1; return; }
    int free_cells = MAXLEN - s->len, k = (int)(rnd(s) % (uint32_t)free_cells);
    for (int y = 0; y < GH; y++)
        for (int x = 0; x < GW; x++)
            if (!on_snake(s, x, y, 0) && k-- == 0) { s->food_x = x; s->food_y = y; return; }
}

static void best_load(struct app *a)
{
    char v[16];
    SN(a)->best = 0;
    if (a->env->pref_get && !a->env->pref_get(a->env->ctx, "snake", "best", v, sizeof v)) {
        int n = 0;
        for (const char *p = v; *p >= '0' && *p <= '9' && n < 100000; p++) n = n * 10 + (*p - '0');
        SN(a)->best = n;
    }
}

static void new_game(struct app *a)
{
    struct snake *s = SN(a);
    uint32_t seed = s->rng ? s->rng : (uint32_t)app_now(a) * 2654435761u + 1;
    memset(s, 0, sizeof *s);
    s->rng = seed;
    s->len = 4; s->dir = D_RIGHT;
    for (int i = 0; i < s->len; i++) { s->x[i] = (uint8_t)(GW / 3 - i); s->y[i] = GH / 2; }
    best_load(a);
    place_food(s);
    s->state = S_READY;
    app_invalidate(a);
}

static void game_over(struct app *a)
{
    struct snake *s = SN(a);
    s->state = S_OVER;
    if (s->score > s->best) {
        s->best = s->score; s->new_best = 1;
        if (a->env->pref_set) { char v[16] = ""; app_cat_u(v, sizeof v, (unsigned)s->score); a->env->pref_set(a->env->ctx, "snake", "best", v); }
        slog(a, "NTOS: snake: game over, new best score");
    } else slog(a, "NTOS: snake: game over");
}

static void step(struct app *a)
{
    struct snake *s = SN(a);
    if (s->nq) { s->dir = s->queue[0]; s->queue[0] = s->queue[1]; s->nq--; }
    int nx = s->x[0] + DX[s->dir], ny = s->y[0] + DY[s->dir];
    int eat = nx == s->food_x && ny == s->food_y;
    if (nx < 0 || ny < 0 || nx >= GW || ny >= GH) { game_over(a); return; }
    /* the tail moves away this step unless the snake grows, so following your own tail is allowed */
    for (int i = 0; i < s->len - (eat ? 0 : 1); i++)
        if (s->x[i] == nx && s->y[i] == ny) { game_over(a); return; }
    if (eat && s->len < MAXLEN) s->len++;
    for (int i = s->len - 1; i > 0; i--) { s->x[i] = s->x[i - 1]; s->y[i] = s->y[i - 1]; }
    s->x[0] = (uint8_t)nx; s->y[0] = (uint8_t)ny;
    if (eat) { s->score++; place_food(s); if (s->food_x < 0) game_over(a); }
}

static void turn(struct app *a, int d)
{
    struct snake *s = SN(a);
    if (s->state == S_OVER) return;
    if (s->state == S_READY || s->state == S_PAUSED) { s->state = S_PLAY; s->next = app_now(a) + (uint64_t)step_ms(s); }
    int last = s->nq ? s->queue[s->nq - 1] : s->dir;
    if (d == last || d == (last + 2) % 4 || s->nq >= 2) return;       /* no reversing into yourself */
    s->queue[s->nq++] = d;
}

/* ---- painting --------------------------------------------------------------------------------------------------- */
static int cell_px(struct app *a)
{
    int cw = (a->content.w - 16) / GW, ch = (a->content.h - BAR_H - 12) / GH, c = cw < ch ? cw : ch;
    return c < 6 ? 6 : c;
}

static struct ntos_rect board_rect(struct app *a)
{
    int c = cell_px(a);
    return ntos_rect_make(a->content.x + (a->content.w - c * GW) / 2, a->content.y + BAR_H, c * GW, c * GH);
}

static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct snake *s = SN(a);
    ntos_fill_rect(gc, &a->content, th->bg);
    const struct ntos_font *body = ntos_font_get(NTOS_FONT_BODY);
    char t[48] = "Score: ";
    app_cat_u(t, sizeof t, (unsigned)s->score);
    ntos_font_draw(gc, body, a->content.x + 12, a->content.y + 10, t, -1, th->text);
    char b[32] = "Best: ";
    app_cat_u(b, sizeof b, (unsigned)s->best);
    ntos_font_draw(gc, body, a->content.x + a->content.w - 12 - ntos_font_width(body, b, -1), a->content.y + 10, b, -1, th->text);
    struct ntos_rect r = board_rect(a);
    int c = cell_px(a);
    ntos_fill_rect(gc, &r, th->surface_alt);
    ntos_rect_outline(gc, &r, th->border);
    if (s->food_x >= 0) {
        struct ntos_rect f = ntos_rect_make(r.x + s->food_x * c + c / 4, r.y + s->food_y * c + c / 4, c - c / 2, c - c / 2);
        ntos_round_rect(gc, &f, c / 4, th->danger, 0);
    }
    for (int i = s->len - 1; i >= 0; i--) {
        struct ntos_rect q = ntos_rect_make(r.x + s->x[i] * c + 1, r.y + s->y[i] * c + 1, c - 2, c - 2);
        ntos_round_rect(gc, &q, i ? 2 : c / 3, i ? th->text : th->accent, 0);
    }
    const char *msg = s->state == S_READY ? "Press an arrow key to start" : s->state == S_PAUSED ? "Paused: press Space"
                    : s->state == S_OVER ? (s->new_best ? "New best score! F2 plays again" : "Game over: F2 plays again") : 0;
    if (msg) {
        int w = ntos_font_width(body, msg, -1) + 24, h = ntos_font_height(body) + 16;
        struct ntos_rect m = ntos_rect_make(r.x + (r.w - w) / 2, r.y + (r.h - h) / 2, w, h);
        ntos_round_rect(gc, &m, NTOS_CTRL_RADIUS, th->surface, th->border);
        ntos_font_draw(gc, body, m.x + 12, m.y + 8, msg, -1, th->text);
    }
}

/* ---- input ------------------------------------------------------------------------------------------------------ */
static int event(struct app *a, const struct ntos_event *e)
{
    struct snake *s = SN(a);
    if (e->type != NTOS_EV_KEY_DOWN) return 0;
    switch (e->key) {
    case 0x4F: case 0x07: turn(a, D_RIGHT); break;                    /* Right, D */
    case 0x50: case 0x04: turn(a, D_LEFT); break;                     /* Left, A */
    case 0x51: case 0x16: turn(a, D_DOWN); break;                     /* Down, S */
    case 0x52: case 0x1A: turn(a, D_UP); break;                       /* Up, W */
    case 0x2C: case 0x13:                                             /* Space, P */
        if (s->state == S_PLAY) s->state = S_PAUSED;
        else if (s->state == S_PAUSED) { s->state = S_PLAY; s->next = app_now(a) + (uint64_t)step_ms(s); }
        else return 0;
        break;
    default: return 0;
    }
    app_invalidate(a);
    return 1;
}

static void command(struct app *a, int cmd)
{
    struct snake *s = SN(a);
    if (cmd == C_NEW) new_game(a);
    else if (cmd == C_PAUSE) {
        if (s->state == S_PLAY) s->state = S_PAUSED;
        else if (s->state == S_PAUSED) { s->state = S_PLAY; s->next = app_now(a) + (uint64_t)step_ms(s); }
        app_invalidate(a);
    }
}

static void tick(struct app *a, uint64_t now)
{
    struct snake *s = SN(a);
    if (s->state != S_PLAY) return;
    int n = 0;
    while (s->state == S_PLAY && now >= s->next && n++ < 4) { step(a); s->next += (uint64_t)step_ms(s); }
    if (now >= s->next) s->next = now + (uint64_t)step_ms(s);         /* a long stall: do not race to catch up */
    app_invalidate(a);
}

static int init(struct app *a, const char *arg) { (void)arg; new_game(a); slog(a, "NTOS: snake: started"); return 0; }

static const struct app_menu_item game_items[] = { { "New game", "F2", C_NEW, 0x3B, 0 }, { "Pause", "P", C_PAUSE, 0, 0 } };
static const struct app_menu menus[] = { { "Game", game_items, 2 } };

/* for the host tests */
void snake_seed(struct app *a, uint32_t seed) { SN(a)->rng = seed ? seed : 1; new_game(a); }
void snake_info(struct app *a, int *state, int *len, int *score, int *hx, int *hy, int *fx, int *fy)
{
    struct snake *s = SN(a);
    if (state) *state = s->state;
    if (len) *len = s->len;
    if (score) *score = s->score;
    if (hx) *hx = s->x[0];
    if (hy) *hy = s->y[0];
    if (fx) *fx = s->food_x;
    if (fy) *fy = s->food_y;
}
void snake_put_food(struct app *a, int x, int y) { SN(a)->food_x = x; SN(a)->food_y = y; }

const struct app_def app_snake = {
    .id = "snake", .name = "Snake", .width = 460, .height = 420,
    .state_size = sizeof(struct snake), .menus = menus, .nmenus = 1,
    .init = init, .paint = paint, .event = event, .command = command, .tick = tick,
};
