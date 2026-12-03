/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Desktop mock-up built only from the gui/ toolkit.
 *   demo_desktop.exe                       interactive window (T = toggle theme, Esc = quit)
 *   demo_desktop.exe --headless --theme light|dark --out file.png [--data dir]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host.h"
#include "../gui/widgets.h"
#include "../gui/image/image.h"

#define SW 1024
#define SH 768

struct state {
    const struct ntos_theme *th;
    int hover_btn;          /* 0 none, 1 primary, 2 secondary */
    int hover_item;
    int selected;
    int caret;
    int title_hover;        /* hover over front-window title buttons */
    struct ntos_surface photo; /* decoded sample image (optional) */
    int have_photo;
};

static const char *k_items[] = { "Wallpaper and colours", "Display", "Sound", "Network",
                                 "Keyboard and mouse", "Date and time", "About this computer" };

static struct ntos_rect front_rect(void) { return ntos_rect_make(430, 120, 520, 480); }
static struct ntos_rect back_rect(void)  { return ntos_rect_make(70, 70, 470, 360); }

static void wallpaper(struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct ntos_rect all = ntos_rect_make(0, 0, SW, SH);
    ntos_gradient_v(gc, &all, th->desktop_top, th->desktop_bottom);
    /* a few large, soft discs for depth */
    struct ntos_rect a = ntos_rect_make(640, -160, 520, 520), b = ntos_rect_make(-140, 380, 620, 620),
                     c = ntos_rect_make(380, 460, 360, 360);
    ntos_round_rect(gc, &a, 260, ntos_scale_alpha(th->accent, 46), 0);
    ntos_round_rect(gc, &b, 310, ntos_scale_alpha(th->accent_soft, 120), 0);
    ntos_round_rect(gc, &c, 180, ntos_scale_alpha(th->accent_hover, 30), 0);
}

static void taskbar(struct ntos_gc *gc, const struct ntos_theme *th)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION);
    struct ntos_rect bar = ntos_rect_make(0, SH - NTOS_TASKBAR_H, SW, NTOS_TASKBAR_H);
    ntos_fill_rect(gc, &bar, th->taskbar);
    ntos_hline(gc, 0, bar.y, SW, th->taskbar_border);

    /* start button: accent tile with a four-square mark */
    struct ntos_rect sb = ntos_rect_make(NTOS_SPACE_M, bar.y + 8, NTOS_START_BTN_W, NTOS_TASKBAR_H - 16);
    ntos_round_rect(gc, &sb, NTOS_CTRL_RADIUS + 2, th->accent, 0);
    int cx = sb.x + sb.w / 2, cy = sb.y + sb.h / 2;
    for (int i = 0; i < 4; i++) {
        struct ntos_rect q = ntos_rect_make(cx - 8 + (i & 1) * 9, cy - 8 + (i >> 1) * 9, 7, 7);
        ntos_round_rect(gc, &q, 2, th->accent_text, 0);
    }

    /* running apps */
    static const char *apps[2] = { "Notes", "Settings" };
    int x = sb.x + sb.w + NTOS_SPACE_L;
    for (int i = 0; i < 2; i++) {
        struct ntos_rect it = ntos_rect_make(x, bar.y + 8, 132, NTOS_TASKBAR_H - 16);
        ntos_round_rect(gc, &it, NTOS_CTRL_RADIUS, i == 1 ? th->taskbar_active : th->taskbar_hover, 0);
        struct ntos_rect ic = ntos_rect_make(it.x + 10, it.y + (it.h - 16) / 2, 16, 16);
        ntos_round_rect(gc, &ic, 5, i ? th->accent : th->text_dim, 0);
        ntos_font_draw(gc, f, it.x + 36, it.y + (it.h - ntos_font_height(f)) / 2, apps[i], -1, th->text);
        if (i == 1) {
            struct ntos_rect u = ntos_rect_make(it.x + it.w / 2 - 10, it.y + it.h - 3, 20, 3);
            ntos_round_rect(gc, &u, 1, th->accent, 0);
        }
        x += it.w + NTOS_SPACE_S;
    }

    /* clock */
    const char *t = "10:42", *dte = "Thu 3 Dec";
    int tw = ntos_font_width(f, t, -1), dw = ntos_font_width(cap, dte, -1);
    int w = tw > dw ? tw : dw;
    int rx = SW - NTOS_SPACE_L - w;
    ntos_font_draw(gc, f, rx + (w - tw), bar.y + 7, t, -1, th->text);
    ntos_font_draw(gc, cap, rx + (w - dw), bar.y + 7 + ntos_font_height(f) + 1, dte, -1, th->text_dim);
    /* tray dots */
    for (int i = 0; i < 3; i++) {
        struct ntos_rect d = ntos_rect_make(rx - 28 - i * 22, bar.y + (NTOS_TASKBAR_H - 10) / 2, 10, 10);
        ntos_round_rect(gc, &d, 5, i == 0 ? th->text : th->text_dim, 0);
    }
}

