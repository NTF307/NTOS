/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Paint: draw on a picture with a pen, lines, rectangles and ovals (Shift: filled), fill areas, erase, write text
 * (click, type; Enter = new line; Esc or a click elsewhere finishes; the size buttons pick the font); right-click
 * picks a colour from the picture. View: zoom 100-800% (Ctrl+wheel around the mouse, Ctrl+= / Ctrl+- / Ctrl+0). Opens PNG, JPEG and BMP, saves PNG. Undo keeps the last 8 steps. Colours you paint
 * with come from gui/theme.h (ntos_paint_palette). Portable: the host tests drive it with fake mouse events. */
#include <string.h>
#include "../../gui/app/apps.h"
#include "../../gui/image/image.h"

#define TOOL_H 44
#define PAL_H 40
#define MARGIN 8
#define UNDO_N 8
#define NEW_W 640
#define NEW_H 400
#define MAX_PIXELS (16u << 20)            /* 4096 x 4096 */

enum { T_PEN, T_LINE, T_RECT, T_OVAL, T_FILL, T_ERASE, T_TEXT, T_COUNT };
enum { C_NEW = 1, C_OPEN, C_SAVE, C_SAVEAS, C_UNDO, C_CLEAR, C_ZIN, C_ZOUT, C_Z1 };
#define ZOOM_MAX 8
enum { D_OPEN = 1, D_SAVEAS, D_UNSAVED, D_ERROR };
enum { PA_NONE, PA_NEW, PA_OPEN, PA_CLOSE };
static const char *const TOOL_L[T_COUNT] = { "Pen", "Line", "Box", "Oval", "Fill", "Eraser", "Text" };
static const enum ntos_font_id TEXT_FONT[4] = { NTOS_FONT_UI_SMALL, NTOS_FONT_UI, NTOS_FONT_UI_BOLD, NTOS_FONT_UI_LARGE };
#define TEXT_MAX 256
static const int SIZES[4] = { 1, 3, 6, 12 };

struct paint {
    uint32_t *px; int w, h;
    uint32_t *undo[UNDO_N]; int nundo;
    int tool, size, color;                 /* size: index into SIZES; color: index into the palette, or -1 = picked */
    uint32_t picked;                       /* the colour taken with a right-click */
    int drawing, filled, sx, sy, lx, ly;   /* the stroke in picture coordinates */
    int ox, oy;                            /* scroll, in screen pixels of the zoomed picture */
    int zoom;                              /* 1, 2, 4 or 8 screen pixels per picture pixel */
    int dirty, has_path, pending;
    char path[FS_PATH_MAX];
    int typing, tx, ty, tlen;              /* the text being written (UTF-8), drawn over the undo copy */
    char text[TEXT_MAX];
};
#define PT(a) ((struct paint *)(a)->state)

static void plog(struct app *a, const char *m) { if (a->env->log) a->env->log(a->env->ctx, m); }
static uint32_t cur_color(const struct paint *p) { return p->color >= 0 ? ntos_paint_palette[p->color] : p->picked; }
static uint32_t paper(void) { return ntos_paint_palette[1]; }

static void sync_title(struct app *a)
{
    struct paint *p = PT(a);
    app_set_title(a, p->has_path ? fs_base(p->path) : "Untitled", p->dirty);
}

static void error_box(struct app *a, const char *msg) { app_msgbox(a, D_ERROR, "Paint", msg, "OK", 0, 0); }

/* ---- the picture ---------------------------------------------------------------------------------------------- */
static void drop_undo(struct app *a)
{
    struct paint *p = PT(a);
    for (int i = 0; i < p->nundo; i++) app_free(a, p->undo[i]);
    p->nundo = 0;
}

static int set_picture(struct app *a, uint32_t *px, int w, int h)   /* takes px */
{
    struct paint *p = PT(a);
    drop_undo(a);
    if (p->px) app_free(a, p->px);
    p->px = px; p->w = w; p->h = h; p->ox = p->oy = 0; p->zoom = 1;
    p->drawing = 0; p->typing = 0;
    app_invalidate(a);
    return 0;
}

static int new_picture(struct app *a, int w, int h)
{
    uint32_t *px = app_alloc(a, (size_t)w * (size_t)h * 4);
    if (!px) return -NTOS_ENOMEM;
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) px[i] = paper();
    set_picture(a, px, w, h);
    struct paint *p = PT(a);
    p->has_path = 0; p->path[0] = 0; p->dirty = 0;
    sync_title(a);
    return 0;
}

