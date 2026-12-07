/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "shell.h"
#include "../icons.h"
#include "../about.h"
#include "../widgets.h"
#include "../logo.h"
#include <ntos/syscall.h>

const struct shell_app shell_apps[] = {
    { "Browser", "browser" }, { "Files", "files" }, { "Text Editor", "editor" }, { "Image Viewer", "imgview" }, { "Terminal", "terminal" },
    { "Settings", "settings" }, { "Task Manager", "taskmgr" }, { "Calculator", "calc" }, { "Mines", "mines" }, { "Paint", "paint" }, { "Claude", "claude-gui" }, { "Video Player", "video" }, { "About NTOS", "about" }, { "Shut Down...", "power" },
};
const int shell_app_count = (int)(sizeof shell_apps / sizeof shell_apps[0]);

#define MENU_W      260
#define MENU_MARGIN 18                     /* transparent margin that holds the shadow */
#define ABOUT_W     460
#define ABOUT_H     480
#define POWER_W     460
#define POWER_H     214

/* ------------------------------------------------------------------ helpers */
static void draw_lock(struct shell *s);
static void close_cal(struct shell *s);

/* PrtSc: the whole screen; Alt+PrtSc: only the focused app window (the whole screen if none is focused) */
static void screenshot(struct shell *s, int window_only)
{
    struct ntos_rect r, *area = NULL;
    if (window_only && s->wm.list) {
        struct wm_win_info l[SHELL_MAX_WINS];
        int n = s->wm.list(s->wm.ctx, l, SHELL_MAX_WINS);
        for (int i = n - 1; i >= 0; i--) {
            if (!(l[i].state & WM_WIN_FOCUSED) || (l[i].state & WM_WIN_MINIMIZED) || (l[i].flags & NTOS_WIN_DESKTOP)) continue;
            int x0 = l[i].rect.x < 0 ? 0 : l[i].rect.x, y0 = l[i].rect.y < 0 ? 0 : l[i].rect.y;
            int x1 = l[i].rect.x + l[i].rect.w > s->w ? s->w : l[i].rect.x + l[i].rect.w;
            int y1 = l[i].rect.y + l[i].rect.h > s->h ? s->h : l[i].rect.y + l[i].rect.h;
            if (x1 > x0 && y1 > y0) { r = ntos_rect_make(x0, y0, x1 - x0, y1 - y0); area = &r; }
            break;
        }
    }
    s->env.screenshot(s->env.ctx, area);
}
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

/* ------------------------------------------------------------------ wallpaper */
/* scale w x h pixels to cover the surface, centred (nearest neighbour: the picture was already shrunk to about
 * the screen size by gui/app/wallpaper.c, so this is a crop or a small stretch) */
static void cover(const uint32_t *src, int w, int h, struct ntos_surface *d)
{
    int64_t sx = (int64_t)d->width * 65536 / w, sy = (int64_t)d->height * 65536 / h, sc = sx > sy ? sx : sy;
    if (sc < 1) sc = 1;
    int64_t step = ((int64_t)65536 * 65536) / sc;
    int64_t ox = ((int64_t)w * 65536 - step * d->width) / 2, oy = ((int64_t)h * 65536 - step * d->height) / 2;
    for (int y = 0; y < d->height; y++) {
        int64_t fy = (oy + step * y) >> 16;
        const uint32_t *row = src + (size_t)(fy < 0 ? 0 : fy >= h ? h - 1 : fy) * w;
        uint32_t *o = d->pixels + (size_t)y * d->stride;
        int64_t fx = ox;
        for (int x = 0; x < d->width; x++, fx += step) {
            int64_t ix = fx >> 16;
            o[x] = row[ix < 0 ? 0 : ix >= w ? w - 1 : ix];
        }
    }
}