static void notes_window(struct ntos_gc *gc, struct state *s)
{
    const struct ntos_theme *th = s->th;
    struct ntos_rect o = back_rect();
    struct ntos_rect cl = ntos_ui_window_frame(gc, th, &o, "Notes - release.txt", false, 0);
    struct ntos_rect old = ntos_gc_push_clip(gc, &cl);
    const struct ntos_font *h = ntos_font_get(NTOS_FONT_HEADING), *m = ntos_font_get(NTOS_FONT_CODE),
                           *b = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION);
    int x = cl.x + NTOS_SPACE_L, y = cl.y + NTOS_SPACE_M;
    ntos_font_draw(gc, h, x, y, "Release checklist", -1, th->text);
    y += ntos_font_line(h) + NTOS_SPACE_S;
    ntos_font_draw(gc, b, x, y, "Everything below is drawn with the NTOS toolkit.", -1, th->text_dim);
    y += ntos_font_line(b) + NTOS_SPACE_M;
    static const char *code[] = { "$ ntos build --release", "compiling gui/draw.c ........ ok",
                                  "compiling gui/font.c ........ ok", "image: bmp png jpeg ........ ok",
                                  "size: 41 280 bytes (-Os)" };
    struct ntos_rect box = ntos_rect_make(x, y, 250, 5 * ntos_font_line(m) + 2 * NTOS_SPACE_S);
    ntos_round_rect(gc, &box, NTOS_CTRL_RADIUS, th->surface, th->border);
    for (int i = 0; i < 5; i++)
        ntos_font_draw(gc, m, box.x + NTOS_SPACE_M, box.y + NTOS_SPACE_S + i * ntos_font_line(m), code[i], -1,
                       i == 0 ? th->accent : th->text);
    if (s->have_photo) {
        struct ntos_rect pr = ntos_rect_make(box.x + box.w + NTOS_SPACE_L, y, 150, 100);
        ntos_blit_scaled(gc, &pr, &s->photo, NULL);
        ntos_round_rect(gc, &pr, NTOS_CTRL_RADIUS, 0, th->border);
        ntos_font_draw(gc, cap, pr.x, pr.y + pr.h + 4, "decoded from JPEG", -1, th->text_dim);
    }
    y = box.y + box.h + NTOS_SPACE_M;
    ntos_ui_checkbox(gc, th, x, y, "Run tests", NTOS_UI_CHECKED);
    ntos_ui_checkbox(gc, th, x, y + 26, "Publish", 0);
    ntos_gc_restore_clip(gc, old);
}