static int push_undo(struct app *a)            /* a copy of the picture before a change */
{
    struct paint *p = PT(a);
    size_t n = (size_t)p->w * (size_t)p->h * 4;
    uint32_t *c;
    if (p->nundo == UNDO_N) {                      /* reuse the oldest */
        c = p->undo[0];
        memmove(&p->undo[0], &p->undo[1], sizeof p->undo[0] * (UNDO_N - 1));
        p->nundo--;
    } else c = app_alloc(a, n);
    if (!c) return -NTOS_ENOMEM;
    memcpy(c, p->px, n);
    p->undo[p->nundo++] = c;
    return 0;
}

static void undo(struct app *a)
{
    struct paint *p = PT(a);
    if (!p->nundo || p->drawing) return;
    uint32_t *c = p->undo[--p->nundo];
    memcpy(p->px, c, (size_t)p->w * (size_t)p->h * 4);
    app_free(a, c);
    p->dirty = 1; sync_title(a);
    app_invalidate(a);
}

static void put(struct paint *p, int x, int y, uint32_t c) { if (x >= 0 && y >= 0 && x < p->w && y < p->h) p->px[(size_t)y * p->w + x] = c; }

static void stamp(struct paint *p, int x, int y, int d, uint32_t c)     /* a round brush d pixels across */
{
    if (d <= 1) { put(p, x, y, c); return; }
    int r = d / 2, r2 = r * r + r;
    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++)
            if (dx * dx + dy * dy <= r2) put(p, x + dx, y + dy, c);
}