static void draw_wallpaper(struct shell *s)
{
    struct ntos_surface surf; struct ntos_gc gc;
    if (!get_gc(s, s->wall, &surf, &gc)) return;
    const struct ntos_theme *th = s->th;
    int w = surf.width, h = surf.height;
    struct ntos_rect all = ntos_rect_make(0, 0, w, h);
    int u = w < h ? w : h;                   /* sizes relative to the screen */
    if (s->wall_style == NTOS_WALL_PICTURE && s->env.wall_image) {
        int pw = 0, ph = 0; uint32_t serial = 0;
        const uint32_t *px = s->env.wall_image(s->env.ctx, &pw, &ph, &serial);
        s->wall_serial = serial;
        if (px && pw > 0 && ph > 0) { cover(px, pw, ph, &surf); present(s, s->wall); return; }
    }
    if (s->wall_style == NTOS_WALL_SOLID) { ntos_fill_rect(&gc, &all, th->desktop_bottom); present(s, s->wall); return; }
    ntos_gradient_v(&gc, &all, th->desktop_top, th->desktop_bottom);
    if (s->wall_style == NTOS_WALL_GRADIENT) { present(s, s->wall); return; }
    if (s->wall_style == NTOS_WALL_FOX) {    /* the fox, large and calm, a little above the middle */
        int lh = u * 2 / 5, lw = ntos_logo_width(lh);
        struct ntos_rect g = ntos_rect_make(w / 2 - lh, (h - NTOS_TASKBAR_H) / 2 - lh, lh * 2, lh * 2);
        ntos_round_rect(&gc, &g, g.w / 2, ntos_scale_alpha(th->accent_soft, 110), 0);
        ntos_logo_draw(&gc, th, th->is_dark ? NTOS_LOGO_DARK : NTOS_LOGO_LIGHT, w / 2 - lw / 2, (h - NTOS_TASKBAR_H) / 2 - lh / 2, lh);
        present(s, s->wall);
        return;
    }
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

    /* start button: the brand tile */
    struct ntos_rect sb = ntos_rect_make(NTOS_SPACE_M, 8, NTOS_START_BTN_W, surf.height - 16);
    ntos_color sc = s->menu ? th->accent_press : s->hover == -1 ? th->accent_hover : 0;
    int ts = sb.h;
    ntos_logo_tile(&gc, th, sb.x + (sb.w - ts) / 2, sb.y, ts, sc);

    /* clock + tray */
    char t[12], d[16];
    int n = 0;
    int hr = s->time.hour;
    if (!s->clock24) hr = hr % 12 ? hr % 12 : 12;
    if (s->clock24) n += fmt2(t + n, hr);
    else { if (hr >= 10) t[n++] = (char)('0' + hr / 10); t[n++] = (char)('0' + hr % 10); }
    t[n++] = ':'; n += fmt2(t + n, s->time.min);
    if (!s->clock24) { t[n++] = ' '; t[n++] = s->time.hour >= 12 ? 'P' : 'A'; t[n++] = 'M'; }
    t[n] = 0;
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
    s->clock_r = ntos_rect_make(rx - 8, 4, w + 16, surf.height - 8);
    if (s->cal_win || s->hover == -2) ntos_round_rect(&gc, &s->clock_r, NTOS_CTRL_RADIUS, s->cal_win ? th->accent_soft : th->surface_alt, 0);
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
    int prev_id = 0;
    for (;;) {
        /* stable order: ascending window id (= creation order), not z-order */
        const struct wm_win_info *wi = 0;
        for (int i = 0; i < s->nsnap; i++)
            if ((s->snap[i].state & WM_WIN_TASKBAR) && s->snap[i].id > prev_id && (!wi || s->snap[i].id < wi->id)) wi = &s->snap[i];
        if (!wi || s->ntask >= SHELL_MAX_TASKS) break;
        prev_id = wi->id;
        struct ntos_rect it = ntos_rect_make(x, 8, bw, surf.height - 16);
        if (it.x + it.w > rx - 28 - 3 * 22) break;
        bool focused = (wi->state & WM_WIN_FOCUSED) != 0, mini = (wi->state & WM_WIN_MINIMIZED) != 0;
        int k = s->ntask++;
        s->task[k].id = wi->id; s->task[k].r = it;
        ntos_color bg = focused ? th->taskbar_active : (s->hover == k + 1) ? th->taskbar_active : th->taskbar_hover;
        ntos_round_rect(&gc, &it, NTOS_CTRL_RADIUS, bg, 0);
        int wire = (int)((wi->state >> 16) & 0xFF);                       /* NTOS_WINP_ICON set by the app: enum + 1 */
        ntos_icon_draw(&gc, th, wire ? wire - 1 : ntos_icon_for_title(wi->title), it.x + 8, it.y + (it.h - 20) / 2, 20);
        ntos_font_draw_ellipsis(&gc, f, it.x + 36, it.y + (it.h - ntos_font_height(f)) / 2, wi->title, -1,
                                it.w - 36 - 8, mini ? th->text_dim : th->text);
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
/* entries: the built-in apps up to the Video Player, then the add-on apps, then About and Shut Down */
static int menu_count(const struct shell *s) { return shell_app_count + s->nextra; }

static void menu_entry(const struct shell *s, int i, const char **name, const char **id)
{
    int fixed = shell_app_count - 2;
    if (i < fixed) { *name = shell_apps[i].name; *id = shell_apps[i].id; }
    else if (i < fixed + s->nextra) { *name = s->extra[i - fixed].name; *id = s->extra[i - fixed].id; }
    else { *name = shell_apps[i - s->nextra].name; *id = shell_apps[i - s->nextra].id; }
}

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
    int n = menu_count(s);
    for (int i = 0; i < n; i++) {
        const char *name, *id;
        menu_entry(s, i, &name, &id);
        struct ntos_rect it = ntos_rect_make(panel.x + NTOS_MENU_PAD, panel.y + NTOS_MENU_PAD + i * NTOS_MENU_ITEM_H,
                                             panel.w - 2 * NTOS_MENU_PAD, NTOS_MENU_ITEM_H - 2);
        if (i == n - 1) it.y += 10;                                /* separator gap before Shut Down */
        if (i == s->menu_hover || i == s->menu_sel)
            ntos_round_rect(&gc, &it, NTOS_CTRL_RADIUS, i == s->menu_hover ? th->accent_soft : th->surface_alt, 0);
        ntos_icon_draw(&gc, th, ntos_icon_for_app_id(id), it.x + 8, it.y + (it.h - 22) / 2, 22);
        ntos_font_draw(&gc, f, it.x + 40, it.y + (it.h - ntos_font_height(f)) / 2, name, ntos_font_fit(f, name, -1, it.w - 48), th->text);
        if (i == n - 2)
            ntos_hline(&gc, panel.x + NTOS_MENU_PAD + 4, it.y + it.h + 4, panel.w - 2 * NTOS_MENU_PAD - 8, th->border);
    }
    present(s, s->menu);
}

static int menu_height(const struct shell *s) { return 2 * MENU_MARGIN + 2 * NTOS_MENU_PAD + menu_count(s) * NTOS_MENU_ITEM_H + 10; }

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
    close_cal(s);
    s->nextra = s->env.extra_apps ? s->env.extra_apps(s->env.ctx, s->extra, SHELL_EXTRA_MAX) : 0;
    if (s->nextra < 0) s->nextra = 0;
    if (s->nextra > SHELL_EXTRA_MAX) s->nextra = SHELL_EXTRA_MAX;
    for (int i = 0; i < s->nextra; i++) { s->extra[i].name[sizeof s->extra[i].name - 1] = 0; s->extra[i].id[sizeof s->extra[i].id - 1] = 0; }
    struct ntos_win_desc d = { "Start", 0, s->h - NTOS_TASKBAR_H - menu_height(s) + MENU_MARGIN - 6, MENU_W + 2 * MENU_MARGIN, menu_height(s),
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
    if (i < 0 || i >= menu_count(s)) return;
    const char *name, *id0;
    menu_entry(s, i, &name, &id0);
    char id[sizeof s->extra[0].id];
    strncpy(id, id0, sizeof id - 1);                               /* close_menu may change the list */
    id[sizeof id - 1] = 0;
    close_menu(s);
    if (!strcmp(id, "about")) shell_show_about(s);
    else if (!strcmp(id, "power")) shell_show_power(s);
    else if (s->env.launch) s->env.launch(s->env.ctx, id);
}

static int menu_item_at(const struct shell *s, int y)
{
    int py = y - MENU_MARGIN - NTOS_MENU_PAD, n = menu_count(s);
    for (int i = 0; i < n; i++) {
        int top = i * NTOS_MENU_ITEM_H + (i == n - 1 ? 10 : 0);
        if (py >= top && py < top + NTOS_MENU_ITEM_H - 2) return i;
    }
    return -1;
}

static void menu_event(struct shell *s, const struct ntos_event *e)
{
    int old = s->menu_hover;
    switch (e->type) {
    case NTOS_EV_MOUSE_MOVE:
        s->menu_hover = (e->x >= MENU_MARGIN && e->x < MENU_MARGIN + MENU_W) ? menu_item_at(s, e->y) : -1;
        s->menu_sel = -1;
        break;
    case NTOS_EV_MOUSE_DOWN:
        if (e->button == NTOS_BTN_LEFT && e->x >= MENU_MARGIN && e->x < MENU_MARGIN + MENU_W) menu_activate(s, menu_item_at(s, e->y));
        return;
    case NTOS_EV_KEY_DOWN:
        if (e->key == 0x29) { close_menu(s); return; }                                 /* Esc */
        if (e->key == 0x51) { s->menu_sel = (s->menu_sel + 1) % menu_count(s); s->menu_hover = -1; old = -2; }   /* Down */
        else if (e->key == 0x52) { s->menu_sel = (s->menu_sel <= 0 ? menu_count(s) : s->menu_sel) - 1; s->menu_hover = -1; old = -2; }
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

/* ------------------------------------------------------------------ calendar (click the clock) */
#define CAL_W 284
#define CAL_H 312
#define CAL_CELL 36
static const char *const k_month_names[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September",
                                             "October", "November", "December" };
static const char *const k_day_names[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };

static int leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
static int month_days(int y, int m) { static const int d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 }; return m == 1 && leap(y) ? 29 : d[m]; }
static int weekday(int y, int m, int d)                     /* 0 = Sunday; m 0 = January (Sakamoto) */
{
    static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 2) y--;
    return (y + y / 4 - y / 100 + y / 400 + t[m] + d) % 7;
}

static struct ntos_rect cal_panel(void) { return ntos_rect_make(MENU_MARGIN, MENU_MARGIN, CAL_W, CAL_H); }
static struct ntos_rect cal_arrow(int right)
{
    struct ntos_rect p = cal_panel();
    return ntos_rect_make(right ? p.x + p.w - 12 - 32 : p.x + p.w - 12 - 32 - 36, p.y + 12, 32, 28);
}

static void draw_cal(struct shell *s)
{
    struct ntos_surface surf; struct ntos_gc gc;
    if (!get_gc(s, s->cal_win, &surf, &gc)) return;
    const struct ntos_theme *th = s->th;
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION), *tf = ntos_font_get(NTOS_FONT_TITLE);
    clear(&surf);
    struct ntos_rect panel = cal_panel();
    ntos_shadow(&gc, &panel, 14, 0, 4, th->shadow, NULL);
    ntos_round_rect(&gc, &panel, NTOS_WIN_RADIUS, th->menu_bg, th->menu_border);
    char head[32] = "";
    int k = 0;
    for (const char *p = k_month_names[s->cal_mon]; *p; ) head[k++] = *p++;
    head[k++] = ' ';
    char yb[8]; int yn = 0, y = s->cal_year;
    do yb[yn++] = (char)('0' + y % 10); while ((y /= 10) && yn < 7);
    while (yn) head[k++] = yb[--yn];
    head[k] = 0;
    ntos_font_draw(&gc, tf, panel.x + 16, panel.y + 16, head, -1, th->text);
    for (int r = 0; r < 2; r++) {                                /* < and > */
        struct ntos_rect ar = cal_arrow(r);
        if (s->cal_hover == r + 1) ntos_round_rect(&gc, &ar, NTOS_CTRL_RADIUS, th->surface_alt, 0);
        int cx = ar.x + ar.w / 2, cy = ar.y + ar.h / 2;
        for (int i = 0; i < 5; i++) {                            /* a small chevron */
            struct ntos_rect px = ntos_rect_make(r ? cx - 2 + i : cx + 2 - i, cy - 4 + i, 2, 1);
            struct ntos_rect px2 = ntos_rect_make(r ? cx - 2 + i : cx + 2 - i, cy + 4 - i, 2, 1);
            ntos_fill_rect(&gc, &px, th->text); ntos_fill_rect(&gc, &px2, th->text);
        }
    }
    static const char *const wd[7] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
    int gx = panel.x + (panel.w - 7 * CAL_CELL) / 2, gy = panel.y + 56;
    for (int i = 0; i < 7; i++)
        ntos_font_draw(&gc, cap, gx + i * CAL_CELL + (CAL_CELL - ntos_font_width(cap, wd[i], -1)) / 2, gy, wd[i], -1, th->text_dim);
    int first = (weekday(s->cal_year, s->cal_mon, 1) + 6) % 7, n = month_days(s->cal_year, s->cal_mon);   /* Monday first */
    for (int d = 1; d <= n; d++) {
        int cell = first + d - 1, cx = gx + (cell % 7) * CAL_CELL, cy = gy + 22 + (cell / 7) * (CAL_CELL - 4);
        char t[3] = { (char)(d >= 10 ? '0' + d / 10 : '0' + d), (char)(d >= 10 ? '0' + d % 10 : 0), 0 };
        int today = s->time.year == s->cal_year && s->time.mon == s->cal_mon && s->time.mday == d;
        if (today) { struct ntos_rect c = ntos_rect_make(cx + 3, cy, CAL_CELL - 6, CAL_CELL - 6); ntos_round_rect(&gc, &c, c.w / 2, th->accent, 0); }
        ntos_font_draw(&gc, f, cx + (CAL_CELL - ntos_font_width(f, t, -1)) / 2, cy + (CAL_CELL - 6 - ntos_font_height(f)) / 2, t, -1,
                       today ? th->accent_text : (cell % 7 >= 5 ? th->text_dim : th->text));
    }
    char foot[48] = "";                                          /* "Friday, 4 December 2026" */
    k = 0;
    for (const char *p = k_day_names[(unsigned)s->time.wday % 7]; *p; ) foot[k++] = *p++;
    foot[k++] = ','; foot[k++] = ' ';
    if (s->time.mday >= 10) foot[k++] = (char)('0' + s->time.mday / 10);
    foot[k++] = (char)('0' + s->time.mday % 10); foot[k++] = ' ';
    for (const char *p = k_month_names[(unsigned)s->time.mon % 12]; *p; ) foot[k++] = *p++;
    foot[k++] = ' ';
    y = s->time.year; yn = 0;
    do yb[yn++] = (char)('0' + y % 10); while ((y /= 10) && yn < 7);
    while (yn) foot[k++] = yb[--yn];
    foot[k] = 0;
    ntos_hline(&gc, panel.x + 12, panel.y + panel.h - 40, panel.w - 24, th->border);
    ntos_font_draw(&gc, f, panel.x + 16, panel.y + panel.h - 30, foot, -1, th->text_dim);
    present(s, s->cal_win);
}