static void settings_window(struct ntos_gc *gc, struct state *s)
{
    const struct ntos_theme *th = s->th;
    struct ntos_rect o = front_rect();
    struct ntos_rect cl = ntos_ui_window_frame(gc, th, &o, "Settings", true, s->title_hover);
    struct ntos_rect old = ntos_gc_push_clip(gc, &cl);
    const struct ntos_font *h = ntos_font_get(NTOS_FONT_HEADING), *b = ntos_font_get(NTOS_FONT_BODY),
                           *cap = ntos_font_get(NTOS_FONT_CAPTION), *bold = ntos_font_get(NTOS_FONT_TITLE),
                           *m = ntos_font_get(NTOS_FONT_CODE);

    /* sidebar list */
    struct ntos_rect lr = ntos_rect_make(cl.x + NTOS_SPACE_M, cl.y + NTOS_SPACE_M, 190, cl.h - 2 * NTOS_SPACE_M);
    ntos_ui_list(gc, th, &lr, k_items, 7, s->selected, s->hover_item, 0);

    int x = lr.x + lr.w + NTOS_SPACE_L, w = cl.x + cl.w - NTOS_SPACE_L - x, y = cl.y + NTOS_SPACE_M;
    ntos_font_draw(gc, h, x, y, k_items[s->selected], -1, th->text);
    y += ntos_font_line(h);
    ntos_font_draw(gc, cap, x, y, "Choose how the desktop looks and feels.", -1, th->text_dim);
    y += ntos_font_line(cap) + NTOS_SPACE_L;

    ntos_font_draw(gc, bold, x, y, "Computer name", -1, th->text);
    y += ntos_font_line(bold) + 2;
    struct ntos_rect tf = ntos_rect_make(x, y, w, NTOS_CTRL_H);
    ntos_ui_textfield(gc, th, &tf, "ntos-desktop", "Name", s->caret, NTOS_UI_FOCUS);
    y += NTOS_CTRL_H + NTOS_SPACE_M;
    struct ntos_rect tf2 = ntos_rect_make(x, y, w, NTOS_CTRL_H);
    ntos_ui_textfield(gc, th, &tf2, "", "Search settings", -1, 0);
    y += NTOS_CTRL_H + NTOS_SPACE_L;

    ntos_ui_checkbox(gc, th, x, y, "Dark appearance", s->th == &ntos_theme_dark ? NTOS_UI_CHECKED : 0);
    y += 28;
    ntos_ui_checkbox(gc, th, x, y, "Reduce motion", 0);
    y += 28 + NTOS_SPACE_S;
    struct ntos_rect pr = ntos_rect_make(x, y, w, NTOS_PROGRESS_H);
    ntos_ui_progress(gc, th, &pr, 62, 100);
    ntos_font_draw(gc, cap, x, y + NTOS_PROGRESS_H + 4, "Indexing files... 62%", -1, th->text_dim);
    y += 40;

    struct ntos_rect b1 = ntos_rect_make(x, y, 96, NTOS_CTRL_H), b2 = ntos_rect_make(x + 104, y, 96, NTOS_CTRL_H);
    ntos_ui_button(gc, th, &b1, "Apply", NTOS_UI_DEFAULT | (s->hover_btn == 1 ? NTOS_UI_HOVER : 0));
    ntos_ui_button(gc, th, &b2, "Cancel", s->hover_btn == 2 ? NTOS_UI_HOVER : 0);
    y += NTOS_CTRL_H + NTOS_SPACE_L;

    /* type specimen: both families at several sizes */
    ntos_font_draw(gc, ntos_font_get(NTOS_FONT_UI_SMALL), x, y, "Small 12: The quick brown fox", -1, th->text_dim);
    y += ntos_font_line(ntos_font_get(NTOS_FONT_UI_SMALL));
    ntos_font_draw(gc, b, x, y, "Body 14: Sphinx of black quartz", -1, th->text);
    y += ntos_font_line(b);
    ntos_font_draw(gc, m, x, y, "Mono 13: 0O1l {x} -> 42;", -1, th->text);
    ntos_gc_restore_clip(gc, old);
}

static void render(struct ntos_surface *surf, struct state *s)
{
    struct ntos_gc gc;
    ntos_gc_init(&gc, surf);
    wallpaper(&gc, s->th);
    notes_window(&gc, s);
    settings_window(&gc, s);
    taskbar(&gc, s->th);
}

