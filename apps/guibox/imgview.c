/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Image Viewer: PNG / JPEG / BMP, fit / 100% / wheel zoom, pan by dragging, next / previous image in
 * the folder, checkerboard behind transparency, readable errors for unsupported files. */
#include <string.h>
#include "../../gui/app/apps.h"
#include "../../gui/image/image.h"
#include "../../gui/icons.h"

enum { C_OPEN = 1, C_CLOSE, C_FIT, C_ACTUAL, C_ZIN, C_ZOUT, C_PREV, C_NEXT, C_WALL, C_EDIT };
enum { D_OPEN = 1, D_WALL_ERR };

#define TOOL_H 44
#define STATUS_H 26
#define FILTER "png,jpg,jpeg,bmp,webp"
#define ZMIN 5
#define ZMAX 3200

struct iv {
    uint32_t *px; int w, h, has_alpha;
    char path[FS_PATH_MAX], err[200], name[FS_NAME_MAX];
    int loaded, failed;
    int fit, zoom;                      /* zoom in permille (1000 = 100%) */
    int panx, pany;                     /* offset of the image centre from the canvas centre, in px */
    int drag, dx0, dy0, px0, py0;
    struct fs_dirent *ents; int nents, idx;
    struct ntos_surface cache; int cache_zoom, cache_valid;     /* box-filtered copy when zoomed out */
};

#define IV(a) ((struct iv *)(a)->state)

static const struct app_menu_item FILE_ITEMS[] = {
    { "Open...", "Ctrl+O", C_OPEN, 0x12, NTOS_MOD_CTRL }, { "Edit in Paint", "Ctrl+E", C_EDIT, 0x08, NTOS_MOD_CTRL },
    { "Set as wallpaper", 0, C_WALL, 0, 0 }, APP_SEP,
    { "Close", "Ctrl+W", C_CLOSE, 0x1A, NTOS_MOD_CTRL },
};
static const struct app_menu_item VIEW_ITEMS[] = {
    { "Fit to window", "Ctrl+0", C_FIT, KEY_0, NTOS_MOD_CTRL },
    { "Actual size", "Ctrl+1", C_ACTUAL, KEY_1, NTOS_MOD_CTRL },
    { "Zoom in", "Ctrl++", C_ZIN, KEY_EQUAL, NTOS_MOD_CTRL },
    { "Zoom out", "Ctrl+-", C_ZOUT, KEY_MINUS, NTOS_MOD_CTRL },
};
static const struct app_menu_item GO_ITEMS[] = {
    { "Previous image", "Left", C_PREV, KEY_LEFT, 0 }, { "Next image", "Right", C_NEXT, KEY_RIGHT, 0 },
};
static const struct app_menu MENUS[] = { { "File", FILE_ITEMS, 5 }, { "View", VIEW_ITEMS, 4 }, { "Go", GO_ITEMS, 2 } };

static void free_image(struct app *a, struct iv *v)
{
    if (v->px) app_free(a, v->px);
    if (v->cache.pixels) app_free(a, v->cache.pixels);
    v->px = 0; v->cache.pixels = 0; v->cache_valid = 0; v->w = v->h = 0; v->loaded = 0;
}

static void set_err(struct iv *v, const char *s) { app_copy(v->err, sizeof v->err, s); v->err[sizeof v->err - 1] = 0; }

static const char *decode_err(int r)
{
    if (r == -NTOS_ENOSYS) return "This image uses a feature NTOS cannot decode yet (for example a progressive JPEG, an interlaced or 16-bit PNG, or a compressed BMP).";
    if (r == -NTOS_ENOMEM) return "There is not enough memory to open this image.";
    return "The file is damaged, truncated or is not a supported image.";
}