static void close_cal(struct shell *s)
{
    if (!s->cal_win) return;
    s->wm.destroy(s->wm.ctx, s->cal_win);
    s->cal_win = 0;
}

void shell_toggle_calendar(struct shell *s)
{
    if (s->cal_win) { close_cal(s); return; }
    if (s->menu) close_menu(s);
    int w = CAL_W + 2 * MENU_MARGIN, h = CAL_H + 2 * MENU_MARGIN;
    struct ntos_win_desc d = { "Calendar", s->w - w + MENU_MARGIN - NTOS_SPACE_M, s->h - NTOS_TASKBAR_H - h + MENU_MARGIN - 6, w, h,
                               NTOS_WIN_TOPMOST | NTOS_WIN_TRANSPARENT, 0 };
    s->cal_win = s->wm.create(s->wm.ctx, &d);
    if (s->cal_win < 0) { s->cal_win = 0; return; }
    s->cal_year = s->time.year > 0 ? s->time.year : 2026;
    s->cal_mon = (unsigned)s->time.mon % 12;
    s->cal_hover = 0;
    draw_cal(s);
}

static void cal_step(struct shell *s, int dir)
{
    s->cal_mon += dir;
    if (s->cal_mon < 0) { s->cal_mon = 11; s->cal_year--; }
    if (s->cal_mon > 11) { s->cal_mon = 0; s->cal_year++; }
    draw_cal(s);
}

