/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "shell.h"
#include "../widgets.h"

const struct shell_app shell_apps[] = {
    { "Files", "files" }, { "Notes", "notes" }, { "Terminal", "terminal" },
    { "Image viewer", "imageview" }, { "Settings", "settings" }, { "About NTOS", "about" },
};
const int shell_app_count = (int)(sizeof shell_apps / sizeof shell_apps[0]);

#define MENU_W      260
#define MENU_MARGIN 18                     /* transparent margin that holds the shadow */
#define ABOUT_W     460
#define ABOUT_H     470

/* ------------------------------------------------------------------ helpers */
static bool get_gc(struct shell *s, int id, struct ntos_surface *surf, struct ntos_gc *gc)
{
    if (!id || s->wm.surface(s->wm.ctx, id, surf) || !surf->pixels) return false;
    ntos_gc_init(gc, surf);
    return true;
}

static void clear(struct ntos_surface *surf)
{
    for (int y = 0; y < surf->height; y++)
        memset(surf->pixels + (size_t)y * surf->stride, 0, (size_t)surf->width * 4);
}

static void present(struct shell *s, int id) { s->wm.present(s->wm.ctx, id, NULL, 0); }

/* draw text wrapped at word boundaries; returns the y after the last line */
static int draw_wrapped(struct ntos_gc *gc, const struct ntos_font *f, int x, int y, int w,
                        const char *text, ntos_color color)
{
    int len = (int)strlen(text);
    while (len > 0) {
        int n = ntos_font_fit(f, text, len, w);
        if (n < len) {
            int k = n;
            while (k > 0 && text[k] != ' ') k--;
            if (k > 0) n = k;
        }
        ntos_font_draw(gc, f, x, y, text, n, color);
        y += ntos_font_line(f);
        text += n; len -= n;
        while (len > 0 && *text == ' ') { text++; len--; }
    }
    return y;
}

static void draw_logo(struct ntos_gc *gc, const struct ntos_theme *th, int x, int y, int size)
{
    struct ntos_rect r = ntos_rect_make(x, y, size, size);
    ntos_round_rect(gc, &r, size / 4, th->accent, 0);
    int cell = size * 3 / 10, gap = size / 10, off = (size - 2 * cell - gap) / 2;
    for (int i = 0; i < 4; i++) {
        struct ntos_rect q = ntos_rect_make(x + off + (i & 1) * (cell + gap), y + off + (i >> 1) * (cell + gap), cell, cell);
        ntos_round_rect(gc, &q, cell / 4 + 1, th->accent_text, 0);
    }
}

/* ------------------------------------------------------------------ wallpaper */
static void draw_wallpaper(struct shell *s)
{
    struct ntos_surface surf; struct ntos_gc gc;
    if (!get_gc(s, s->wall, &surf, &gc)) return;
    const struct ntos_theme *th = s->th;
    int w = surf.width, h = surf.height;
    struct ntos_rect all = ntos_rect_make(0, 0, w, h);
    ntos_gradient_v(&gc, &all, th->desktop_top, th->desktop_bottom);
    int u = w < h ? w : h;                   /* sizes relative to the screen */
    struct ntos_rect a = ntos_rect_make(w * 62 / 100, -u * 21 / 100, u * 68 / 100, u * 68 / 100);
    struct ntos_rect b = ntos_rect_make(-u * 18 / 100, h * 49 / 100, u * 80 / 100, u * 80 / 100);
    struct ntos_rect c = ntos_rect_make(w * 37 / 100, h * 60 / 100, u * 47 / 100, u * 47 / 100);
    ntos_round_rect(&gc, &a, a.w / 2, ntos_scale_alpha(th->accent, 46), 0);
    ntos_round_rect(&gc, &b, b.w / 2, ntos_scale_alpha(th->accent_soft, 120), 0);
    ntos_round_rect(&gc, &c, c.w / 2, ntos_scale_alpha(th->accent_hover, 30), 0);
    present(s, s->wall);
}