static void list_folder(struct app *a, struct iv *v)
{
    if (v->ents) { app_free(a, v->ents); v->ents = 0; }
    v->nents = 0; v->idx = -1;
    char dir[FS_PATH_MAX];
    if (fs_dirname(v->path, dir, sizeof dir)) return;
    struct fs_dirent *all; int n;
    if (fs_list_dir(a->env->fs, a->env->realloc, a->env->ctx, dir, &all, &n) < 0) return;
    int k = 0;
    for (int i = 0; i < n; i++) if (!all[i].st.is_dir && fs_ext_is(all[i].name, FILTER)) all[k++] = all[i];
    v->ents = all; v->nents = k;
    const char *base = fs_base(v->path);
    for (int i = 0; i < k; i++) if (!strcmp(all[i].name, base)) v->idx = i;
}

static void fit_view(struct iv *v) { v->fit = 1; v->panx = v->pany = 0; }

static int load(struct app *a, const char *path)
{
    struct iv *v = IV(a);
    free_image(a, v);
    app_copy(v->path, sizeof v->path, path);
    app_copy(v->name, sizeof v->name, fs_base(path));
    v->failed = 0; v->err[0] = 0;
    fit_view(v);
    list_folder(a, v);
    char *data; size_t len;
    int r = fs_read_file(a->env->fs, a->env->realloc, a->env->ctx, path, &data, &len);
    if (r < 0) { v->failed = 1; set_err(v, app_err_text(r)); app_set_title(a, v->name, 0); return r; }
    struct ntos_image_info info;
    r = ntos_image_info(data, len, &info);
    if (r < 0 || info.format == NTOS_IMG_UNKNOWN) {
        const unsigned char *m = (const unsigned char *)data;
        int known = len >= 4 && ((m[0] == 'B' && m[1] == 'M') || (m[0] == 0x89 && m[1] == 'P') || (m[0] == 0xFF && m[1] == 0xD8));
        app_free(a, data);
        v->failed = 1;
        set_err(v, r == -NTOS_ENOSYS && known ? decode_err(r) : "This file is not a PNG, JPEG or BMP image.");
        app_set_title(a, v->name, 0);
        return -NTOS_EINVAL;
    }
    if ((uint64_t)info.width * (uint64_t)info.height > (64u << 20) / 4) { app_free(a, data); v->failed = 1; set_err(v, decode_err(-NTOS_ENOMEM)); return -NTOS_ENOMEM; }
    v->px = app_alloc(a, (size_t)info.width * (size_t)info.height * 4);
    void *work = info.work_size ? app_alloc(a, info.work_size) : NULL;
    if (!v->px || (info.work_size && !work)) {
        if (v->px) app_free(a, v->px);
        if (work) app_free(a, work);
        v->px = 0; app_free(a, data);
        v->failed = 1; set_err(v, decode_err(-NTOS_ENOMEM));
        return -NTOS_ENOMEM;
    }
    r = ntos_image_decode(data, len, v->px, info.width, work, info.work_size);
    if (work) app_free(a, work);
    app_free(a, data);
    if (r < 0) {
        app_free(a, v->px); v->px = 0;
        v->failed = 1; set_err(v, decode_err(r));
        app_set_title(a, v->name, 0);
        return r;
    }
    v->w = info.width; v->h = info.height; v->has_alpha = (int)info.has_alpha; v->loaded = 1;
    app_set_title(a, v->name, 0);
    return 0;
}

static struct ntos_rect canvas(struct app *a)
{
    struct ntos_rect c = a->content;
    return ntos_rect_make(c.x, c.y + TOOL_H, c.w, c.h - TOOL_H - STATUS_H);
}

static int fit_zoom(struct iv *v, const struct ntos_rect *c)
{
    if (!v->w || !v->h) return 1000;
    int zw = (int)((int64_t)(c->w - 16) * 1000 / v->w), zh = (int)((int64_t)(c->h - 16) * 1000 / v->h);
    int z = zw < zh ? zw : zh;
    if (z > 1000) z = 1000;
    return z < ZMIN ? ZMIN : z;
}

static int eff_zoom(struct app *a)
{
    struct iv *v = IV(a);
    struct ntos_rect c = canvas(a);
    return v->fit ? fit_zoom(v, &c) : v->zoom;
}

