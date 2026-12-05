/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Mines: clear a field without uncovering a mine. Numbers say how many of the eight neighbours hide one.
 * Left click uncovers (an empty cell opens its whole area), right click marks a mine, clicking a number whose marks are
 * all placed uncovers the rest of its neighbours. The first click is never a mine. Three sizes in the Game menu;
 * the board scales to the window. Portable (randomness from the clock, host tests can seed it). */
#include <string.h>
#include "../../gui/app/apps.h"

#define MAXW 30
#define MAXH 16
#define BAR_H 44
enum { C_NEW = 1, C_EASY, C_MEDIUM, C_HARD };
enum { S_READY, S_PLAY, S_WON, S_LOST };

struct mines {
    int w, h, nmines, level;
    uint8_t mine[MAXH][MAXW], open[MAXH][MAXW], flag[MAXH][MAXW], cnt[MAXH][MAXW];
    int state, opened, flags, boom_x, boom_y;
    uint64_t t0, t_end;
    uint32_t rng;
    int press_x, press_y;            /* cell under a held left button (-1 none) */
    int best, new_best;              /* best time in seconds for this size (-1 none), saved in /config/mines.conf */
};
#define MI(a) ((struct mines *)(a)->state)

static const struct { int w, h, n; } LEVEL[3] = { { 9, 9, 10 }, { 16, 16, 40 }, { 30, 16, 99 } };

static const char *const LEVEL_KEY[3] = { "easy", "medium", "hard" };

static void best_load(struct app *a)
{
    struct mines *m = MI(a);
    char v[16];
    m->best = -1; m->new_best = 0;
    if (!a->env->pref_get || a->env->pref_get(a->env->ctx, "mines", LEVEL_KEY[m->level], v, sizeof v)) return;
    int n = 0;
    if (v[0] < '0' || v[0] > '9') return;
    for (const char *p = v; *p >= '0' && *p <= '9' && n < 100000; p++) n = n * 10 + (*p - '0');
    m->best = n;
}

static void best_won(struct app *a, int secs)
{
    struct mines *m = MI(a);
    if (m->best >= 0 && secs >= m->best) return;
    m->best = secs; m->new_best = 1;
    if (a->env->pref_set) {
        char v[16] = "";
        app_cat_u(v, sizeof v, (unsigned)secs);
        a->env->pref_set(a->env->ctx, "mines", LEVEL_KEY[m->level], v);
    }
}

static uint32_t rnd(struct mines *m) { uint32_t x = m->rng; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return m->rng = x ? x : 0x9E3779B9u; }

static void new_game(struct app *a, int level)
{
    struct mines *m = MI(a);
    uint32_t seed = m->rng;
    memset(m, 0, sizeof *m);
    m->rng = seed ? seed : (uint32_t)app_now(a) * 2654435761u + 1;
    m->level = level; m->w = LEVEL[level].w; m->h = LEVEL[level].h; m->nmines = LEVEL[level].n;
    m->press_x = m->press_y = -1;
    best_load(a);
    app_invalidate(a);
}

/* mines go anywhere except the first click and its neighbours (so the first click always opens an area) */
static void lay_mines(struct mines *m, int sx, int sy)
{
    int placed = 0;
    while (placed < m->nmines) {
        int x = (int)(rnd(m) % (uint32_t)m->w), y = (int)(rnd(m) % (uint32_t)m->h);
        int dx = x - sx, dy = y - sy;
        if (m->mine[y][x] || (dx >= -1 && dx <= 1 && dy >= -1 && dy <= 1)) continue;
        m->mine[y][x] = 1; placed++;
    }
    for (int y = 0; y < m->h; y++)
        for (int x = 0; x < m->w; x++) {
            int c = 0;
            for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) {
                int nx = x + i, ny = y + j;
                if (nx >= 0 && ny >= 0 && nx < m->w && ny < m->h && m->mine[ny][nx]) c++;
            }
            m->cnt[y][x] = (uint8_t)c;
        }
}

