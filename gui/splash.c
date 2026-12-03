/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "splash.h"
#include "logo.h"

/* Layout in thousandths of the screen height, measured from the mockup. */
#define L_LOGO_H      268
#define L_LOGO_TOP    200
#define L_CAP_H        84
#define L_CAP_TOP     533
#define L_SUB_CY      667
#define L_BAR_W       333
#define L_BAR_CY      754
#define L_STATUS_CY   805

struct lay {
    int w, h, cx;
    int logo_h, logo_y, cap, cap_y, wm_w, sub_cy, bar_w, bar_t, bar_x, bar_y, status_cy;
    const struct ntos_font *font;
};

static void layout(const struct ntos_surface *s, struct lay *l)
{
    l->w = s->width; l->h = s->height; l->cx = s->width / 2;
    l->logo_h = l->h * L_LOGO_H / 1000;
    l->logo_y = l->h * L_LOGO_TOP / 1000;
    l->cap = l->h * L_CAP_H / 1000;
    l->cap_y = l->h * L_CAP_TOP / 1000;
    l->wm_w = ntos_wordmark_width(l->cap);
    l->sub_cy = l->h * L_SUB_CY / 1000;
    l->bar_w = l->h * L_BAR_W / 1000;
    l->bar_t = l->h * 62 / 10000 < 3 ? 3 : l->h * 62 / 10000;
    l->bar_x = l->cx - l->bar_w / 2;
    l->bar_y = l->h * L_BAR_CY / 1000 - l->bar_t / 2;
    l->status_cy = l->h * L_STATUS_CY / 1000;
    l->font = ntos_font_get(l->h >= 1000 ? NTOS_FONT_UI_LARGE : l->h >= 560 ? NTOS_FONT_UI : NTOS_FONT_UI_SMALL);
}

static const struct ntos_theme *theme_of(int id) { return id == NTOS_SPLASH_DARK ? &ntos_theme_dark : &ntos_theme_light; }

static void draw_bar(struct ntos_gc *gc, const struct ntos_theme *th, const struct lay *l, int permille)
{
    if (permille < 0) permille = 0;
    if (permille > 1000) permille = 1000;
    struct ntos_rect track = ntos_rect_make(l->bar_x, l->bar_y, l->bar_w, l->bar_t);
    ntos_round_rect(gc, &track, l->bar_t / 2, th->track, 0);
    int fw = (int)((long)l->bar_w * permille / 1000);
    if (fw > 0) {
        if (fw < l->bar_t) fw = l->bar_t;
        struct ntos_rect fill = ntos_rect_make(l->bar_x, l->bar_y, fw, l->bar_t);
        ntos_round_rect(gc, &fill, l->bar_t / 2, th->accent, 0);
    }
}

static int track8_for(const struct ntos_font *f) { return ntos_font_height(f) / 2; }

static void draw_status(struct ntos_gc *gc, const struct ntos_theme *th, const struct lay *l, const char *status)
{
    if (!status || !*status) return;
    int len = (int)strlen(status), tr = track8_for(l->font);
    int w = ntos_font_width_spaced(l->font, status, len, tr);
    ntos_font_draw_spaced(gc, l->font, l->cx - w / 2, l->status_cy - ntos_font_height(l->font) / 2, status, len, tr, th->text_dim);
}

void ntos_splash_draw(struct ntos_gc *gc, int theme, int permille, const char *status)
{
    const struct ntos_theme *th = theme_of(theme);
    struct lay l;
    layout(gc->surf, &l);
    struct ntos_rect all = ntos_rect_make(0, 0, l.w, l.h);
    ntos_fill_rect(gc, &all, th->splash_bg);
    int lw = ntos_logo_width(l.logo_h);
    ntos_logo_draw(gc, th, theme == NTOS_SPLASH_DARK ? NTOS_LOGO_DARK : NTOS_LOGO_LIGHT, l.cx - lw / 2, l.logo_y, l.logo_h);
    ntos_wordmark_draw(gc, th, l.cx - l.wm_w / 2, l.cap_y, l.cap);
    /* subtitle: letter-spaced to the wordmark's width */
    static const char sub[] = "NTF OPERATING SYSTEM";
    int n = (int)sizeof sub - 1, nat = ntos_font_width_spaced(l.font, sub, n, 0);
    int tr = (l.wm_w - nat) * 8 / (n - 1);
    ntos_font_draw_spaced(gc, l.font, l.cx - l.wm_w / 2, l.sub_cy - ntos_font_height(l.font) / 2, sub, n, tr, th->text_dim);
    draw_bar(gc, th, &l, permille);
    draw_status(gc, th, &l, status);
}

void ntos_splash_update_progress(struct ntos_gc *gc, int theme, int permille, const char *status, struct ntos_rect *dirty)
{
    const struct ntos_theme *th = theme_of(theme);
    struct lay l;
    layout(gc->surf, &l);
    int pad = l.bar_t + 2, lh = ntos_font_height(l.font) + 4;
    struct ntos_rect r = ntos_rect_make(l.bar_x - pad, l.bar_y - pad, l.bar_w + 2 * pad,
                                        (l.status_cy + lh / 2 + 2) - (l.bar_y - pad));
    /* the status text can be wider than the bar: widen the rectangle to the whole text row */
    struct ntos_rect row = ntos_rect_make(l.cx - l.h * 400 / 1000, l.status_cy - lh / 2, l.h * 800 / 1000, lh);
    r = ntos_rect_union(&r, &row);
    struct ntos_rect old = ntos_gc_push_clip(gc, &r);
    ntos_fill_rect(gc, &r, th->splash_bg);
    draw_bar(gc, th, &l, permille);
    draw_status(gc, th, &l, status);
    ntos_gc_restore_clip(gc, old);
    if (dirty) *dirty = r;
}