static int load_photo(struct state *s, const char *dir)
{
    char path[512];
    snprintf(path, sizeof path, "%s/photo.jpg", dir);
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc((size_t)n);
    if (fread(d, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(d); return -1; }
    fclose(f);
    struct ntos_image_info info;
    int ok = -1;
    if (ntos_image_info(d, (size_t)n, &info) == 0 && host_surface_alloc(&s->photo, info.width, info.height) == 0) {
        void *work = malloc(info.work_size ? info.work_size : 1);
        ok = ntos_image_decode(d, (size_t)n, s->photo.pixels, s->photo.stride, work, info.work_size);
        free(work);
    }
    free(d);
    s->have_photo = ok == 0;
    return ok;
}

int main(int argc, char **argv)
{
    struct state st = { .th = &ntos_theme_light, .selected = 0, .hover_item = -1, .caret = 12 };
    const char *out = NULL, *data = "host/testdata";
    int headless = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--headless")) headless = 1;
        else if (!strcmp(argv[i], "--theme") && i + 1 < argc) st.th = !strcmp(argv[++i], "dark") ? &ntos_theme_dark : &ntos_theme_light;
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) data = argv[++i];
    }
    load_photo(&st, data);
    struct ntos_surface surf;
    if (host_surface_alloc(&surf, SW, SH)) return 1;
    st.selected = 1;
    st.hover_btn = 0;
    if (headless) {
        render(&surf, &st);
        if (!out || host_save_image(&surf, out)) { fprintf(stderr, "cannot write screenshot\n"); return 1; }
        printf("wrote %s (%s theme)\n", out, st.th->name);
        return 0;
    }
    if (host_window_open(SW, SH, "NTOS desktop demo")) return 1;
    struct ntos_rect fr = front_rect();
    struct ntos_rect cb, mb, xb;
    ntos_ui_titlebar_buttons(&fr, &cb, &mb, &xb);
    for (int dirty = 1; !host_quit_requested(); ) {
        struct ntos_event e;
        while (host_poll(&e)) {
            if (e.type == NTOS_EV_MOUSE_MOVE) {
                int hb = 0, hi = -1, th = 0;
                struct ntos_rect cl = ntos_rect_make(fr.x + 1, fr.y + NTOS_TITLEBAR_H + 1, fr.w - 2, fr.h - NTOS_TITLEBAR_H - 2);
                int bx = cl.x + NTOS_SPACE_M + 190 + NTOS_SPACE_L;
                int by = cl.y + NTOS_SPACE_M + 0; (void)by;
                if (ntos_rect_contains(&cb, e.x, e.y)) th = 1;
                else if (ntos_rect_contains(&mb, e.x, e.y)) th = 2;
                else if (ntos_rect_contains(&xb, e.x, e.y)) th = 3;
                struct ntos_rect lr = ntos_rect_make(cl.x + NTOS_SPACE_M, cl.y + NTOS_SPACE_M + NTOS_SPACE_XS, 190, 7 * NTOS_ROW_H);
                if (ntos_rect_contains(&lr, e.x, e.y)) hi = (e.y - lr.y) / NTOS_ROW_H;
                (void)bx;
                if (hb != st.hover_btn || hi != st.hover_item || th != st.title_hover) dirty = 1;
                st.hover_btn = hb; st.hover_item = hi; st.title_hover = th;
            } else if (e.type == NTOS_EV_MOUSE_DOWN && st.hover_item >= 0) {
                st.selected = st.hover_item; dirty = 1;
            } else if (e.type == NTOS_EV_KEY_DOWN && e.key == 0x17) {      /* T */
                st.th = st.th == &ntos_theme_light ? &ntos_theme_dark : &ntos_theme_light; dirty = 1;
            } else if (e.type == NTOS_EV_KEY_DOWN && e.key == 0x29) {      /* Esc */
                host_window_close();
            }
        }
        if (dirty) { render(&surf, &st); host_present(&surf); dirty = 0; }
        host_sleep_ms(10);
    }
    return 0;
}