static void lose(struct app *a, int x, int y)
{
    struct mines *m = MI(a);
    m->state = S_LOST; m->boom_x = x; m->boom_y = y; m->t_end = app_now(a);
    if (a->env->log) a->env->log(a->env->ctx, "NTOS: mines: lost");
}

/* uncover (x, y); an empty cell opens its neighbours too (iteratively: no deep recursion on a 30 x 16 board) */
static void uncover(struct app *a, int x0, int y0)
{
    struct mines *m = MI(a);
    if (m->open[y0][x0] || m->flag[y0][x0]) return;
    if (m->mine[y0][x0]) { m->open[y0][x0] = 1; lose(a, x0, y0); return; }
    static uint16_t stack[MAXW * MAXH];
    int sp = 0;
    stack[sp++] = (uint16_t)(y0 * MAXW + x0);
    m->open[y0][x0] = 1; m->opened++;
    while (sp) {
        int v = stack[--sp], x = v % MAXW, y = v / MAXW;
        if (m->cnt[y][x]) continue;
        for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) {
            int nx = x + i, ny = y + j;
            if (nx < 0 || ny < 0 || nx >= m->w || ny >= m->h || m->open[ny][nx] || m->flag[ny][nx]) continue;
            m->open[ny][nx] = 1; m->opened++;
            stack[sp++] = (uint16_t)(ny * MAXW + nx);
        }
    }
    if (m->state == S_PLAY && m->opened == m->w * m->h - m->nmines) {
        m->state = S_WON; m->t_end = app_now(a);
        for (int y = 0; y < m->h; y++) for (int x = 0; x < m->w; x++) if (m->mine[y][x]) m->flag[y][x] = 1;
        m->flags = m->nmines;
        best_won(a, (int)((m->t_end - m->t0) / 1000));
        if (a->env->log) a->env->log(a->env->ctx, m->new_best ? "NTOS: mines: won, new best time" : "NTOS: mines: won");
    }
}

static void click(struct app *a, int x, int y)
{
    struct mines *m = MI(a);
    if (m->state == S_WON || m->state == S_LOST) return;
    if (m->state == S_READY) { lay_mines(m, x, y); m->state = S_PLAY; m->t0 = app_now(a); }
    if (m->open[y][x] && m->cnt[y][x]) {                                  /* chord: marks all placed -> open the rest */
        int f = 0;
        for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) {
            int nx = x + i, ny = y + j;
            if (nx >= 0 && ny >= 0 && nx < m->w && ny < m->h && m->flag[ny][nx]) f++;
        }
        if (f != m->cnt[y][x]) return;
        for (int j = -1; j <= 1 && m->state == S_PLAY; j++) for (int i = -1; i <= 1 && m->state == S_PLAY; i++) {
            int nx = x + i, ny = y + j;
            if (nx >= 0 && ny >= 0 && nx < m->w && ny < m->h) uncover(a, nx, ny);
        }
        return;
    }
    uncover(a, x, y);
}

static void toggle_flag(struct app *a, int x, int y)
{
    struct mines *m = MI(a);
    if (m->state == S_WON || m->state == S_LOST || m->open[y][x]) return;
    m->flag[y][x] = !m->flag[y][x];
    m->flags += m->flag[y][x] ? 1 : -1;
}

/* ---- layout ----------------------------------------------------------------------------------------------------- */
static int cell_px(struct app *a)
{
    struct mines *m = MI(a);
    int cw = (a->content.w - 16) / m->w, ch = (a->content.h - BAR_H - 16) / m->h, c = cw < ch ? cw : ch;
    return c > 32 ? 32 : c < 10 ? 10 : c;
}
static struct ntos_rect board_rect(struct app *a)
{
    struct mines *m = MI(a);
    int c = cell_px(a), bw = c * m->w, bh = c * m->h;
    return ntos_rect_make(a->content.x + (a->content.w - bw) / 2, a->content.y + BAR_H + (a->content.h - BAR_H - bh) / 2, bw, bh);
}
static struct ntos_rect new_rect(struct app *a) { return ntos_rect_make(a->content.x + (a->content.w - 96) / 2, a->content.y + 8, 96, 28); }
static int cell_at(struct app *a, int px, int py, int *cx, int *cy)
{
    struct ntos_rect b = board_rect(a);
    if (!ntos_rect_contains(&b, px, py)) return 0;
    int c = cell_px(a);
    *cx = (px - b.x) / c; *cy = (py - b.y) / c;
    return *cx < MI(a)->w && *cy < MI(a)->h;
}