static void clamp_pan(struct app *a)
{
    struct iv *v = IV(a);
    struct ntos_rect c = canvas(a);
    int z = eff_zoom(a);
    int iw = (int)((int64_t)v->w * z / 1000), ih = (int)((int64_t)v->h * z / 1000);
    int mx = (iw + c.w) / 2 - 48, my = (ih + c.h) / 2 - 48;
    if (mx < 0) mx = 0;
    if (my < 0) my = 0;
    if (v->panx > mx) v->panx = mx;
    if (v->panx < -mx) v->panx = -mx;
    if (v->pany > my) v->pany = my;
    if (v->pany < -my) v->pany = -my;
}

static void set_zoom(struct app *a, int z, int cx, int cy)       /* keep the image point under (cx,cy) fixed */
{
    struct iv *v = IV(a);
    struct ntos_rect c = canvas(a);
    int old = eff_zoom(a);
    if (z < ZMIN) z = ZMIN;
    if (z > ZMAX) z = ZMAX;
    int dx = cx - (c.x + c.w / 2), dy = cy - (c.y + c.h / 2);
    v->panx = dx - (int)((int64_t)(dx - v->panx) * z / old);
    v->pany = dy - (int)((int64_t)(dy - v->pany) * z / old);
    v->fit = 0; v->zoom = z;
    clamp_pan(a);
}

static void step(struct app *a, int dir)
{
    struct iv *v = IV(a);
    if (v->nents < 1) return;
    int i = v->idx < 0 ? 0 : (v->idx + dir + v->nents) % v->nents;
    char dir_path[FS_PATH_MAX], p[FS_PATH_MAX];
    if (fs_dirname(v->path, dir_path, sizeof dir_path) || fs_join(p, sizeof p, dir_path, v->ents[i].name)) return;
    char keep[FS_PATH_MAX];
    app_copy(keep, sizeof keep, p);
    load(a, keep);
}

static void command(struct app *a, int cmd)
{
    struct iv *v = IV(a);
    struct ntos_rect c = canvas(a);
    int cx = c.x + c.w / 2, cy = c.y + c.h / 2;
    switch (cmd) {
    case C_OPEN: {
        char dir[FS_PATH_MAX];
        if (v->path[0]) fs_dirname(v->path, dir, sizeof dir); else app_copy(dir, sizeof dir, "/");
        app_file_dialog(a, D_OPEN, 0, "Open image", dir, "", FILTER);
        break;
    }
    case C_CLOSE: app_quit(a); break;
    case C_EDIT: if (v->loaded && a->env->launch) a->env->launch(a->env->ctx, "paint", v->path); break;
    case C_WALL:
        if (v->loaded && app_set_wallpaper(a, v->path) < 0)
            app_msgbox(a, D_WALL_ERR, "Wallpaper", "Could not make this picture the wallpaper (not enough memory).", "OK", 0, 0);
        break;
    case C_FIT: fit_view(v); break;
    case C_ACTUAL: set_zoom(a, 1000, cx, cy); break;
    case C_ZIN: set_zoom(a, eff_zoom(a) * 6 / 5 + 1, cx, cy); break;
    case C_ZOUT: set_zoom(a, eff_zoom(a) * 5 / 6, cx, cy); break;
    case C_PREV: step(a, -1); break;
    case C_NEXT: step(a, 1); break;
    default: break;
    }
}

static unsigned cmd_state(struct app *a, int cmd)
{
    struct iv *v = IV(a);
    switch (cmd) {
    case C_FIT: return v->fit ? APP_CMD_CHECKED : 0;
    case C_ACTUAL: return !v->fit && v->zoom == 1000 ? APP_CMD_CHECKED : 0;
    case C_ZIN: case C_ZOUT: return v->loaded ? 0 : APP_CMD_DISABLED;
    case C_PREV: case C_NEXT: return v->nents > 1 ? 0 : APP_CMD_DISABLED;
    case C_WALL: case C_EDIT: return v->loaded ? 0 : APP_CMD_DISABLED;
    default: return 0;
    }
}

static void dialog_done(struct app *a, int id, int result, const char *text)
{
    if (id == D_OPEN && result == 1) load(a, text);
}