static void cal_event(struct shell *s, const struct ntos_event *e)
{
    struct ntos_rect l = cal_arrow(0), r = cal_arrow(1);
    switch (e->type) {
    case NTOS_EV_MOUSE_MOVE: {
        int hv = ntos_rect_contains(&l, e->x, e->y) ? 1 : ntos_rect_contains(&r, e->x, e->y) ? 2 : 0;
        if (hv != s->cal_hover) { s->cal_hover = hv; draw_cal(s); }
        break;
    }
    case NTOS_EV_MOUSE_DOWN:
        if (e->button != NTOS_BTN_LEFT) break;
        if (ntos_rect_contains(&l, e->x, e->y)) cal_step(s, -1);
        else if (ntos_rect_contains(&r, e->x, e->y)) cal_step(s, 1);
        break;
    case NTOS_EV_MOUSE_WHEEL: cal_step(s, e->wheel > 0 ? -1 : 1); break;
    case NTOS_EV_KEY_DOWN:
        if (e->key == 0x29) close_cal(s);                                   /* Esc */
        else if (e->key == 0x50 || e->key == 0x4B) cal_step(s, -1);         /* Left, Page Up */
        else if (e->key == 0x4F || e->key == 0x4E) cal_step(s, 1);          /* Right, Page Down */
        else if (e->key == 0x4A) { s->cal_year = s->time.year; s->cal_mon = s->time.mon; draw_cal(s); }   /* Home: today */
        break;
    case NTOS_EV_FOCUS: if (!e->button) close_cal(s); break;              /* clicked elsewhere */
    case NTOS_EV_CLOSE: close_cal(s); break;
    default: break;
    }
}

/* ------------------------------------------------------------------ toast (a removable medium came or went) */
#define TOAST_W 340
#define TOAST_H 68
#define TOAST_MS 6000

static void draw_toast(struct shell *s)
{
    struct ntos_surface surf; struct ntos_gc gc;
    if (!get_gc(s, s->toast_win, &surf, &gc)) return;
    const struct ntos_theme *th = s->th;
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *cf = ntos_font_get(NTOS_FONT_CAPTION);
    clear(&surf);
    struct ntos_rect panel = ntos_rect_make(MENU_MARGIN, MENU_MARGIN, surf.width - 2 * MENU_MARGIN, surf.height - 2 * MENU_MARGIN);
    ntos_shadow(&gc, &panel, 14, 0, 4, th->shadow, NULL);
    ntos_round_rect(&gc, &panel, NTOS_WIN_RADIUS, th->menu_bg, th->menu_border);
    struct ntos_rect bar = ntos_rect_make(panel.x, panel.y + 10, 4, panel.h - 20);
    ntos_fill_rect(&gc, &bar, th->accent);
    int w = panel.w - 28;
    ntos_font_draw(&gc, f, panel.x + 16, panel.y + 12, s->toast_text, ntos_font_fit(f, s->toast_text, -1, w), th->text);
    const char *sub = s->toast_path[0] ? "Click to open it in Files" : "It is safe to take it out";
    if (s->toast_sub[0]) sub = s->toast_sub;
    ntos_font_draw(&gc, cf, panel.x + 16, panel.y + panel.h - ntos_font_height(cf) - 12, sub, ntos_font_fit(cf, sub, -1, w), th->text_dim);
    present(s, s->toast_win);
}

static void close_toast(struct shell *s)
{
    if (!s->toast_win) return;
    s->wm.destroy(s->wm.ctx, s->toast_win);
    s->toast_win = 0;
}

static void show_toast(struct shell *s)
{
    int w = TOAST_W + 2 * MENU_MARGIN, h = TOAST_H + 2 * MENU_MARGIN;
    if (!s->toast_win) {
        struct ntos_win_desc d = { "Notification", s->w - w + MENU_MARGIN - NTOS_SPACE_M, s->h - NTOS_TASKBAR_H - h + MENU_MARGIN - 6, w, h,
                                   NTOS_WIN_TOPMOST | NTOS_WIN_TRANSPARENT | NTOS_WIN_NOFOCUS, 0 };
        s->toast_win = s->wm.create(s->wm.ctx, &d);
        if (s->toast_win < 0) { s->toast_win = 0; return; }
    }
    s->toast_until = (s->env.now_ms ? s->env.now_ms(s->env.ctx) : 0) + TOAST_MS;
    draw_toast(s);
}

/* The power button: unlocked, the first press opens "Shut down NTOS" and a second press while it is open shuts down;
 * locked, it shuts down cleanly at once (anyone at the machine could hold the button anyway, and this way files are saved).
 * The sleep button: NTOS has no sleep state, so it says so. */