/* ------------------------------------------------------------------ taskbar */
static const char *const k_days[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const char *const k_months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

static int fmt2(char *o, int v) { o[0] = (char)('0' + v / 10 % 10); o[1] = (char)('0' + v % 10); return 2; }

static void draw_taskbar(struct shell *s)
{
    struct ntos_surface surf; struct ntos_gc gc;
    if (!get_gc(s, s->bar, &surf, &gc)) return;
    const struct ntos_theme *th = s->th;
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION);
    clear(&surf);
    struct ntos_rect bar = ntos_rect_make(0, 0, surf.width, surf.height);
    ntos_fill_rect(&gc, &bar, th->taskbar);
    ntos_hline(&gc, 0, 0, surf.width, th->taskbar_border);

    /* start button */
    struct ntos_rect sb = ntos_rect_make(NTOS_SPACE_M, 8, NTOS_START_BTN_W, surf.height - 16);
    ntos_color sc = s->menu ? th->accent_press : s->hover == -1 ? th->accent_hover : th->accent;
    ntos_round_rect(&gc, &sb, NTOS_CTRL_RADIUS + 2, sc, 0);
    int cx = sb.x + sb.w / 2, cy = sb.y + sb.h / 2;
    for (int i = 0; i < 4; i++) {
        struct ntos_rect q = ntos_rect_make(cx - 8 + (i & 1) * 9, cy - 8 + (i >> 1) * 9, 7, 7);
        ntos_round_rect(&gc, &q, 2, th->accent_text, 0);
    }

    /* clock + tray */
    char t[8], d[16];
    int n = 0;
    n += fmt2(t + n, s->time.hour); t[n++] = ':'; n += fmt2(t + n, s->time.min); t[n] = 0;
    int dn = 0;
    const char *dw = k_days[(unsigned)s->time.wday % 7], *mo = k_months[(unsigned)s->time.mon % 12];
    for (int i = 0; dw[i]; i++) d[dn++] = dw[i];
    d[dn++] = ' ';
    if (s->time.mday >= 10) d[dn++] = (char)('0' + s->time.mday / 10);
    d[dn++] = (char)('0' + s->time.mday % 10);
    d[dn++] = ' ';
    for (int i = 0; mo[i]; i++) d[dn++] = mo[i];
    d[dn] = 0;
    int tw = ntos_font_width(f, t, -1), dwid = ntos_font_width(cap, d, -1), w = tw > dwid ? tw : dwid;
    int rx = surf.width - NTOS_SPACE_L - w;
    ntos_font_draw(&gc, f, rx + (w - tw), 7, t, -1, th->text);
    ntos_font_draw(&gc, cap, rx + (w - dwid), 7 + ntos_font_height(f) + 1, d, -1, th->text_dim);
    for (int i = 0; i < 3; i++) {
        struct ntos_rect dot = ntos_rect_make(rx - 28 - i * 22, (surf.height - 10) / 2, 10, 10);
        ntos_round_rect(&gc, &dot, 5, i == 0 ? th->text : th->text_dim, 0);
    }

    /* task buttons */
    int x0 = sb.x + sb.w + NTOS_SPACE_L, avail = rx - 28 - 2 * 22 - 20 - x0;
    s->ntask = 0;
    int count = 0;
    for (int i = 0; i < s->nsnap; i++) if (s->snap[i].state & WM_WIN_TASKBAR) count++;
    int bw = count ? avail / count - NTOS_SPACE_S : 0;
    if (bw > 160) bw = 160;
    if (bw < 48) bw = 48;
    int x = x0;
    for (int i = 0; i < s->nsnap && s->ntask < SHELL_MAX_TASKS; i++) {
        const struct wm_win_info *wi = &s->snap[i];
        if (!(wi->state & WM_WIN_TASKBAR)) continue;
        struct ntos_rect it = ntos_rect_make(x, 8, bw, surf.height - 16);
        if (it.x + it.w > rx - 28 - 3 * 22) break;
        bool focused = (wi->state & WM_WIN_FOCUSED) != 0, mini = (wi->state & WM_WIN_MINIMIZED) != 0;
        int k = s->ntask++;
        s->task[k].id = wi->id; s->task[k].r = it;
        ntos_color bg = focused ? th->taskbar_active : (s->hover == k + 1) ? th->taskbar_active : th->taskbar_hover;
        ntos_round_rect(&gc, &it, NTOS_CTRL_RADIUS, bg, 0);
        struct ntos_rect ic = ntos_rect_make(it.x + 10, it.y + (it.h - 16) / 2, 16, 16);
        ntos_round_rect(&gc, &ic, 5, focused ? th->accent : th->text_dim, 0);
        ntos_font_draw_ellipsis(&gc, f, it.x + 34, it.y + (it.h - ntos_font_height(f)) / 2, wi->title, -1,
                                it.w - 34 - 8, mini ? th->text_dim : th->text);
        struct ntos_rect u = focused ? ntos_rect_make(it.x + it.w / 2 - 10, it.y + it.h - 3, 20, 3)
                                     : ntos_rect_make(it.x + it.w / 2 - 3, it.y + it.h - 3, 6, 3);
        ntos_round_rect(&gc, &u, 1, focused ? th->accent : th->text_dim, 0);
        x += bw + NTOS_SPACE_S;
    }
    present(s, s->bar);
}