/* ---- drawing ---- */
static void box_scale(struct iv *v, uint32_t *dst, int dw, int dh)
{
    /* average the source pixels covered by each destination pixel (sampled at most 6x6) */
    for (int y = 0; y < dh; y++) {
        int sy0 = (int)((int64_t)y * v->h / dh), sy1 = (int)((int64_t)(y + 1) * v->h / dh);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        int ystep = (sy1 - sy0 + 5) / 6;
        for (int x = 0; x < dw; x++) {
            int sx0 = (int)((int64_t)x * v->w / dw), sx1 = (int)((int64_t)(x + 1) * v->w / dw);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            int xstep = (sx1 - sx0 + 5) / 6;
            uint32_t sa = 0, sr = 0, sg = 0, sb = 0, n = 0;
            for (int sy = sy0; sy < sy1 && sy < v->h; sy += ystep)
                for (int sx = sx0; sx < sx1 && sx < v->w; sx += xstep) {
                    uint32_t p = v->px[(size_t)sy * v->w + sx], al = p >> 24;
                    sa += al; sr += (p >> 16 & 255) * al; sg += (p >> 8 & 255) * al; sb += (p & 255) * al; n++;
                }
            if (!n || !sa) { dst[(size_t)y * dw + x] = 0; continue; }
            uint32_t r = sr / sa, g = sg / sa, b = sb / sa, al = sa / n;
            dst[(size_t)y * dw + x] = NTOS_ARGB(al, r, g, b);
        }
    }
}

static void paint_checker(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r)
{
    struct ntos_rect clip;
    if (!ntos_rect_intersect(r, &gc->clip, &clip)) return;
    struct ntos_rect old = ntos_gc_push_clip(gc, r);
    const int sq = 12;
    for (int y = r->y; y < r->y + r->h; y += sq)
        for (int x = r->x; x < r->x + r->w; x += sq) {
            struct ntos_rect q = ntos_rect_make(x, y, sq, sq);
            ntos_fill_rect(gc, &q, (((x - r->x) / sq + (y - r->y) / sq) & 1) ? th->surface_alt : th->surface);
        }
    ntos_gc_restore_clip(gc, old);
}