static void power_key(struct shell *s, uint32_t key)
{
    if (key == NTOS_KEY_SLEEP) {
        memcpy(s->toast_text, "Sleep is not available", sizeof "Sleep is not available");
        memcpy(s->toast_sub, "NTOS runs from RAM: use Shut down instead", sizeof "NTOS runs from RAM: use Shut down instead");
        s->toast_path[0] = 0;
        show_toast(s);
        return;
    }
    if (s->power_action) return;                          /* already going down */
    if (s->lock_win || (s->power_win && !s->power_error)) shell_power(s, NTOS_POWER_OFF);
    else shell_show_power(s);
}

/* A background save of the settings failed and the retry did not fix it: say so once (the changes are still in RAM) */
static void save_check(struct shell *s)
{
    if (!s->env.save_failed || !s->env.now_ms) return;
    uint64_t now = s->env.now_ms(s->env.ctx);
    if (now < s->save_poll_at) return;
    s->save_poll_at = now + 2000;
    int f = s->env.save_failed(s->env.ctx);
    if (!f) { s->save_bad = s->save_told = 0; return; }
    if (++s->save_bad < 2 || s->save_told || s->lock_win) return;
    s->save_told = 1;
    const char *t = (f & SHELL_SAVE_CONFIG) ? "Settings could not be saved to the disk"
                  : (f & SHELL_SAVE_FULL) ? "The disk is full: files in /home are not saved" : "Files in /home could not be saved to the disk";
    const char *sub = (f & SHELL_SAVE_CONFIG) || !(f & SHELL_SAVE_FULL) ? "Changes are kept in RAM. See Settings > Storage"
                    : "Free some space, or limit /home in Settings > Storage";
    size_t n = strlen(t); if (n >= sizeof s->toast_text) n = sizeof s->toast_text - 1; memcpy(s->toast_text, t, n); s->toast_text[n] = 0;
    n = strlen(sub); if (n >= sizeof s->toast_sub) n = sizeof s->toast_sub - 1; memcpy(s->toast_sub, sub, n); s->toast_sub[n] = 0;
    s->toast_path[0] = 0;
    show_toast(s);
}

static void media_event(struct shell *s, const struct ntos_event *e)
{
    if (!s->env.media_text) return;
    s->toast_text[0] = s->toast_path[0] = s->toast_sub[0] = 0;
    if (s->env.media_text(s->env.ctx, (uint32_t)e->key, e->button, s->toast_text, sizeof s->toast_text, s->toast_path, sizeof s->toast_path,
                          s->toast_sub, sizeof s->toast_sub) || !s->toast_text[0]) return;
    s->toast_text[sizeof s->toast_text - 1] = s->toast_path[sizeof s->toast_path - 1] = s->toast_sub[sizeof s->toast_sub - 1] = 0;
    show_toast(s);
}

static void toast_event(struct shell *s, const struct ntos_event *e)
{
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        char path[sizeof s->toast_path];
        memcpy(path, s->toast_path, sizeof path);
        close_toast(s);
        if (path[0] && s->env.open_path) s->env.open_path(s->env.ctx, path);
    } else if (e->type == NTOS_EV_CLOSE) close_toast(s);
}