/* ---- painting --------------------------------------------------------------------------------------------------- */
static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct mines *m = MI(a);
    ntos_fill_rect(gc, &a->content, th->bg);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_TITLE), *body = ntos_font_get(NTOS_FONT_BODY);
    char s[24] = "Mines: ";
    app_cat_u(s, sizeof s, (unsigned)(m->nmines - m->flags < 0 ? 0 : m->nmines - m->flags));
    ntos_font_draw(gc, body, a->content.x + 12, a->content.y + 14, s, -1, th->text);
    uint64_t secs = m->state == S_READY ? 0 : ((m->state == S_PLAY ? app_now(a) : m->t_end) - m->t0) / 1000;
    char t[40] = "";
    app_cat_u(t, sizeof t, (unsigned)(secs > 999 ? 999 : secs));
    app_cat(t, sizeof t, " s");
    if (m->best >= 0) { app_cat(t, sizeof t, "  (best "); app_cat_u(t, sizeof t, (unsigned)m->best); app_cat(t, sizeof t, ")"); }
    ntos_font_draw(gc, body, a->content.x + a->content.w - 12 - ntos_font_width(body, t, -1), a->content.y + 14, t, -1, th->text);
    struct ntos_rect nr = new_rect(a);
    app_button(a, gc, th, &nr, m->state == S_WON ? (m->new_best ? "New best time!" : "You won!") : m->state == S_LOST ? "Try again" : "New game",
               m->state == S_WON || m->state == S_LOST ? NTOS_UI_DEFAULT : 0);
    struct ntos_rect b = board_rect(a);
    int c = cell_px(a);
    for (int y = 0; y < m->h; y++)
        for (int x = 0; x < m->w; x++) {
            struct ntos_rect r = ntos_rect_make(b.x + x * c, b.y + y * c, c - 1, c - 1);
            int shown = m->open[y][x] || (m->state == S_LOST && m->mine[y][x]);
            int held = m->press_x == x && m->press_y == y && !m->open[y][x] && !m->flag[y][x];
            if (!shown) {
                ntos_fill_rect(gc, &r, held ? th->btn_press : th->btn);
                ntos_rect_outline(gc, &r, th->border);
                if (m->flag[y][x]) {                                       /* a little flag: pole and banner */
                    int px = r.x + c / 2 - 1, top = r.y + c / 5, bot = r.y + c - c / 5;
                    struct ntos_rect pole = ntos_rect_make(px, top, 2, bot - top);
                    struct ntos_rect ban = ntos_rect_make(px + 2 - c / 3, top, c / 3, c / 4);
                    ntos_fill_rect(gc, &pole, th->text);
                    ntos_fill_rect(gc, &ban, (m->state == S_LOST && !m->mine[y][x]) ? th->text_dim : th->accent);
                }
                continue;
            }
            ntos_fill_rect(gc, &r, (m->state == S_LOST && x == m->boom_x && y == m->boom_y) ? th->danger : th->surface_alt);
            if (m->mine[y][x]) {                                           /* a mine: a dot with a ring */
                int d = c / 2;
                struct ntos_rect dot = ntos_rect_make(r.x + (c - d) / 2, r.y + (c - d) / 2, d, d);
                ntos_fill_rect(gc, &dot, x == m->boom_x && y == m->boom_y ? th->danger_text : th->text);
            } else if (m->cnt[y][x]) {
                char n[2] = { (char)('0' + m->cnt[y][x]), 0 };
                ntos_font_draw(gc, f, r.x + (c - ntos_font_width(f, n, 1)) / 2, r.y + (c - ntos_font_height(f)) / 2, n, 1, th->count[m->cnt[y][x] - 1]);
            }
        }
}