static void refresh_snapshot(struct shell *s, bool *changed)
{
    struct wm_win_info now[SHELL_MAX_WINS];
    int n = s->wm.list(s->wm.ctx, now, SHELL_MAX_WINS);
    if (n != s->nsnap) *changed = true;
    else for (int i = 0; i < n; i++)
        if (now[i].id != s->snap[i].id || now[i].state != s->snap[i].state || strcmp(now[i].title, s->snap[i].title))
            *changed = true;
    if (*changed) { memcpy(s->snap, now, sizeof(struct wm_win_info) * (size_t)n); s->nsnap = n; }
}

/* ------------------------------------------------------------------ start menu */
static void draw_menu(struct shell *s)
{
    struct ntos_surface surf; struct ntos_gc gc;
    if (!get_gc(s, s->menu, &surf, &gc)) return;
    const struct ntos_theme *th = s->th;
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    clear(&surf);
    struct ntos_rect panel = ntos_rect_make(MENU_MARGIN, MENU_MARGIN, surf.width - 2 * MENU_MARGIN, surf.height - 2 * MENU_MARGIN);
    ntos_shadow(&gc, &panel, 14, 0, 4, th->shadow, NULL);
    ntos_round_rect(&gc, &panel, NTOS_WIN_RADIUS, th->menu_bg, th->menu_border);
    for (int i = 0; i < shell_app_count; i++) {
        struct ntos_rect it = ntos_rect_make(panel.x + NTOS_MENU_PAD, panel.y + NTOS_MENU_PAD + i * NTOS_MENU_ITEM_H,
                                             panel.w - 2 * NTOS_MENU_PAD, NTOS_MENU_ITEM_H - 2);
        if (i == shell_app_count - 1) it.y += 10;                  /* separator gap before About */
        if (i == s->menu_hover || i == s->menu_sel)
            ntos_round_rect(&gc, &it, NTOS_CTRL_RADIUS, i == s->menu_hover ? th->accent_soft : th->surface_alt, 0);
        struct ntos_rect ic = ntos_rect_make(it.x + 10, it.y + (it.h - 16) / 2, 16, 16);
        ntos_round_rect(&gc, &ic, 5, i == shell_app_count - 1 ? th->text_dim : th->accent, 0);
        ntos_font_draw(&gc, f, it.x + 36, it.y + (it.h - ntos_font_height(f)) / 2, shell_apps[i].name, -1, th->text);
        if (i == shell_app_count - 2)
            ntos_hline(&gc, panel.x + NTOS_MENU_PAD + 4, it.y + it.h + 4, panel.w - 2 * NTOS_MENU_PAD - 8, th->border);
    }
    present(s, s->menu);
}

static int menu_height(void) { return 2 * MENU_MARGIN + 2 * NTOS_MENU_PAD + shell_app_count * NTOS_MENU_ITEM_H + 10; }

static void close_menu(struct shell *s)
{
    if (!s->menu) return;
    s->wm.destroy(s->wm.ctx, s->menu);
    s->menu = 0; s->menu_hover = s->menu_sel = -1;
    draw_taskbar(s);
}