static void stroke(struct paint *p, int x0, int y0, int x1, int y1, int d, uint32_t c)
{
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, dy = y1 > y0 ? y0 - y1 : y1 - y0;
    int sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, err = dx + dy;
    for (;;) {
        stamp(p, x0, y0, d, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void box(struct paint *p, int x0, int y0, int x1, int y1, int d, uint32_t c, int fill)
{
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    if (fill) { for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) put(p, x, y, c); return; }
    stroke(p, x0, y0, x1, y0, d, c); stroke(p, x1, y0, x1, y1, d, c);
    stroke(p, x1, y1, x0, y1, d, c); stroke(p, x0, y1, x0, y0, d, c);
}

static int isqrt(int64_t v) { if (v <= 0) return 0; int64_t r = 0, b = (int64_t)1 << 62; while (b > v) b >>= 2; while (b) { if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1; b >>= 2; } return (int)r; }

static void oval(struct paint *p, int x0, int y0, int x1, int y1, int d, uint32_t c, int fill)
{
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    /* doubled coordinates so even widths stay centred: centre (cx2/2, cy2/2), radii rx2/2, ry2/2 */
    int cx2 = x0 + x1, cy2 = y0 + y1, rx2 = x1 - x0, ry2 = y1 - y0;
    if (rx2 == 0 || ry2 == 0) { stroke(p, x0, y0, x1, y1, d, c); return; }
    int px = -1, py = -1;
    for (int yy = 0; yy <= ry2; yy++) {               /* each row: the half width at that height */
        int64_t t = (int64_t)ry2 * ry2 - (int64_t)(2 * yy - ry2) * (2 * yy - ry2);
        int hw2 = (int)((int64_t)isqrt(t * rx2 * rx2) / ry2);     /* = rx2 * sqrt(1 - ...) */
        int y = y0 + yy, xl = (cx2 - hw2) / 2, xr = (cx2 + hw2 + 1) / 2;
        if (fill) { for (int x = xl; x <= xr; x++) put(p, x, y, c); continue; }
        if (px >= 0) { stroke(p, px, py, xl, y, d, c); stroke(p, cx2 - px, py, xr, y, d, c); }
        else { stroke(p, xl, y, xr, y, d, c); }
        px = xl; py = y;
    }
    if (!fill && px >= 0) stroke(p, px, py, cx2 - px, py, d, c);      /* close the bottom */
    (void)cy2;
}

static int flood(struct app *a, int x, int y, uint32_t c)        /* scanline fill of the area x,y is in */
{
    struct paint *p = PT(a);
    if (x < 0 || y < 0 || x >= p->w || y >= p->h) return 0;
    uint32_t old = p->px[(size_t)y * p->w + x];
    if (old == c) return 0;
    int cap = 1024, n = 0;
    int32_t *st = app_alloc(a, (size_t)cap * 2 * sizeof *st);
    if (!st) return -NTOS_ENOMEM;
    st[n * 2] = x; st[n * 2 + 1] = y; n++;
    while (n) {
        n--;
        int sx = st[n * 2], sy = st[n * 2 + 1];
        uint32_t *row = p->px + (size_t)sy * p->w;
        if (row[sx] != old) continue;
        int l = sx, r = sx;
        while (l > 0 && row[l - 1] == old) l--;
        while (r < p->w - 1 && row[r + 1] == old) r++;
        for (int i = l; i <= r; i++) row[i] = c;
        for (int k = -1; k <= 1; k += 2) {             /* seed the rows above and below, one per run */
            int ny = sy + k;
            if (ny < 0 || ny >= p->h) continue;
            uint32_t *nr = p->px + (size_t)ny * p->w;
            for (int i = l; i <= r; i++) {
                if (nr[i] != old || (i > l && nr[i - 1] == old)) continue;
                if (n == cap) {
                    int32_t *g = app_realloc(a, st, (size_t)cap * 4 * sizeof *st);
                    if (!g) { app_free(a, st); return -NTOS_ENOMEM; }
                    st = g; cap *= 2;
                }
                st[n * 2] = i; st[n * 2 + 1] = ny; n++;
            }
        }
    }
    app_free(a, st);
    return 0;
}

/* ---- files ---------------------------------------------------------------------------------------------------- */
static int load(struct app *a, const char *path)
{
    struct paint *p = PT(a);
    char *data; size_t len;
    int r = fs_read_file(a->env->fs, a->env->realloc, a->env->ctx, path, &data, &len);
    if (r < 0) { error_box(a, app_err_text(r)); return r; }
    struct ntos_image_info info;
    r = ntos_image_info(data, len, &info);
    if (r < 0 || info.format == NTOS_IMG_UNKNOWN) { app_free(a, data); error_box(a, "This file is not a PNG, JPEG or BMP picture."); return -NTOS_EINVAL; }
    if (!info.width || !info.height || (uint64_t)info.width * info.height > MAX_PIXELS) { app_free(a, data); error_box(a, "The picture is too big for Paint (4096 x 4096 at most)."); return -NTOS_ENOMEM; }
    uint32_t *px = app_alloc(a, (size_t)info.width * info.height * 4);
    void *work = info.work_size ? app_alloc(a, info.work_size) : NULL;
    if (!px || (info.work_size && !work)) {
        if (px) app_free(a, px);
        if (work) app_free(a, work);
        app_free(a, data);
        error_box(a, "Not enough memory to open this picture.");
        return -NTOS_ENOMEM;
    }
    r = ntos_image_decode(data, len, px, info.width, work, info.work_size);
    if (work) app_free(a, work);
    app_free(a, data);
    if (r < 0) { app_free(a, px); error_box(a, "This picture could not be read (damaged or an unsupported kind)."); return r; }
    for (size_t i = 0; i < (size_t)info.width * info.height; i++) {      /* see-through parts go on white paper */
        uint32_t c = px[i], al = c >> 24;
        px[i] = al == 255 ? c : ntos_blend(paper(), c, al) | NTOS_M_ALPHA;
    }
    set_picture(a, px, info.width, info.height);
    app_copy(p->path, sizeof p->path, path);
    p->has_path = 1; p->dirty = 0;
    sync_title(a);
    return 0;
}

static int save_to(struct app *a, const char *path)
{
    struct paint *p = PT(a);
    uint8_t *png; size_t n;
    int r = ntos_png_encode(p->px, p->w, p->h, p->w, a->env->realloc, a->env->ctx, &png, &n);
    if (r == 0) { r = fs_write_file(a->env->fs, path, png, n); a->env->realloc(a->env->ctx, png, 0); }
    if (r < 0) {
        char msg[APP_RESULT_TEXT] = "Could not save the picture: ";
        app_cat(msg, sizeof msg, app_err_text(r));
        error_box(a, msg);
        return r;
    }
    app_copy(p->path, sizeof p->path, path);
    p->has_path = 1; p->dirty = 0;
    sync_title(a);
    char line[96] = "NTOS: paint: saved ";
    app_cat(line, sizeof line, fs_base(path));
    app_cat(line, sizeof line, " ");
    app_cat_u(line, sizeof line, (unsigned)p->w);
    app_cat(line, sizeof line, "x");
    app_cat_u(line, sizeof line, (unsigned)p->h);
    plog(a, line);
    return 0;
}

static void start_saveas(struct app *a)
{
    struct paint *p = PT(a);
    char dir[FS_PATH_MAX];
    if (p->has_path) fs_dirname(p->path, dir, sizeof dir); else app_copy(dir, sizeof dir, "/home");
    char name[FS_NAME_MAX];
    app_copy(name, sizeof name, p->has_path ? fs_base(p->path) : "picture.png");
    if (!fs_ext_is(name, "png")) {                     /* a JPEG/BMP is saved as PNG next to it */
        char *dot = (char *)app_strchr(name, '.');
        for (char *q = dot; q && *q; q++) if (*q == '.') dot = q;
        if (dot) *dot = 0;
        app_cat(name, sizeof name, ".png");
    }
    app_file_dialog(a, D_SAVEAS, 1, "Save As", dir, name, "png");
}

static void run_pending(struct app *a)
{
    struct paint *p = PT(a);
    int act = p->pending;
    p->pending = PA_NONE;
    if (act == PA_NEW) new_picture(a, NEW_W, NEW_H);
    else if (act == PA_OPEN) {
        char dir[FS_PATH_MAX];
        if (p->has_path) fs_dirname(p->path, dir, sizeof dir); else app_copy(dir, sizeof dir, "/home");
        app_file_dialog(a, D_OPEN, 0, "Open picture", dir, "", "png,jpg,jpeg,bmp,webp");
    } else if (act == PA_CLOSE) app_quit(a);
}

static void guard(struct app *a, int action)
{
    struct paint *p = PT(a);
    p->pending = action;
    if (!p->dirty) { run_pending(a); return; }
    char msg[APP_RESULT_TEXT] = "Save changes to ";
    app_cat(msg, sizeof msg, p->has_path ? fs_base(p->path) : "Untitled");
    app_cat(msg, sizeof msg, "?\nYour changes will be lost if you don't save them.");
    app_msgbox(a, D_UNSAVED, "Unsaved changes", msg, "Save", "Don't save", "Cancel");
}

static void dialog_done(struct app *a, int id, int result, const char *text)
{
    struct paint *p = PT(a);
    switch (id) {
    case D_OPEN: p->pending = PA_NONE; if (result == 1) load(a, text); break;
    case D_SAVEAS:
        if (result == 1 && save_to(a, text) == 0) run_pending(a);
        else p->pending = PA_NONE;
        break;
    case D_UNSAVED:
        if (result == 0) {
            if (p->has_path && fs_ext_is(p->path, "png")) { if (save_to(a, p->path) == 0) run_pending(a); else p->pending = PA_NONE; }
            else start_saveas(a);
        } else if (result == 1) run_pending(a);
        else p->pending = PA_NONE;
        break;
    default: break;
    }
}

static int close_request(struct app *a)
{
    if (!PT(a)->dirty) return 1;
    if (app_modal(a)) return 0;
    guard(a, PA_CLOSE);
    return 0;
}

/* ---- text tool ------------------------------------------------------------------------------------------------ */
static int text_lh(const struct ntos_font *f) { return ntos_font_height(f) + 2; }

static void text_render(struct app *a)                  /* the picture before the text, then the text */
{
    struct paint *p = PT(a);
    memcpy(p->px, p->undo[p->nundo - 1], (size_t)p->w * p->h * 4);
    struct ntos_surface s = { p->px, p->w, p->h, p->w, 0 };
    struct ntos_gc gc;
    ntos_gc_init(&gc, &s);
    const struct ntos_font *f = ntos_font_get(TEXT_FONT[p->size]);
    int y = p->ty, st = 0;
    for (int i = 0; i <= p->tlen; i++) {
        if (i < p->tlen && p->text[i] != '\n') continue;
        if (i > st) ntos_font_draw(&gc, f, p->tx, y, p->text + st, i - st, cur_color(p));
        y += text_lh(f); st = i + 1;
    }
}

static void text_end(struct app *a)                     /* keeps the text; nothing typed: no undo step */
{
    struct paint *p = PT(a);
    if (!p->typing) return;
    p->typing = 0;
    if (!p->tlen && p->nundo) app_free(a, p->undo[--p->nundo]);
    app_invalidate(a);
}

static void text_key(struct app *a, const struct ntos_event *e)
{
    struct paint *p = PT(a);
    uint32_t cp = e->codepoint;
    if (e->key == 0x28 || e->key == 0x58) cp = '\n';
    if (e->key == 0x2A) {                                               /* Backspace: one character (UTF-8) */
        while (p->tlen > 0 && ((uint8_t)p->text[--p->tlen] & 0xC0) == 0x80) {}
    } else if (cp == '\n' || (cp >= 0x20 && cp <= 0xFF)) {
        int need = cp >= 0x80 ? 2 : 1;
        if (p->tlen + need >= TEXT_MAX) return;
        if (cp >= 0x80) { p->text[p->tlen++] = (char)(0xC0 | cp >> 6); p->text[p->tlen++] = (char)(0x80 | (cp & 0x3F)); }
        else p->text[p->tlen++] = (char)cp;
    } else return;
    text_render(a);
    p->dirty = 1; sync_title(a); app_invalidate(a);
}

/* ---- layout --------------------------------------------------------------------------------------------------- */
static struct ntos_rect tool_rect(struct app *a, int i) { return ntos_rect_make(a->content.x + 8 + i * 62, a->content.y + 6, 58, 32); }
static struct ntos_rect size_rect(struct app *a, int i) { return ntos_rect_make(a->content.x + 8 + T_COUNT * 62 + 14 + i * 38, a->content.y + 6, 34, 32); }
static struct ntos_rect swatch_rect(struct app *a, int i)
{
    return ntos_rect_make(a->content.x + 52 + i * 30, a->content.y + a->content.h - PAL_H + 7, 26, 26);
}
static struct ntos_rect cur_rect(struct app *a) { return ntos_rect_make(a->content.x + 8, a->content.y + a->content.h - PAL_H + 5, 30, 30); }
static struct ntos_rect view_rect(struct app *a) { return ntos_rect_make(a->content.x, a->content.y + TOOL_H, a->content.w, a->content.h - TOOL_H - PAL_H); }

static void clamp_scroll(struct app *a)
{
    struct paint *p = PT(a);
    struct ntos_rect v = view_rect(a);
    int mx = p->w * p->zoom + 2 * MARGIN - v.w, my = p->h * p->zoom + 2 * MARGIN - v.h;
    if (p->ox > mx) p->ox = mx;
    if (p->oy > my) p->oy = my;
    if (p->ox < 0) p->ox = 0;
    if (p->oy < 0) p->oy = 0;
}

static void to_pic(struct app *a, int x, int y, int *px, int *py)
{
    struct paint *p = PT(a);
    struct ntos_rect v = view_rect(a);
    int dx = x - (v.x + MARGIN - p->ox), dy = y - (v.y + MARGIN - p->oy), z = p->zoom;
    *px = dx >= 0 ? dx / z : -((-dx + z - 1) / z);               /* floor, so the pixel left of the picture is -1 */
    *py = dy >= 0 ? dy / z : -((-dy + z - 1) / z);
}

static void set_zoom(struct app *a, int z, int sx, int sy)   /* keeps the picture point under screen (sx, sy) in place */
{
    struct paint *p = PT(a);
    if (z < 1) z = 1;
    if (z > ZOOM_MAX) z = ZOOM_MAX;
    if (z == p->zoom) return;
    struct ntos_rect v = view_rect(a);
    int rx = sx - (v.x + MARGIN), ry = sy - (v.y + MARGIN);
    int64_t pxx = (int64_t)(rx + p->ox) * 256 / p->zoom, pyy = (int64_t)(ry + p->oy) * 256 / p->zoom;   /* in 1/256 picture px */
    p->zoom = z;
    p->ox = (int)(pxx * z / 256) - rx; p->oy = (int)(pyy * z / 256) - ry;
    clamp_scroll(a);
    app_invalidate(a);
}

/* ---- painting ------------------------------------------------------------------------------------------------- */
static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct paint *p = PT(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    ntos_fill_rect(gc, &a->content, th->bg);
    for (int i = 0; i < T_COUNT; i++) { struct ntos_rect r = tool_rect(a, i); app_button(a, gc, th, &r, TOOL_L[i], p->tool == i ? NTOS_UI_DEFAULT : 0); }
    static const char *const SL[4] = { "1", "3", "6", "12" };
    for (int i = 0; i < 4; i++) { struct ntos_rect r = size_rect(a, i); app_button(a, gc, th, &r, SL[i], p->size == i ? NTOS_UI_DEFAULT : 0); }
    {
        struct ntos_rect r3 = size_rect(a, 3);
        char zt[16] = "Zoom ";
        app_cat(zt, sizeof zt, p->zoom == 1 ? "100%" : p->zoom == 2 ? "200%" : p->zoom == 4 ? "400%" : "800%");
        int zx = r3.x + r3.w + 16;
        if (zx + ntos_font_width(f, zt, -1) < a->content.x + a->content.w - 8)
            ntos_font_draw(gc, f, zx, r3.y + (r3.h - ntos_font_height(f)) / 2, zt, -1, th->text_dim);
    }
    struct ntos_rect v = view_rect(a);
    ntos_fill_rect(gc, &v, th->surface_alt);
    if (p->px) {
        struct ntos_rect old = ntos_gc_push_clip(gc, &v);
        struct ntos_surface s = { p->px, p->w, p->h, p->w, 0 };
        struct ntos_rect sr = ntos_rect_make(0, 0, p->w, p->h);
        int cx = v.x + MARGIN - p->ox, cy = v.y + MARGIN - p->oy;
        int z = p->zoom;
        struct ntos_rect edge = ntos_rect_make(cx - 1, cy - 1, p->w * z + 2, p->h * z + 2);
        ntos_rect_outline(gc, &edge, th->border);
        if (z == 1) ntos_blit(gc, cx, cy, &s, &sr);
        else { struct ntos_rect dr = ntos_rect_make(cx, cy, p->w * z, p->h * z); ntos_blit_scaled(gc, &dr, &s, &sr); }
        if (p->typing) {                                                /* the text caret, after the last line */
            const struct ntos_font *tf = ntos_font_get(TEXT_FONT[p->size]);
            int ls = 0, lines = 0;
            for (int i = 0; i < p->tlen; i++) if (p->text[i] == '\n') { ls = i + 1; lines++; }
            int kx = cx + (p->tx + ntos_font_width(tf, p->text + ls, p->tlen - ls)) * z, ky = cy + (p->ty + lines * text_lh(tf)) * z;
            struct ntos_rect caret = ntos_rect_make(kx, ky, 2, ntos_font_height(tf) * z);
            ntos_fill_rect(gc, &caret, th->accent);
        }
        ntos_gc_restore_clip(gc, old);
    }
    struct ntos_rect cr = cur_rect(a);
    ntos_round_rect(gc, &cr, 4, cur_color(p), th->border);
    for (int i = 0; i < NTOS_PAINT_COLORS; i++) {
        struct ntos_rect r = swatch_rect(a, i);
        ntos_round_rect(gc, &r, 3, ntos_paint_palette[i], p->color == i ? th->accent : th->border);
    }
    struct ntos_rect last = swatch_rect(a, NTOS_PAINT_COLORS - 1);
    int hx = last.x + last.w + 14;
    const char *hint = p->tool == T_RECT || p->tool == T_OVAL ? "Shift: filled" : p->tool == T_TEXT ? "Click, then type. Esc finishes" : "Right-click picks a colour";
    if (hx + ntos_font_width(f, hint, -1) < a->content.x + a->content.w - 8)
        ntos_font_draw(gc, f, hx, last.y + (last.h - ntos_font_height(f)) / 2, hint, -1, th->text_dim);
}

/* ---- input ---------------------------------------------------------------------------------------------------- */
static void draw_to(struct app *a, int x, int y)       /* the stroke so far, from (sx,sy) or the last point */
{
    struct paint *p = PT(a);
    int d = SIZES[p->size];
    uint32_t c = p->tool == T_ERASE ? paper() : cur_color(p);
    if (p->tool == T_PEN || p->tool == T_ERASE) { stroke(p, p->lx, p->ly, x, y, p->tool == T_ERASE ? d + 6 : d, c); p->lx = x; p->ly = y; return; }
    memcpy(p->px, p->undo[p->nundo - 1], (size_t)p->w * p->h * 4);    /* shapes: redraw from the copy taken at the start */
    if (p->tool == T_LINE) stroke(p, p->sx, p->sy, x, y, d, c);
    else if (p->tool == T_RECT) box(p, p->sx, p->sy, x, y, d, c, p->filled);
    else if (p->tool == T_OVAL) oval(p, p->sx, p->sy, x, y, d, c, p->filled);
    p->lx = x; p->ly = y;
}

static int event(struct app *a, const struct ntos_event *e)
{
    struct paint *p = PT(a);
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        for (int i = 0; i < T_COUNT; i++) { struct ntos_rect r = tool_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { text_end(a); p->tool = i; app_invalidate(a); return 1; } }
        for (int i = 0; i < 4; i++) { struct ntos_rect r = size_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { p->size = i; if (p->typing) text_render(a); app_invalidate(a); return 1; } }
        for (int i = 0; i < NTOS_PAINT_COLORS; i++) { struct ntos_rect r = swatch_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { p->color = i; if (p->typing) text_render(a); app_invalidate(a); return 1; } }
        struct ntos_rect v = view_rect(a);
        if (!p->px || !ntos_rect_contains(&v, e->x, e->y)) return 0;
        int x, y;
        to_pic(a, e->x, e->y, &x, &y);
        if (p->tool == T_TEXT) {                                        /* finish any text, start new text here */
            text_end(a);
            if (x < 0 || y < 0 || x >= p->w || y >= p->h) return 1;
            if (push_undo(a) < 0) { error_box(a, "Not enough memory."); return 1; }
            p->typing = 1; p->tx = x; p->ty = y; p->tlen = 0;
            app_invalidate(a);
            return 1;
        }
        if (p->tool == T_FILL) {
            if (x < 0 || y < 0 || x >= p->w || y >= p->h) return 1;
            if (push_undo(a) < 0 || flood(a, x, y, cur_color(p)) < 0) { error_box(a, "Not enough memory."); return 1; }
            p->dirty = 1; sync_title(a); app_invalidate(a);
            return 1;
        }
        if (push_undo(a) < 0) { error_box(a, "Not enough memory."); return 1; }
        p->drawing = 1; p->filled = (e->mods & NTOS_MOD_SHIFT) != 0;
        p->sx = p->lx = x; p->sy = p->ly = y;
        draw_to(a, x, y);
        p->dirty = 1; sync_title(a); app_invalidate(a);
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_RIGHT && p->px && !p->drawing) {
        int x, y;
        to_pic(a, e->x, e->y, &x, &y);
        if (x < 0 || y < 0 || x >= p->w || y >= p->h) return 0;
        uint32_t c = p->px[(size_t)y * p->w + x];
        p->color = -1; p->picked = c;
        for (int i = 0; i < NTOS_PAINT_COLORS; i++) if (ntos_paint_palette[i] == c) p->color = i;
        app_invalidate(a);
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_MOVE && p->drawing) {
        int x, y;
        to_pic(a, e->x, e->y, &x, &y);
        if (x != p->lx || y != p->ly) { draw_to(a, x, y); app_invalidate(a); }
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_UP && p->drawing) {
        int x, y;
        to_pic(a, e->x, e->y, &x, &y);
        draw_to(a, x, y);
        p->drawing = 0;
        app_invalidate(a);
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_WHEEL && (e->mods & NTOS_MOD_CTRL)) {
        set_zoom(a, e->wheel > 0 ? p->zoom * 2 : p->zoom / 2, e->x, e->y);
        return 1;
    }
    if (e->type == NTOS_EV_MOUSE_WHEEL) {
        if (e->mods & NTOS_MOD_SHIFT) p->ox -= e->wheel * 48; else p->oy -= e->wheel * 48;
        clamp_scroll(a); app_invalidate(a);
        return 1;
    }
    if (e->type == NTOS_EV_KEY_DOWN && p->typing && !(e->mods & (NTOS_MOD_CTRL | NTOS_MOD_ALT))) {
        if (e->key == 0x29) text_end(a);                                /* Esc */
        else text_key(a, e);
        return 1;
    }
    if (e->type == NTOS_EV_KEY_DOWN && !(e->mods & (NTOS_MOD_CTRL | NTOS_MOD_ALT))) {
        static const uint8_t K[T_COUNT] = { 0x13, 0x0F, 0x05, 0x12, 0x09, 0x08, 0x17 };     /* P L B O F E T (key positions) */
        for (int i = 0; i < T_COUNT; i++) if (e->key == K[i]) { text_end(a); p->tool = i; app_invalidate(a); return 1; }
        if (e->key >= KEY_1 && e->key < KEY_1 + 4) { p->size = (int)(e->key - KEY_1); app_invalidate(a); return 1; }
    }
    return 0;
}

static void command(struct app *a, int cmd)
{
    struct paint *p = PT(a);
    text_end(a);
    switch (cmd) {
    case C_NEW: guard(a, PA_NEW); break;
    case C_OPEN: guard(a, PA_OPEN); break;
    case C_SAVE: if (p->has_path && fs_ext_is(p->path, "png")) save_to(a, p->path); else start_saveas(a); break;
    case C_SAVEAS: start_saveas(a); break;
    case C_UNDO: undo(a); break;
    case C_ZIN: case C_ZOUT: case C_Z1: {
        struct ntos_rect v = view_rect(a);
        set_zoom(a, cmd == C_Z1 ? 1 : cmd == C_ZIN ? p->zoom * 2 : p->zoom / 2, v.x + v.w / 2, v.y + v.h / 2);
        break;
    }
    case C_CLEAR:
        if (push_undo(a) == 0) {
            for (size_t i = 0; i < (size_t)p->w * p->h; i++) p->px[i] = paper();
            p->dirty = 1; sync_title(a); app_invalidate(a);
        }
        break;
    default: break;
    }
}

static unsigned cmd_state(struct app *a, int cmd)
{
    struct paint *p = PT(a);
    if (cmd == C_UNDO && !p->nundo) return APP_CMD_DISABLED;
    if ((cmd == C_ZIN && p->zoom >= ZOOM_MAX) || (cmd == C_ZOUT && p->zoom <= 1) || (cmd == C_Z1 && p->zoom == 1)) return APP_CMD_DISABLED;
    return 0;
}

static void resized(struct app *a) { clamp_scroll(a); }

static int init(struct app *a, const char *arg)
{
    struct paint *p = PT(a);
    p->tool = T_PEN; p->size = 1; p->color = 0;
    if (new_picture(a, NEW_W, NEW_H) < 0) return -1;
    if (arg && *arg) load(a, arg);
    plog(a, "NTOS: paint: started");
    return 0;
}

static void done(struct app *a)
{
    struct paint *p = PT(a);
    drop_undo(a);
    if (p->px) app_free(a, p->px);
    p->px = 0;
}

static const struct app_menu_item file_items[] = {
    { "New", "Ctrl+N", C_NEW, 0x11, NTOS_MOD_CTRL }, { "Open...", "Ctrl+O", C_OPEN, 0x12, NTOS_MOD_CTRL }, APP_SEP,
    { "Save", "Ctrl+S", C_SAVE, 0x16, NTOS_MOD_CTRL }, { "Save As...", "", C_SAVEAS, 0, 0 },
};
static const struct app_menu_item edit_items[] = {
    { "Undo", "Ctrl+Z", C_UNDO, KEY_Z, NTOS_MOD_CTRL }, APP_SEP, { "Clear picture", "", C_CLEAR, 0, 0 },
};
static const struct app_menu_item view_items[] = {
    { "Zoom in", "Ctrl+=", C_ZIN, 0x2E, NTOS_MOD_CTRL }, { "Zoom out", "Ctrl+-", C_ZOUT, 0x2D, NTOS_MOD_CTRL },
    { "Actual size", "Ctrl+0", C_Z1, 0x27, NTOS_MOD_CTRL },
};
static const struct app_menu menus[] = { { "File", file_items, 5 }, { "Edit", edit_items, 3 }, { "View", view_items, 3 } };

/* for the host tests */
uint32_t paint_pixel(struct app *a, int x, int y) { struct paint *p = PT(a); return x >= 0 && y >= 0 && x < p->w && y < p->h ? p->px[(size_t)y * p->w + x] : 0; }
void paint_info(struct app *a, int *w, int *h, int *tool, int *undos, int *dirty)
{
    struct paint *p = PT(a);
    if (w) *w = p->w;
    if (h) *h = p->h;
    if (tool) *tool = p->tool;
    if (undos) *undos = p->nundo;
    if (dirty) *dirty = p->dirty;
}
int paint_typing(struct app *a) { return PT(a)->typing; }
int paint_zoom(struct app *a) { return PT(a)->zoom; }
void paint_view_origin(struct app *a, int *x, int *y) { struct ntos_rect v = view_rect(a); *x = v.x + MARGIN - PT(a)->ox; *y = v.y + MARGIN - PT(a)->oy; }

const struct app_def app_paint = {
    .id = "paint", .name = "Paint", .width = 820, .height = 580,
    .state_size = sizeof(struct paint), .menus = menus, .nmenus = 3,
    .init = init, .done = done, .paint = paint, .event = event, .command = command, .cmd_state = cmd_state,
    .close_request = close_request, .dialog_done = dialog_done, .resized = resized,
};