/* ---- input ------------------------------------------------------------------------------------------------------ */
static int event(struct app *a, const struct ntos_event *e)
{
    struct mines *m = MI(a);
    int x, y;
    if (e->type == NTOS_EV_MOUSE_DOWN) {
        struct ntos_rect nr = new_rect(a);
        if (e->button == NTOS_BTN_LEFT && ntos_rect_contains(&nr, e->x, e->y)) { new_game(a, m->level); return 1; }
        if (!cell_at(a, e->x, e->y, &x, &y)) return 0;
        if (e->button == NTOS_BTN_RIGHT) toggle_flag(a, x, y);
        else if (e->button == NTOS_BTN_LEFT) { m->press_x = x; m->press_y = y; }
        app_invalidate(a);
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_UP && e->button == NTOS_BTN_LEFT && m->press_x >= 0) {
        int px = m->press_x, py = m->press_y;
        m->press_x = m->press_y = -1;
        if (cell_at(a, e->x, e->y, &x, &y) && x == px && y == py) click(a, x, y);   /* release on the same cell */
        app_invalidate(a);
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_MOVE && m->press_x >= 0) {
        if (cell_at(a, e->x, e->y, &x, &y)) { m->press_x = x; m->press_y = y; }
        app_invalidate(a);
        return 1;
    }
    return 0;
}

static void command(struct app *a, int cmd)
{
    if (cmd == C_NEW) new_game(a, MI(a)->level);
    else if (cmd >= C_EASY && cmd <= C_HARD) new_game(a, cmd - C_EASY);
}
static unsigned cmd_state(struct app *a, int cmd) { return cmd >= C_EASY && cmd <= C_HARD && MI(a)->level == cmd - C_EASY ? APP_CMD_CHECKED : 0; }

static void tick(struct app *a, uint64_t now)
{
    static uint64_t last;
    if (MI(a)->state == S_PLAY && now / 1000 != last / 1000) app_invalidate(a);   /* the seconds counter */
    last = now;
}

static int init(struct app *a, const char *arg) { (void)arg; new_game(a, 0); return 0; }

static const struct app_menu_item game_items[] = {
    { "New game", "F2", C_NEW, 0x3B, 0 }, APP_SEP,
    { "Beginner (9 x 9, 10 mines)", 0, C_EASY, 0, 0 }, { "Intermediate (16 x 16, 40)", 0, C_MEDIUM, 0, 0 },
    { "Expert (30 x 16, 99)", 0, C_HARD, 0, 0 },
};
static const struct app_menu menus[] = { { "Game", game_items, 5 } };

/* for the host tests */
void mines_seed(struct app *a, uint32_t seed) { MI(a)->rng = seed ? seed : 1; }
void mines_info(struct app *a, int *state, int *opened, int *flags, int *cells_left)
{
    struct mines *m = MI(a);
    if (state) *state = m->state;
    if (opened) *opened = m->opened;
    if (flags) *flags = m->flags;
    if (cells_left) *cells_left = m->w * m->h - m->nmines - m->opened;
}
int mines_cell(struct app *a, int x, int y)          /* -1 mine, else neighbour count (layout known after the first click) */
{
    struct mines *m = MI(a);
    return m->mine[y][x] ? -1 : m->cnt[y][x];
}
void mines_cell_center(struct app *a, int x, int y, int *px, int *py)
{
    struct ntos_rect b = board_rect(a);
    int c = cell_px(a);
    *px = b.x + x * c + c / 2; *py = b.y + y * c + c / 2;
}

const struct app_def app_mines = {
    .id = "mines", .name = "Mines", .width = 420, .height = 470,
    .state_size = sizeof(struct mines), .menus = menus, .nmenus = 1,
    .init = init, .paint = paint, .event = event, .command = command, .cmd_state = cmd_state, .tick = tick,
};