static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct iv *v = IV(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *c = ntos_font_get(NTOS_FONT_CAPTION), *h1 = ntos_font_get(NTOS_FONT_HEADING);
    struct ntos_rect cv = canvas(a);
    /* toolbar */
    struct ntos_rect tb = ntos_rect_make(a->content.x, a->content.y, a->content.w, TOOL_H);
    ntos_fill_rect(gc, &tb, th->surface);
    ntos_hline(gc, tb.x, tb.y + tb.h - 1, tb.w, th->border);
    static const struct { const char *label; int w, cmd; } B[] = {
        { "Open", 64, C_OPEN }, { "<", 36, C_PREV }, { ">", 36, C_NEXT }, { "Fit", 48, C_FIT }, { "100%", 56, C_ACTUAL },
        { "-", 36, C_ZOUT }, { "+", 36, C_ZIN } };
    int x = tb.x + NTOS_SPACE_M;
    for (unsigned i = 0; i < sizeof B / sizeof B[0]; i++) {
        struct ntos_rect r = ntos_rect_make(x, tb.y + 6, B[i].w, 32);
        uint32_t st = 0;
        if (cmd_state(a, B[i].cmd) & APP_CMD_DISABLED) st |= NTOS_UI_DISABLED;
        if (B[i].cmd == C_FIT && v->fit) st |= NTOS_UI_CHECKED;
        app_button(a, gc, th, &r, B[i].label, st);
        x += B[i].w + (i == 0 || i == 2 || i == 4 ? NTOS_SPACE_L : NTOS_SPACE_S);
    }
    /* canvas */
    ntos_fill_rect(gc, &cv, th->bg);
    struct ntos_rect old = ntos_gc_push_clip(gc, &cv);
    if (v->loaded) {
        int z = eff_zoom(a);
        int iw = (int)((int64_t)v->w * z / 1000), ih = (int)((int64_t)v->h * z / 1000);
        if (iw < 1) iw = 1;
        if (ih < 1) ih = 1;
        struct ntos_rect dst = ntos_rect_make(cv.x + (cv.w - iw) / 2 + v->panx, cv.y + (cv.h - ih) / 2 + v->pany, iw, ih);
        if (v->has_alpha) paint_checker(gc, th, &dst);
        struct ntos_surface src = { v->px, v->w, v->h, v->w, 0 };
        if (z < 667 && iw * ih <= 4 * 1024 * 1024) {
            if (!v->cache_valid || v->cache_zoom != z || v->cache.width != iw || v->cache.height != ih) {
                if (v->cache.pixels) app_free(a, v->cache.pixels);
                v->cache.pixels = app_alloc(a, (size_t)iw * (size_t)ih * 4);
                v->cache_valid = 0;
                if (v->cache.pixels) {
                    box_scale(v, v->cache.pixels, iw, ih);
                    v->cache.width = iw; v->cache.height = ih; v->cache.stride = iw; v->cache_zoom = z; v->cache_valid = 1;
                }
            }
        }
        if (v->cache_valid && z < 667 && v->cache.width == iw && v->cache.height == ih) ntos_blit_alpha(gc, dst.x, dst.y, &v->cache, 0, 255);
        else ntos_blit_scaled(gc, &dst, &src, 0);
    } else if (v->failed) {
        int w = cv.w - 2 * NTOS_SPACE_L > 480 ? 480 : cv.w - 2 * NTOS_SPACE_L;
        int px = cv.x + (cv.w - w) / 2, py = cv.y + cv.h / 2 - 70;
        ntos_icon_draw(gc, th, NTOS_ICON_IMAGE, px + w / 2 - 24, py - 56, 48);
        ntos_font_draw(gc, h1, px, py, "This image cannot be displayed", -1, th->text);
        ntos_font_draw(gc, f, px, py + 34, v->name, -1, th->text_dim);
        /* wrap the reason */
        const char *p = v->err; int y = py + 62;
        while (*p) {
            int n = ntos_font_fit(f, p, -1, w);
            if (n < 1) n = 1;
            if (p[n]) { int k = n; while (k > 0 && p[k] != ' ') k--; if (k > 0) n = k; }
            ntos_font_draw(gc, f, px, y, p, n, th->text_dim);
            y += ntos_font_line(f); p += n; if (*p == ' ') p++;
        }
    } else {
        const char *m = "Open an image with File > Open (Ctrl+O)";
        ntos_font_draw(gc, f, cv.x + (cv.w - ntos_font_width(f, m, -1)) / 2, cv.y + cv.h / 2 - 8, m, -1, th->text_dim);
    }
    ntos_gc_restore_clip(gc, old);
    /* status bar */
    struct ntos_rect sb = ntos_rect_make(a->content.x, a->content.y + a->content.h - STATUS_H, a->content.w, STATUS_H);
    ntos_fill_rect(gc, &sb, th->surface);
    ntos_hline(gc, sb.x, sb.y, sb.w, th->border);
    char s[160];
    s[0] = 0;
    if (v->loaded) {
        app_cat(s, sizeof s, v->name); app_cat(s, sizeof s, "     ");
        app_cat_u(s, sizeof s, (uint64_t)v->w); app_cat(s, sizeof s, " x "); app_cat_u(s, sizeof s, (uint64_t)v->h);
        app_cat(s, sizeof s, "     "); app_cat_u(s, sizeof s, (uint64_t)(eff_zoom(a) + 5) / 10); app_cat(s, sizeof s, "%");
        if (v->nents > 1 && v->idx >= 0) {
            app_cat(s, sizeof s, "     "); app_cat_u(s, sizeof s, (uint64_t)v->idx + 1); app_cat(s, sizeof s, " / "); app_cat_u(s, sizeof s, (uint64_t)v->nents);
        }
    } else if (v->failed) app_cat(s, sizeof s, v->name);
    ntos_font_draw(gc, c, sb.x + NTOS_SPACE_M, sb.y + (sb.h - ntos_font_height(c)) / 2, s, -1, th->text_dim);
}

