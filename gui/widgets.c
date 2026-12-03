/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "widgets.h"

void ntos_ui_titlebar_buttons(const struct ntos_rect *o, struct ntos_rect *close,
                              struct ntos_rect *min, struct ntos_rect *max)
{
    int m = (NTOS_TITLEBAR_H - NTOS_TITLE_BTN) / 2;
    int x = o->x + o->w - m - NTOS_TITLE_BTN;
    *close = ntos_rect_make(x, o->y + m, NTOS_TITLE_BTN, NTOS_TITLE_BTN);
    *max   = ntos_rect_make(x - NTOS_TITLE_BTN - 2, o->y + m, NTOS_TITLE_BTN, NTOS_TITLE_BTN);
    *min   = ntos_rect_make(x - 2 * (NTOS_TITLE_BTN + 2), o->y + m, NTOS_TITLE_BTN, NTOS_TITLE_BTN);
}

struct ntos_rect ntos_ui_window_client(const struct ntos_rect *o)
{
    return ntos_rect_make(o->x + 1, o->y + NTOS_TITLEBAR_H + 1, o->w - NTOS_WIN_CHROME_W,
                          o->h - NTOS_WIN_CHROME_H);
}

void ntos_ui_window_shadow(struct ntos_gc *gc, const struct ntos_theme *th,
                           const struct ntos_rect *o, bool focused)
{
    /* keep shadow under the rounded corners; the opaque body hides the rest */
    struct ntos_rect hole = ntos_rect_inset(*o, NTOS_WIN_RADIUS);
    ntos_shadow(gc, o, focused ? NTOS_SHADOW_BLUR : NTOS_SHADOW_BLUR_INACTIVE, 0,
                focused ? NTOS_SHADOW_DY : NTOS_SHADOW_DY_INACTIVE,
                focused ? th->shadow : th->shadow_inactive, &hole);
}

void ntos_ui_window_chrome(struct ntos_gc *gc, const struct ntos_theme *th,
                           const struct ntos_rect *outer, const char *title,
                           bool focused, int hover_btn, bool show_max)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_TITLE);
    struct ntos_rect o = *outer;
    ntos_color tcol = focused ? th->title_active : th->title_inactive;

    /* body with border, then the title bar on top (top corners rounded) */
    ntos_round_rect(gc, &o, NTOS_WIN_RADIUS, th->bg, th->border);
    struct ntos_rect tb = ntos_rect_make(o.x + 1, o.y + 1, o.w - 2, NTOS_TITLEBAR_H - 1);
    ntos_round_rect_top(gc, &tb, NTOS_WIN_RADIUS - 1, tcol);
    ntos_hline(gc, o.x + 1, o.y + NTOS_TITLEBAR_H, o.w - 2, th->border);

    struct ntos_rect cb, mb, xb;
    ntos_ui_titlebar_buttons(&o, &cb, &mb, &xb);
    int ty = o.y + (NTOS_TITLEBAR_H - ntos_font_height(f)) / 2;
    ntos_font_draw_ellipsis(gc, f, o.x + NTOS_SPACE_L, ty, title, -1,
                            mb.x - o.x - NTOS_SPACE_L - NTOS_SPACE_S,
                            focused ? th->title_text_active : th->title_text_inactive);

    ntos_color ic = focused ? th->text_dim : th->text_disabled;
    struct ntos_rect *bs[3] = { &cb, &mb, &xb };
    for (int i = 0; i < 3; i++) {
        struct ntos_rect b = *bs[i];
        if (i == 2 && !show_max) continue;
        bool hov = hover_btn == i + 1;
        ntos_color glyph = ic;
        if (hov) {
            ntos_round_rect(gc, &b, NTOS_CTRL_RADIUS, i == 0 ? th->danger : th->surface_alt, 0);
            glyph = i == 0 ? th->danger_text : th->text;
        }
        int cx = b.x + b.w / 2, cy = b.y + b.h / 2;
        if (i == 0) {
            ntos_line_aa(gc, cx - 4, cy - 4, cx + 4, cy + 4, glyph);
            ntos_line_aa(gc, cx - 4, cy + 4, cx + 4, cy - 4, glyph);
        } else if (i == 1) {
            ntos_hline(gc, cx - 5, cy + 3, 10, glyph);
        } else {
            struct ntos_rect sq = ntos_rect_make(cx - 5, cy - 5, 10, 10);
            ntos_rect_outline(gc, &sq, glyph);
        }
    }
}

struct ntos_rect ntos_ui_window_frame(struct ntos_gc *gc, const struct ntos_theme *th,
                                      const struct ntos_rect *outer, const char *title,
                                      bool focused, int hover_btn)
{
    ntos_ui_window_shadow(gc, th, outer, focused);
    ntos_ui_window_chrome(gc, th, outer, title, focused, hover_btn, true);
    return ntos_ui_window_client(outer);
}

void ntos_ui_button(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                    const char *label, uint32_t st)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    ntos_color bg, fg, bd;
    if (st & NTOS_UI_DEFAULT) {
        bg = (st & NTOS_UI_PRESSED) ? th->accent_press : (st & NTOS_UI_HOVER) ? th->accent_hover : th->accent;
        fg = th->accent_text; bd = bg;
    } else {
        bg = (st & NTOS_UI_PRESSED) ? th->btn_press : (st & NTOS_UI_HOVER) ? th->btn_hover : th->btn;
        fg = th->text; bd = th->border;
    }
    if (st & NTOS_UI_DISABLED) {
        bg = th->surface_alt; fg = th->text_disabled; bd = th->border;
    }
    ntos_round_rect(gc, r, NTOS_CTRL_RADIUS, bg, bd);
    if ((st & NTOS_UI_FOCUS) && !(st & NTOS_UI_DISABLED)) {
        struct ntos_rect fr = ntos_rect_inset(*r, -2);
        ntos_round_rect(gc, &fr, NTOS_CTRL_RADIUS + 2, 0, ntos_scale_alpha(th->accent, 160));
    }
    int w = ntos_font_width(f, label, -1);
    struct ntos_rect old = ntos_gc_push_clip(gc, r);
    ntos_font_draw(gc, f, r->x + (r->w - w) / 2, r->y + (r->h - ntos_font_height(f)) / 2, label, -1, fg);
    ntos_gc_restore_clip(gc, old);
}