void shell_toggle_menu(struct shell *s)
{
    if (s->menu) { close_menu(s); return; }
    struct ntos_win_desc d = { "Start", 0, s->h - NTOS_TASKBAR_H - menu_height() + MENU_MARGIN - 6, MENU_W + 2 * MENU_MARGIN, menu_height(),
                               NTOS_WIN_TOPMOST | NTOS_WIN_TRANSPARENT, 0 };
    d.x = NTOS_SPACE_M - MENU_MARGIN;
    s->menu = s->wm.create(s->wm.ctx, &d);
    if (s->menu < 0) { s->menu = 0; return; }
    s->menu_hover = -1; s->menu_sel = -1;
    draw_menu(s);
    draw_taskbar(s);
}

static void menu_activate(struct shell *s, int i)
{
    if (i < 0 || i >= shell_app_count) return;
    const char *id = shell_apps[i].id;
    close_menu(s);
    if (!strcmp(id, "about")) shell_show_about(s);
    else if (s->env.launch) s->env.launch(s->env.ctx, id);
}

static int menu_item_at(int y)
{
    int py = y - MENU_MARGIN - NTOS_MENU_PAD;
    for (int i = 0; i < shell_app_count; i++) {
        int top = i * NTOS_MENU_ITEM_H + (i == shell_app_count - 1 ? 10 : 0);
        if (py >= top && py < top + NTOS_MENU_ITEM_H - 2) return i;
    }
    return -1;
}

static void menu_event(struct shell *s, const struct ntos_event *e)
{
    int old = s->menu_hover;
    switch (e->type) {
    case NTOS_EV_MOUSE_MOVE:
        s->menu_hover = (e->x >= MENU_MARGIN && e->x < MENU_MARGIN + MENU_W) ? menu_item_at(e->y) : -1;
        s->menu_sel = -1;
        break;
    case NTOS_EV_MOUSE_DOWN:
        if (e->button == NTOS_BTN_LEFT && e->x >= MENU_MARGIN && e->x < MENU_MARGIN + MENU_W) menu_activate(s, menu_item_at(e->y));
        return;
    case NTOS_EV_KEY_DOWN:
        if (e->key == 0x29) { close_menu(s); return; }                                 /* Esc */
        if (e->key == 0x51) { s->menu_sel = (s->menu_sel + 1) % shell_app_count; s->menu_hover = -1; old = -2; }   /* Down */
        else if (e->key == 0x52) { s->menu_sel = (s->menu_sel <= 0 ? shell_app_count : s->menu_sel) - 1; s->menu_hover = -1; old = -2; }
        else if (e->key == 0x28) { menu_activate(s, s->menu_sel >= 0 ? s->menu_sel : s->menu_hover); return; }  /* Enter */
        break;
    case NTOS_EV_FOCUS:
        if (!e->button) close_menu(s);                       /* clicked elsewhere: dismiss */
        return;
    case NTOS_EV_CLOSE: close_menu(s); return;
    default: return;
    }
    if (old != s->menu_hover || old == -2) draw_menu(s);
}