static int event(struct app *a, const struct ntos_event *e)
{
    struct iv *v = IV(a);
    struct ntos_rect cv = canvas(a), tb = ntos_rect_make(a->content.x, a->content.y, a->content.w, TOOL_H);
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        if (ntos_rect_contains(&tb, e->x, e->y)) {
            static const struct { int w, cmd; } B[] = { { 64, C_OPEN }, { 36, C_PREV }, { 36, C_NEXT }, { 48, C_FIT }, { 56, C_ACTUAL }, { 36, C_ZOUT }, { 36, C_ZIN } };
            int x = tb.x + NTOS_SPACE_M;
            for (unsigned i = 0; i < sizeof B / sizeof B[0]; i++) {
                struct ntos_rect r = ntos_rect_make(x, tb.y + 6, B[i].w, 32);
                if (ntos_rect_contains(&r, e->x, e->y)) { if (!(cmd_state(a, B[i].cmd) & APP_CMD_DISABLED)) command(a, B[i].cmd); return 1; }
                x += B[i].w + (i == 0 || i == 2 || i == 4 ? NTOS_SPACE_L : NTOS_SPACE_S);
            }
        } else if (ntos_rect_contains(&cv, e->x, e->y) && v->loaded) {
            v->drag = 1; v->dx0 = e->x; v->dy0 = e->y; v->px0 = v->panx; v->py0 = v->pany;
            return 1;
        }
    } else if (e->type == NTOS_EV_MOUSE_MOVE && v->drag) {
        v->panx = v->px0 + e->x - v->dx0; v->pany = v->py0 + e->y - v->dy0;
        if (v->fit) { int z = eff_zoom(a); v->fit = 0; v->zoom = z; }
        clamp_pan(a);
        return 1;
    } else if (e->type == NTOS_EV_MOUSE_UP) {
        v->drag = 0;
    } else if (e->type == NTOS_EV_MOUSE_WHEEL && v->loaded && ntos_rect_contains(&cv, e->x, e->y)) {
        int z = eff_zoom(a);
        set_zoom(a, e->wheel > 0 ? z * 6 / 5 + 1 : z * 5 / 6, e->x, e->y);
        return 1;
    } else if (e->type == NTOS_EV_KEY_DOWN && e->key == 0 && v->loaded) {
        if (e->codepoint == '+' || e->codepoint == '=') command(a, C_ZIN);
        else if (e->codepoint == '-') command(a, C_ZOUT);
        else if (e->codepoint == '0') command(a, C_FIT);
        else if (e->codepoint == '1') command(a, C_ACTUAL);
        return 1;
    } else if (e->type == NTOS_EV_KEY_DOWN && (e->key == KEY_PGDN || e->key == KEY_PGUP)) {
        step(a, e->key == KEY_PGDN ? 1 : -1);
        return 1;
    } else if (e->type == NTOS_EV_KEY_DOWN && e->key == KEY_SPACE) {
        step(a, 1);
        return 1;
    }
    return 0;
}

static void resized(struct app *a) { clamp_pan(a); }

static int init(struct app *a, const char *arg)
{
    struct iv *v = IV(a);
    v->fit = 1; v->zoom = 1000; v->idx = -1;
    app_set_title(a, 0, 0);
    if (arg && arg[0]) load(a, arg);
    return 0;
}

static void done(struct app *a)
{
    struct iv *v = IV(a);
    free_image(a, v);
    if (v->ents) app_free(a, v->ents);
}

const struct app_def app_imgview = {
    .id = "imgview", .name = "Image Viewer", .width = 800, .height = 560,
    .state_size = sizeof(struct iv), .menus = MENUS, .nmenus = 3,
    .init = init, .done = done, .paint = paint, .event = event, .command = command, .cmd_state = cmd_state,
    .dialog_done = dialog_done, .resized = resized,
};

int imgview_info(struct app *a, int *w, int *h, int *zoom, int *panx, char *err, size_t cap)
{
    struct iv *v = IV(a);
    if (w) *w = v->w;
    if (h) *h = v->h;
    if (zoom) *zoom = eff_zoom(a);
    if (panx) *panx = v->panx;
    if (err && cap) app_copy(err, cap, v->err);
    return v->loaded ? 1 : v->failed ? 2 : 0;
}