void ntos_ui_textfield(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                       const char *text, const char *placeholder, int caret, uint32_t st)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    bool focus = st & NTOS_UI_FOCUS;
    ntos_round_rect(gc, r, NTOS_CTRL_RADIUS, th->surface, focus ? th->accent : th->border);
    if (focus) {
        struct ntos_rect ring = ntos_rect_inset(*r, 1);
        ntos_round_rect(gc, &ring, NTOS_CTRL_RADIUS - 1, 0, ntos_scale_alpha(th->accent, 90));
    }
    struct ntos_rect in = ntos_rect_make(r->x + NTOS_SPACE_M - 2, r->y + 2, r->w - 2 * NTOS_SPACE_M + 4, r->h - 4);
    struct ntos_rect old = ntos_gc_push_clip(gc, &in);
    int ty = r->y + (r->h - ntos_font_height(f)) / 2;
    int len = (int)strlen(text);
    if (len == 0 && placeholder && !focus)
        ntos_font_draw(gc, f, r->x + NTOS_SPACE_M, ty, placeholder, -1, th->text_dim);
    else
        ntos_font_draw(gc, f, r->x + NTOS_SPACE_M, ty, text, len, th->text);
    if (focus && caret >= 0) {
        if (caret > len) caret = len;
        int cx = r->x + NTOS_SPACE_M + ntos_font_width(f, text, caret);
        ntos_vline(gc, cx, r->y + 7, r->h - 14, th->accent);
    }
    ntos_gc_restore_clip(gc, old);
}

void ntos_ui_list(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                  const char *const *items, int count, int selected, int hover, int first)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    ntos_round_rect(gc, r, NTOS_CTRL_RADIUS, th->surface, th->border);
    struct ntos_rect in = ntos_rect_inset(*r, 1);
    struct ntos_rect old = ntos_gc_push_clip(gc, &in);
    int y = r->y + NTOS_SPACE_XS;
    for (int i = first; i < count && y < r->y + r->h; i++, y += NTOS_ROW_H) {
        struct ntos_rect row = ntos_rect_make(r->x + NTOS_SPACE_XS + 1, y, r->w - 2 * NTOS_SPACE_XS - 2, NTOS_ROW_H - 2);
        ntos_color fg = th->text;
        if (i == selected) {
            ntos_round_rect(gc, &row, NTOS_CTRL_RADIUS - 1, th->accent_soft, 0);
            fg = th->text;
            struct ntos_rect bar = ntos_rect_make(row.x + 3, row.y + 6, 3, row.h - 12);
            ntos_round_rect(gc, &bar, 1, th->accent, 0);
        } else if (i == hover) {
            ntos_round_rect(gc, &row, NTOS_CTRL_RADIUS - 1, th->surface_alt, 0);
        }
        ntos_font_draw_ellipsis(gc, f, row.x + NTOS_SPACE_M, row.y + (row.h - ntos_font_height(f)) / 2,
                                items[i], -1, row.w - 2 * NTOS_SPACE_M, fg);
    }
    ntos_gc_restore_clip(gc, old);
}

void ntos_ui_checkbox(struct ntos_gc *gc, const struct ntos_theme *th, int x, int y,
                      const char *label, uint32_t st)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    struct ntos_rect b = ntos_rect_make(x, y, NTOS_CHECK_SIZE, NTOS_CHECK_SIZE);
    bool on = st & NTOS_UI_CHECKED;
    ntos_round_rect(gc, &b, 5, on ? th->accent : th->surface, on ? th->accent : th->border);
    if (on) {
        ntos_line_aa(gc, x + 5, y + 9, x + 8, y + 12, th->accent_text);
        ntos_line_aa(gc, x + 8, y + 12, x + 13, y + 6, th->accent_text);
    }
    ntos_font_draw(gc, f, x + NTOS_CHECK_SIZE + NTOS_SPACE_S, y + (NTOS_CHECK_SIZE - ntos_font_height(f)) / 2,
                   label, -1, (st & NTOS_UI_DISABLED) ? th->text_disabled : th->text);
}

void ntos_ui_progress(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                      int value, int max)
{
    ntos_round_rect(gc, r, r->h / 2, th->surface_alt, 0);
    if (max <= 0 || value <= 0) return;
    if (value > max) value = max;
    int w = (int)((long)r->w * value / max);
    if (w < r->h) w = r->h;
    struct ntos_rect fr = ntos_rect_make(r->x, r->y, w, r->h);
    ntos_round_rect(gc, &fr, r->h / 2, th->accent, 0);
}

void ntos_ui_scrollbar(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                       int pos, int visible, int total)
{
    if (total <= visible || total <= 0) return;
    int th_h = (int)((long)r->h * visible / total);
    if (th_h < 24) th_h = 24;
    int range = r->h - th_h;
    int ty = r->y + (int)((long)range * pos / (total - visible));
    struct ntos_rect t = ntos_rect_make(r->x + (r->w - NTOS_SCROLL_W) / 2, ty, NTOS_SCROLL_W, th_h);
    ntos_round_rect(gc, &t, NTOS_SCROLL_W / 2, ntos_scale_alpha(th->text_dim, 150), 0);
}