/* ------------------------------------------------------------------ about window */
static void draw_about(struct shell *s)
{
    struct ntos_surface surf; struct ntos_gc gc;
    if (!get_gc(s, s->about, &surf, &gc)) return;
    const struct ntos_theme *th = s->th;
    const struct ntos_font *h1 = ntos_font_get(NTOS_FONT_HEADING), *b = ntos_font_get(NTOS_FONT_BODY),
                           *cap = ntos_font_get(NTOS_FONT_CAPTION), *bold = ntos_font_get(NTOS_FONT_TITLE);
    struct ntos_rect all = ntos_rect_make(0, 0, surf.width, surf.height);
    ntos_fill_rect(&gc, &all, th->bg);
    int x = NTOS_SPACE_L, w = surf.width - 2 * NTOS_SPACE_L, y = NTOS_SPACE_L;

    draw_logo(&gc, th, x, y, 64);
    int tx = x + 64 + NTOS_SPACE_M;
    ntos_font_draw(&gc, h1, tx, y + 4, "NTOS", -1, th->text);
    ntos_font_draw(&gc, b, tx, y + 4 + ntos_font_line(h1), "NTF Operating System", -1, th->text_dim);
    ntos_font_draw(&gc, cap, tx, y + 4 + ntos_font_line(h1) + ntos_font_line(b), "Version " NTOS_VERSION, -1, th->text_dim);
    y += 64 + NTOS_SPACE_L;
    ntos_hline(&gc, x, y, w, th->border);
    y += NTOS_SPACE_M;

    ntos_font_draw(&gc, b, x, y, NTOS_COPYRIGHT, -1, th->text);
    y += ntos_font_line(b);
    ntos_font_draw(&gc, b, x, y, NTOS_URL, -1, th->accent);
    y += ntos_font_line(b) + NTOS_SPACE_M;

    y = draw_wrapped(&gc, cap, x, y, w,
                     "NTOS is free software, licensed under the GNU General Public License, version 3 or "
                     "(at your option) any later version (GPL-3.0-or-later). This program comes with "
                     "ABSOLUTELY NO WARRANTY; without even the implied warranty of MERCHANTABILITY or "
                     "FITNESS FOR A PARTICULAR PURPOSE. See the LICENSE and NOTICE files for details.",
                     th->text_dim);
    y += NTOS_SPACE_M;

    ntos_font_draw(&gc, bold, x, y, "Credits", -1, th->text);
    y += ntos_font_line(bold);
    y = draw_wrapped(&gc, cap, x, y, w, "Inter - Copyright 2020 The Inter Project Authors. SIL Open Font License 1.1.", th->text_dim);
    y = draw_wrapped(&gc, cap, x, y, w, "JetBrains Mono - Copyright 2020 The JetBrains Mono Project Authors. SIL Open Font License 1.1.", th->text_dim);

    struct ntos_rect ok = ntos_rect_make(surf.width - NTOS_SPACE_L - 96, surf.height - NTOS_SPACE_L - NTOS_CTRL_H, 96, NTOS_CTRL_H);
    ntos_ui_button(&gc, th, &ok, "Close", NTOS_UI_DEFAULT | (s->about_hover_close ? NTOS_UI_HOVER : 0));
    present(s, s->about);
}

static struct ntos_rect about_close_rect(void)
{
    return ntos_rect_make(ABOUT_W - NTOS_SPACE_L - 96, ABOUT_H - NTOS_SPACE_L - NTOS_CTRL_H, 96, NTOS_CTRL_H);
}

void shell_show_about(struct shell *s)
{
    if (s->about) { s->wm.activate(s->wm.ctx, s->about); return; }
    struct ntos_win_desc d = { "About NTOS", NTOS_WIN_POS_AUTO, NTOS_WIN_POS_AUTO, ABOUT_W, ABOUT_H, NTOS_WIN_DECORATED, 0 };
    s->about = s->wm.create(s->wm.ctx, &d);
    if (s->about < 0) { s->about = 0; return; }
    s->about_hover_close = 0;
    draw_about(s);
}

static void about_event(struct shell *s, const struct ntos_event *e)
{
    struct ntos_rect ok = about_close_rect();
    switch (e->type) {
    case NTOS_EV_CLOSE:
        s->wm.destroy(s->wm.ctx, s->about);
        s->about = 0;
        break;
    case NTOS_EV_MOUSE_MOVE: {
        int hv = ntos_rect_contains(&ok, e->x, e->y);
        if (hv != s->about_hover_close) { s->about_hover_close = hv; draw_about(s); }
        break;
    }
    case NTOS_EV_MOUSE_DOWN:
        if (e->button == NTOS_BTN_LEFT && ntos_rect_contains(&ok, e->x, e->y)) {
            s->wm.destroy(s->wm.ctx, s->about);
            s->about = 0;
        }
        break;
    case NTOS_EV_KEY_DOWN:
        if (e->key == 0x29 || e->key == 0x28) { s->wm.destroy(s->wm.ctx, s->about); s->about = 0; }
        break;
    case NTOS_EV_FOCUS: draw_about(s); break;
    }
}