/* ------------------------------------------------------------------ about window */
static void draw_about(struct shell *s)
{
    struct ntos_surface surf; struct ntos_gc gc;
    if (!get_gc(s, s->about, &surf, &gc)) return;
    const struct ntos_theme *th = s->th;
    struct ntos_rect all = ntos_rect_make(0, 0, surf.width, surf.height);
    ntos_fill_rect(&gc, &all, th->bg);
    int x = NTOS_SPACE_L, w = surf.width - 2 * NTOS_SPACE_L, y = NTOS_SPACE_L;

    ntos_about_paint(&gc, th, th->is_dark, x, y, w);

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

/* ------------------------------------------------------------------ shut down sheet */
enum { PB_SHUT, PB_RESTART, PB_CANCEL, PB_LOCK, PB_COUNT };   /* Lock sits on the left: Tab goes round left to right */

static struct ntos_rect power_btn(int i)
{
    static const int W[PB_COUNT] = { 116, 104, 96, 80 };
    if (i == PB_LOCK) return ntos_rect_make(NTOS_SPACE_L, POWER_H - NTOS_SPACE_L - NTOS_CTRL_H, W[i], NTOS_CTRL_H);
    int x = POWER_W - NTOS_SPACE_L;
    for (int k = PB_CANCEL; k >= i; k--) x -= W[k] + (k == PB_CANCEL ? 0 : NTOS_SPACE_S);
    return ntos_rect_make(x, POWER_H - NTOS_SPACE_L - NTOS_CTRL_H, W[i], NTOS_CTRL_H);
}

static void draw_power(struct shell *s)
{
    struct ntos_surface surf; struct ntos_gc gc;
    if (!get_gc(s, s->power_win, &surf, &gc)) return;
    const struct ntos_theme *th = s->th;
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *h1 = ntos_font_get(NTOS_FONT_HEADING);
    struct ntos_rect all = ntos_rect_make(0, 0, surf.width, surf.height);
    ntos_fill_rect(&gc, &all, th->bg);
    int x = NTOS_SPACE_L, y = NTOS_SPACE_L;
    ntos_icon_draw(&gc, th, NTOS_ICON_POWER, x, y, 48);
    int tx = x + 48 + NTOS_SPACE_L;
    const char *head, *l1, *l2 = "";
    if (s->power_error) {
        head = "This computer could not be turned off";
        l1 = "Nothing was lost: you can keep working. If the problem";
        l2 = "persists, use the power button of the machine.";
    } else if (s->power_action) {
        head = s->power_action - 1 == NTOS_POWER_OFF ? "Shutting down..." : "Restarting...";
        l1 = "Waiting for open apps to close.";
    } else {
        head = "What should the computer do?";
        l1 = "Open apps are asked to close first.";
    }
    ntos_font_draw(&gc, h1, tx, y + 2, head, -1, th->text);
    ntos_font_draw(&gc, f, tx, y + 2 + ntos_font_height(h1) + 10, l1, -1, th->text_dim);
    if (l2[0]) ntos_font_draw(&gc, f, tx, y + 2 + ntos_font_height(h1) + 10 + ntos_font_line(f), l2, -1, th->text_dim);
    if (!s->power_action) {
        static const char *const L[PB_COUNT] = { "Shut down", "Restart", "Cancel", "Lock" };
        for (int i = 0; i < PB_COUNT; i++) {
            if (s->power_error && i != PB_CANCEL) continue;
            struct ntos_rect r = power_btn(i);
            uint32_t st = 0;
            if (i == s->power_sel) st |= NTOS_UI_DEFAULT | NTOS_UI_FOCUS;
            if (i == s->power_hover) st |= NTOS_UI_HOVER;
            ntos_ui_button(&gc, th, &r, s->power_error ? "Close" : L[i], st);
        }
    }
    present(s, s->power_win);
}

static void close_power(struct shell *s)
{
    if (!s->power_win) return;
    s->wm.destroy(s->wm.ctx, s->power_win);
    s->power_win = 0; s->power_action = 0; s->power_error = 0; s->power_hover = -1;
}

void shell_show_power(struct shell *s)
{
    if (s->power_win) { s->wm.activate(s->wm.ctx, s->power_win); return; }
    struct ntos_win_desc d = { "Shut down NTOS", NTOS_WIN_POS_AUTO, NTOS_WIN_POS_AUTO, POWER_W, POWER_H, NTOS_WIN_DECORATED, 0 };
    s->power_win = s->wm.create(s->wm.ctx, &d);
    if (s->power_win < 0) { s->power_win = 0; return; }
    s->power_hover = -1; s->power_sel = PB_SHUT; s->power_action = 0; s->power_error = 0;
    draw_power(s);
}

static int shell_own_window(const struct shell *s, int id)
{
    return id == s->wall || id == s->bar || id == s->menu || id == s->about || id == s->power_win || id == s->lock_win;
}

void shell_power(struct shell *s, int action)
{
    if (action != NTOS_POWER_OFF && action != NTOS_POWER_RESTART) return;
    if (s->power_action) return;
    close_menu(s);
    if (s->about) { s->wm.destroy(s->wm.ctx, s->about); s->about = 0; }
    s->power_error = 0;
    s->power_sent = 0;
    s->power_action = 1 + action;
    s->power_polls = 0;
    s->power_deadline = s->env.now_ms ? s->env.now_ms(s->env.ctx) + 3000 : 0;
    if (!s->power_win) {                                  /* started without the sheet: show the progress anyway */
        struct ntos_win_desc d = { "Shut down NTOS", NTOS_WIN_POS_AUTO, NTOS_WIN_POS_AUTO, POWER_W, POWER_H, NTOS_WIN_DECORATED, 0 };
        s->power_win = s->wm.create(s->wm.ctx, &d);
        if (s->power_win < 0) s->power_win = 0;
    }
    int n = s->wm.list(s->wm.ctx, s->snap, SHELL_MAX_WINS);
    s->nsnap = n;
    for (int i = 0; i < n; i++)
        if ((s->snap[i].state & WM_WIN_TASKBAR) && !shell_own_window(s, s->snap[i].id)) s->wm.request_close(s->wm.ctx, s->snap[i].id);
    if (s->power_win) draw_power(s);
}

/* while apps close: go once none is left or after 3 s; if the machine does not go down, say so */
static void power_step(struct shell *s)
{
    if (!s->power_action || s->power_sent) return;
    int left = 0;
    for (int i = 0; i < s->nsnap; i++)
        if ((s->snap[i].state & WM_WIN_TASKBAR) && !shell_own_window(s, s->snap[i].id)) left++;
    int late = s->env.now_ms ? s->env.now_ms(s->env.ctx) >= s->power_deadline : ++s->power_polls > 200;
    if (left && !late) return;
    int action = s->power_action - 1;
    s->power_sent = 1;
    int r = s->env.power ? s->env.power(s->env.ctx, action) : -1;
    if (r >= 0) return;
    s->power_sent = 0;
    s->power_action = 0;
    s->power_error = 1;
    s->power_sel = PB_CANCEL;
    if (s->power_win) draw_power(s);
}

static void power_pick(struct shell *s, int i)
{
    if (i == PB_CANCEL) close_power(s);
    else if (i == PB_LOCK) { close_power(s); shell_lock(s); }
    else shell_power(s, i == PB_SHUT ? NTOS_POWER_OFF : NTOS_POWER_RESTART);
}

static int power_btn_at(const struct shell *s, int x, int y)
{
    if (s->power_action) return -1;
    for (int i = 0; i < PB_COUNT; i++) {
        if (s->power_error && i != PB_CANCEL) continue;
        struct ntos_rect r = power_btn(i);
        if (ntos_rect_contains(&r, x, y)) return i;
    }
    return -1;
}

static void power_event(struct shell *s, const struct ntos_event *e)
{
    switch (e->type) {
    case NTOS_EV_CLOSE:
        if (!s->power_action) close_power(s);
        break;
    case NTOS_EV_MOUSE_MOVE: {
        int hv = power_btn_at(s, e->x, e->y);
        if (hv != s->power_hover) { s->power_hover = hv; draw_power(s); }
        break;
    }
    case NTOS_EV_MOUSE_DOWN:
        if (e->button == NTOS_BTN_LEFT) {
            int b = power_btn_at(s, e->x, e->y);
            if (b >= 0) power_pick(s, b);
        }
        break;
    case NTOS_EV_KEY_DOWN:
        if (s->power_action) break;
        if (e->key == 0x29) close_power(s);                                           /* Esc */
        else if (s->power_error) { if (e->key == 0x28) close_power(s); }
        else if (e->key == 0x4F || e->key == 0x2B) { s->power_sel = (s->power_sel + 1) % PB_COUNT; draw_power(s); }      /* Right, Tab */
        else if (e->key == 0x50) { s->power_sel = (s->power_sel + PB_COUNT - 1) % PB_COUNT; draw_power(s); }              /* Left */
        else if (e->key == 0x28) power_pick(s, s->power_sel);                           /* Enter */
        break;
    case NTOS_EV_FOCUS: draw_power(s); break;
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
            if (ntos_rect_contains(&s->clock_r, e->x, e->y)) hv = -2;
            for (int k = 0; k < s->ntask; k++) if (ntos_rect_contains(&s->task[k].r, e->x, e->y)) hv = k + 1;
        }
        if (hv != s->hover) { s->hover = hv; draw_taskbar(s); }
    }
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        if (hv == -1) shell_toggle_menu(s);
        else if (hv == -2) { shell_toggle_calendar(s); draw_taskbar(s); }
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

/* the screen changed size: the wm already resized the desktop window; follow with the taskbar and work area */
static void screen_resized(struct shell *s)
{
    struct ntos_screen_info si;
    s->wm.screen_info(s->wm.ctx, &si);
    if (si.width == s->w && si.height == s->h) return;
    s->w = si.width; s->h = si.height;
    close_toast(s);                                                    /* it was placed for the old size */
    close_cal(s);
    s->wm.set(s->wm.ctx, s->bar, NTOS_WINP_SIZE, (uint64_t)(uint32_t)s->w | (uint64_t)NTOS_TASKBAR_H << 32);
    s->wm.set(s->wm.ctx, s->bar, NTOS_WINP_POS, (uint64_t)(uint32_t)(s->h - NTOS_TASKBAR_H) << 32);
    struct ntos_rect work = ntos_rect_make(0, 0, s->w, s->h - NTOS_TASKBAR_H);
    s->wm.set_work_area(s->wm.ctx, &work);
    if (s->menu) close_menu(s);
    draw_wallpaper(s);
    draw_taskbar(s);
    if (s->lock_win) {
        s->wm.set(s->wm.ctx, s->lock_win, NTOS_WINP_SIZE, (uint64_t)(uint32_t)s->w | (uint64_t)(uint32_t)s->h << 32);
        draw_lock(s);
    }
}

/* ------------------------------------------------------------------ public */
int shell_init(struct shell *s, const struct ntos_wm_client *wm, const struct shell_env *env,
               const struct ntos_theme *th)
{
    memset(s, 0, sizeof *s);
    s->wm = *wm; s->env = *env; s->th = th;
    s->menu_hover = s->menu_sel = -1;
    s->power_hover = -1;
    s->clock24 = 1;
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

/* ------------------------------------------------------------------ lock screen */
#define LOCK_FIELD_W 280
static void time_text(const struct shell *s, char *t)
{
    int n = 0, hr = s->time.hour;
    if (!s->clock24) hr = hr % 12 ? hr % 12 : 12;
    if (s->clock24) n += fmt2(t + n, hr);
    else { if (hr >= 10) t[n++] = (char)('0' + hr / 10); t[n++] = (char)('0' + hr % 10); }
    t[n++] = ':'; n += fmt2(t + n, s->time.min);
    if (!s->clock24) { t[n++] = ' '; t[n++] = s->time.hour >= 12 ? 'P' : 'A'; t[n++] = 'M'; }
    t[n] = 0;
}

static struct ntos_rect lock_field(const struct shell *s)
{
    return ntos_rect_make((s->w - LOCK_FIELD_W) / 2, s->h / 2 + 40, LOCK_FIELD_W, 34);
}

static void draw_lock(struct shell *s)
{
    struct ntos_surface surf; struct ntos_gc gc;
    if (!get_gc(s, s->lock_win, &surf, &gc)) return;
    const struct ntos_theme *th = s->th;
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *h1 = ntos_font_get(NTOS_FONT_HEADING);
    struct ntos_rect all = ntos_rect_make(0, 0, surf.width, surf.height);
    int pic = 0;
    if (s->wall_style == NTOS_WALL_PICTURE && s->env.wall_image) {      /* your picture behind the lock, veiled so the text reads */
        int pw = 0, ph = 0; uint32_t serial = 0;
        const uint32_t *px = s->env.wall_image(s->env.ctx, &pw, &ph, &serial);
        if (px && pw > 0 && ph > 0) { cover(px, pw, ph, &surf); ntos_fill_rect(&gc, &all, ntos_scale_alpha(th->desktop_bottom, 170)); pic = 1; }
    }
    if (!pic) ntos_gradient_v(&gc, &all, th->desktop_top, th->desktop_bottom);
    s->lock_pic = pic;
    int cx = surf.width / 2, lh = 72, lw = ntos_logo_width(lh);
    struct ntos_rect glow = ntos_rect_make(cx - lh, surf.height / 2 - 150 - lh / 2, lh * 2, lh * 2);
    ntos_round_rect(&gc, &glow, glow.w / 2, ntos_scale_alpha(th->accent_soft, 110), 0);
    ntos_logo_draw(&gc, th, th->is_dark ? NTOS_LOGO_DARK : NTOS_LOGO_LIGHT, cx - lw / 2, surf.height / 2 - 150, lh);
    char t[12];
    time_text(s, t);
    char d[40]; int dn = 0;
    const char *dw = k_days[(unsigned)s->time.wday % 7], *mo = k_months[(unsigned)s->time.mon % 12];
    for (int i = 0; dw[i]; i++) d[dn++] = dw[i];
    d[dn++] = ' ';
    if (s->time.mday >= 10) d[dn++] = (char)('0' + s->time.mday / 10);
    d[dn++] = (char)('0' + s->time.mday % 10);
    d[dn++] = ' ';
    for (int i = 0; mo[i]; i++) d[dn++] = mo[i];
    d[dn] = 0;
    int y = surf.height / 2 - 30;
    ntos_font_draw(&gc, h1, cx - ntos_font_width(h1, t, -1) / 2, y, t, -1, th->text);
    ntos_font_draw(&gc, f, cx - ntos_font_width(f, d, -1) / 2, y + ntos_font_height(h1) + 4, d, -1, th->text_dim);
    struct ntos_rect fr = lock_field(s);
    const char *msg;
    if (s->lock_haspw) {
        char dots[SHELL_PW_MAX + 1];
        for (int i = 0; i < s->lock_len; i++) dots[i] = '*';
        dots[s->lock_len] = 0;
        ntos_ui_textfield(&gc, th, &fr, dots, "Password", s->lock_len, NTOS_UI_FOCUS);
        msg = s->lock_err ? "Wrong password. Try again." : "Type your password and press Enter.";
    } else msg = "Locked. Press Enter to unlock.";
    ntos_font_draw(&gc, f, cx - ntos_font_width(f, msg, -1) / 2, fr.y + fr.h + 14, msg, -1, s->lock_err ? th->danger : th->text_dim);
    present(s, s->lock_win);
}

void shell_lock(struct shell *s)
{
    if (s->lock_win) return;
    if (s->menu) close_menu(s);
    struct ntos_win_desc d = { "Locked", 0, 0, s->w, s->h, NTOS_WIN_LOCK, 0 };
    int id = s->wm.create(s->wm.ctx, &d);
    if (id <= 0) return;
    s->lock_win = id; s->locked_idle = 0;
    s->lock_len = 0; s->lock_pw[0] = 0; s->lock_err = 0;
    s->lock_haspw = s->env.lock_has_password ? s->env.lock_has_password(s->env.ctx) : 0;
    draw_lock(s);
}

int shell_locked(const struct shell *s) { return s->lock_win != 0; }
void shell_set_idle_lock(struct shell *s, int seconds) { s->lock_idle_s = seconds > 0 ? seconds : 0; }

static void lock_try(struct shell *s)
{
    if (s->lock_haspw && !(s->env.lock_check && s->env.lock_check(s->env.ctx, s->lock_pw))) {
        s->lock_err = 1;
    } else {
        s->wm.destroy(s->wm.ctx, s->lock_win);
        s->lock_win = 0;
    }
    for (int i = 0; i < (int)sizeof s->lock_pw; i++) s->lock_pw[i] = 0;    /* never keep the typed password */
    s->lock_len = 0;
    if (s->lock_win) draw_lock(s);
}

static void lock_event(struct shell *s, const struct ntos_event *e)
{
    if (e->type != NTOS_EV_KEY_DOWN) return;
    if (e->key == 0x28 || e->key == 0x58) { lock_try(s); return; }                  /* Enter */
    if (e->key == 0x2A) { if (s->lock_len) s->lock_pw[--s->lock_len] = 0; }        /* Backspace */
    else if (e->key == 0x29) { s->lock_len = 0; s->lock_pw[0] = 0; }               /* Esc */
    else if (e->codepoint >= 0x20 && e->codepoint < 0x7F && !(e->mods & (NTOS_MOD_CTRL | NTOS_MOD_ALT | NTOS_MOD_SUPER)) &&
             s->lock_len < SHELL_PW_MAX) {
        s->lock_pw[s->lock_len++] = (char)e->codepoint;
        s->lock_pw[s->lock_len] = 0;
    } else return;
    s->lock_err = 0;
    draw_lock(s);
}

void shell_set_theme(struct shell *s, const struct ntos_theme *th)
{
    s->th = th;
    draw_wallpaper(s);
    draw_taskbar(s);
    if (s->menu) draw_menu(s);
    if (s->about) draw_about(s);
    if (s->power_win) draw_power(s);
    if (s->lock_win) draw_lock(s);
    if (s->toast_win) draw_toast(s);
    if (s->cal_win) draw_cal(s);
}

void shell_set_clock24(struct shell *s, int clock24)
{
    if (s->clock24 == clock24) return;
    s->clock24 = clock24;
    draw_taskbar(s);
    if (s->lock_win) draw_lock(s);
}

void shell_shutdown(struct shell *s)
{
    if (s->menu) s->wm.destroy(s->wm.ctx, s->menu);
    if (s->about) s->wm.destroy(s->wm.ctx, s->about);
    if (s->power_win) s->wm.destroy(s->wm.ctx, s->power_win);
    if (s->lock_win) s->wm.destroy(s->wm.ctx, s->lock_win);
    s->lock_win = 0;
    if (s->bar) s->wm.destroy(s->wm.ctx, s->bar);
    if (s->wall) s->wm.destroy(s->wm.ctx, s->wall);
    s->menu = s->about = s->bar = s->wall = s->power_win = 0;
}

void shell_poll(struct shell *s)
{
    struct ntos_event e;
    /* menu/about may be destroyed while handling their own events: re-read ids each time */
    while (s->bar && s->wm.next_event(s->wm.ctx, s->bar, &e)) bar_event(s, &e);
    while (s->menu && s->wm.next_event(s->wm.ctx, s->menu, &e)) menu_event(s, &e);
    while (s->about && s->wm.next_event(s->wm.ctx, s->about, &e)) about_event(s, &e);
    while (s->power_win && s->wm.next_event(s->wm.ctx, s->power_win, &e)) power_event(s, &e);
    while (s->lock_win && s->wm.next_event(s->wm.ctx, s->lock_win, &e)) lock_event(s, &e);
    while (s->toast_win && s->wm.next_event(s->wm.ctx, s->toast_win, &e)) toast_event(s, &e);
    while (s->cal_win && s->wm.next_event(s->wm.ctx, s->cal_win, &e)) { int was = s->cal_win; cal_event(s, &e); if (!s->cal_win && was) draw_taskbar(s); }
    while (s->wall && s->wm.next_event(s->wm.ctx, s->wall, &e))
        if (e.type == NTOS_EV_RESIZE) screen_resized(s);                  /* live display mode change */
        else if (e.type == NTOS_EV_KEY_DOWN && e.key == NTOS_KEY_PRINTSCREEN && s->env.screenshot) screenshot(s, (e.mods & NTOS_MOD_ALT) != 0);
        else if (e.type == NTOS_EV_KEY_DOWN && e.key == 0x0F && (e.mods & NTOS_MOD_SUPER)) shell_lock(s);   /* Win+L */
        else if (e.type == NTOS_EV_KEY_DOWN && (e.key == NTOS_KEY_POWER || e.key == NTOS_KEY_SLEEP)) power_key(s, e.key);
        else if (e.type == NTOS_EV_MEDIA) media_event(s, &e);
    if (s->toast_win && s->env.now_ms && s->env.now_ms(s->env.ctx) >= s->toast_until) close_toast(s);
    save_check(s);
    if (s->lock_idle_s > 0 && !s->lock_win && !s->power_action && s->env.idle_ms &&
        s->env.idle_ms(s->env.ctx) >= (uint64_t)s->lock_idle_s * 1000) { shell_lock(s); s->locked_idle = 1; }

    if (s->wm.get_theme) {                                /* system theme changed (Settings) */
        uint32_t code = s->wm.get_theme(s->wm.ctx);
        const struct ntos_theme *th = ntos_theme_for_code(code);
        int wall = (int)NTOS_THEME_WALL(code) < NTOS_WALL_COUNT ? (int)NTOS_THEME_WALL(code) : 0;
        if (th != s->th || wall != s->wall_style) { s->wall_style = wall; shell_set_theme(s, th); }
    }
    if (s->wall_style == NTOS_WALL_PICTURE && s->env.wall_image) {     /* a new picture was chosen */
        int pw, ph; uint32_t serial = 0;
        s->env.wall_image(s->env.ctx, &pw, &ph, &serial);
        if (serial != s->wall_serial) draw_wallpaper(s);
    }
    bool changed = false;
    if (s->env.get_time) {
        s->env.get_time(s->env.ctx, &s->time);
        if (s->time.min != s->drawn_time.min || s->time.hour != s->drawn_time.hour || s->time.mday != s->drawn_time.mday) {
            s->drawn_time = s->time;
            changed = true;
        }
    }
    refresh_snapshot(s, &changed);
    if (changed) { draw_taskbar(s); if (s->lock_win) draw_lock(s); }
    power_step(s);
}