/* ------------------------------------------------------------------ taskbar events */
static void bar_event(struct shell *s, const struct ntos_event *e)
{
    int hv = 0;
    struct ntos_rect sb = ntos_rect_make(NTOS_SPACE_M, 8, NTOS_START_BTN_W, NTOS_TASKBAR_H - 16);
    if (e->type == NTOS_EV_MOUSE_MOVE || e->type == NTOS_EV_MOUSE_DOWN) {
        if (e->x >= 0 && e->y >= 0) {
            if (ntos_rect_contains(&sb, e->x, e->y)) hv = -1;
            for (int k = 0; k < s->ntask; k++) if (ntos_rect_contains(&s->task[k].r, e->x, e->y)) hv = k + 1;
        }
        if (hv != s->hover) { s->hover = hv; draw_taskbar(s); }
    }
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        if (hv == -1) shell_toggle_menu(s);
        else if (hv > 0) {
            int id = s->task[hv - 1].id;
            bool focused = false;
            for (int i = 0; i < s->nsnap; i++)
                if (s->snap[i].id == id) focused = (s->snap[i].state & WM_WIN_FOCUSED) && !(s->snap[i].state & WM_WIN_MINIMIZED);
            if (focused) s->wm.minimize(s->wm.ctx, id);
            else s->wm.activate(s->wm.ctx, id);
        } else if (s->menu) close_menu(s);
    }
}

/* ------------------------------------------------------------------ public */
int shell_init(struct shell *s, const struct ntos_wm_client *wm, const struct shell_env *env,
               const struct ntos_theme *th)
{
    memset(s, 0, sizeof *s);
    s->wm = *wm; s->env = *env; s->th = th;
    s->menu_hover = s->menu_sel = -1;
    struct ntos_screen_info si;
    s->wm.screen_info(s->wm.ctx, &si);
    s->w = si.width; s->h = si.height;
    if (s->env.get_time) s->env.get_time(s->env.ctx, &s->time);
    s->drawn_time = s->time;

    struct ntos_win_desc wd = { "Desktop", 0, 0, s->w, s->h, NTOS_WIN_DESKTOP | NTOS_WIN_NOFOCUS, 0 };
    s->wall = s->wm.create(s->wm.ctx, &wd);
    if (s->wall < 0) { int e = s->wall; s->wall = 0; return e; }
    struct ntos_win_desc bd = { "Taskbar", 0, s->h - NTOS_TASKBAR_H, s->w, NTOS_TASKBAR_H,
                                NTOS_WIN_TOPMOST | NTOS_WIN_NOFOCUS | NTOS_WIN_TRANSPARENT, 0 };
    s->bar = s->wm.create(s->wm.ctx, &bd);
    if (s->bar < 0) { int e = s->bar; s->bar = 0; return e; }
    struct ntos_rect work = ntos_rect_make(0, 0, s->w, s->h - NTOS_TASKBAR_H);
    s->wm.set_work_area(s->wm.ctx, &work);
    bool changed = true;
    refresh_snapshot(s, &changed);
    draw_wallpaper(s);
    draw_taskbar(s);
    return 0;
}

void shell_set_theme(struct shell *s, const struct ntos_theme *th)
{
    s->th = th;
    draw_wallpaper(s);
    draw_taskbar(s);
    if (s->menu) draw_menu(s);
    if (s->about) draw_about(s);
}

void shell_shutdown(struct shell *s)
{
    if (s->menu) s->wm.destroy(s->wm.ctx, s->menu);
    if (s->about) s->wm.destroy(s->wm.ctx, s->about);
    if (s->bar) s->wm.destroy(s->wm.ctx, s->bar);
    if (s->wall) s->wm.destroy(s->wm.ctx, s->wall);
    s->menu = s->about = s->bar = s->wall = 0;
}

void shell_poll(struct shell *s)
{
    struct ntos_event e;
    /* menu/about may be destroyed while handling their own events: re-read ids each time */
    while (s->bar && s->wm.next_event(s->wm.ctx, s->bar, &e)) bar_event(s, &e);
    while (s->menu && s->wm.next_event(s->wm.ctx, s->menu, &e)) menu_event(s, &e);
    while (s->about && s->wm.next_event(s->wm.ctx, s->about, &e)) about_event(s, &e);
    while (s->wall && s->wm.next_event(s->wm.ctx, s->wall, &e)) { /* desktop click: nothing to do */ }

    bool changed = false;
    if (s->env.get_time) {
        s->env.get_time(s->env.ctx, &s->time);
        if (s->time.min != s->drawn_time.min || s->time.hour != s->drawn_time.hour || s->time.mday != s->drawn_time.mday) {
            s->drawn_time = s->time;
            changed = true;
        }
    }
    refresh_snapshot(s, &changed);
    if (changed) draw_taskbar(s);
}
