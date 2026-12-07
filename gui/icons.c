/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "icons.h"
#include "logo.h"

/* Design box is 100 x 100 units. */
struct ctx { struct ntos_gc *gc; const struct ntos_theme *th; int x, y, size; };

static int sc(const struct ctx *c, int v) { return (v * c->size * 2 + 100) / 200; }      /* round(v * size / 100) */

static void poly(const struct ctx *c, const int16_t *pts, int n, ntos_color col)
{
    uint16_t counts[1] = { (uint16_t)n };
    struct ntos_poly p = { pts, counts, 1 };
    ntos_fill_polygon(c->gc, &p, c->x * 256, c->y * 256, (int32_t)((int64_t)c->size * 65536 / 100), col);
}

static void rrect(const struct ctx *c, int x, int y, int w, int h, int r, ntos_color col)
{
    struct ntos_rect rc = ntos_rect_make(c->x + sc(c, x), c->y + sc(c, y), sc(c, w) ? sc(c, w) : 1, sc(c, h) ? sc(c, h) : 1);
    int rad = sc(c, r);
    ntos_round_rect(c->gc, &rc, rad, col, 0);
}

static void circle(const struct ctx *c, int cx, int cy, int r, ntos_color col) { rrect(c, cx - r, cy - r, 2 * r, 2 * r, r, col); }

/* ---- shapes ---- */
static const int16_t FOLDER_BACK[] = { 10, 24, 38, 24, 46, 33, 90, 33, 90, 80, 10, 80 };
static const int16_t FOLDER_FRONT[] = { 10, 46, 90, 46, 90, 80, 10, 80 };
static const int16_t PAGE[] = { 20, 8, 62, 8, 82, 28, 82, 92, 20, 92 };
static const int16_t PAGE_IN[] = { 25, 13, 60, 13, 77, 30, 77, 87, 25, 87 };
static const int16_t FOLD[] = { 62, 8, 82, 28, 62, 28 };
static const int16_t MOUNT[] = { 30, 76, 50, 46, 62, 62, 70, 52, 90, 76 };

static void folder(const struct ctx *c, ntos_color back, ntos_color front)
{
    poly(c, FOLDER_BACK, 6, back);
    poly(c, FOLDER_FRONT, 4, front);
}

static void page(const struct ctx *c, ntos_color edge, ntos_color body)
{
    poly(c, PAGE, 5, edge);
    poly(c, PAGE_IN, 5, body);
    poly(c, FOLD, 3, edge);
}

static void tile(const struct ctx *c)
{
    struct ntos_rect r = ntos_rect_make(c->x, c->y, c->size, c->size);
    ntos_round_rect(c->gc, &r, c->size * 22 / 100, c->th->accent, 0);
}

void ntos_icon_draw(struct ntos_gc *gc, const struct ntos_theme *th, int icon, int x, int y, int size)
{
    struct ctx c = { gc, th, x, y, size };
    ntos_color cream = th->brand_cream, ink = ntos_with_alpha(th->brand_ink, 70);
    switch (icon) {
    case NTOS_ICON_FOLDER:
        folder(&c, th->accent, ntos_lerp_color(th->accent, th->brand_cream, 70));
        break;
    case NTOS_ICON_FILE:
    case NTOS_ICON_TEXT:
    case NTOS_ICON_IMAGE:
    case NTOS_ICON_VIDEO:
        page(&c, th->text_dim, th->surface);
        if (icon == NTOS_ICON_TEXT)
            for (int i = 0; i < 4; i++) rrect(&c, 31, 40 + i * 12, i == 3 ? 24 : 38, 5, 2, th->text_dim);
        if (icon == NTOS_ICON_VIDEO) {
            static const int16_t PL[] = { 38, 40, 38, 74, 66, 57 };
            poly(&c, PL, 3, th->accent);
        }
        if (icon == NTOS_ICON_IMAGE) {
            poly(&c, MOUNT, 5, th->accent);
            circle(&c, 40, 38, 7, th->accent);
        }
        break;
    case NTOS_ICON_LOCK:
        rrect(&c, 26, 44, 48, 40, 8, th->text_dim);
        rrect(&c, 34, 14, 32, 44, 16, th->text_dim);
        rrect(&c, 42, 22, 16, 36, 8, th->bg);
        rrect(&c, 26, 44, 48, 40, 8, th->text_dim);
        circle(&c, 50, 62, 6, th->bg);
        break;
    case NTOS_ICON_APP_FILES:
        tile(&c);
        {
            static const int16_t B[] = { 18, 28, 41, 28, 48, 37, 82, 37, 82, 72, 18, 72 };
            static const int16_t F[] = { 18, 47, 82, 47, 82, 72, 18, 72 };
            poly(&c, B, 6, cream);
            poly(&c, F, 4, ink);
        }
        break;
    case NTOS_ICON_APP_EDITOR:
        tile(&c);
        {
            static const int16_t P[] = { 29, 17, 59, 17, 73, 31, 73, 83, 29, 83 };
            static const int16_t K[] = { 59, 17, 73, 31, 59, 31 };
            poly(&c, P, 5, cream);
            poly(&c, K, 3, ink);
            rrect(&c, 37, 44, 28, 5, 2, th->accent);
            rrect(&c, 37, 55, 28, 5, 2, th->accent);
            rrect(&c, 37, 66, 17, 5, 2, th->accent);
        }
        break;
    case NTOS_ICON_APP_IMGVIEW:
        tile(&c);
        {
            static const int16_t M[] = { 22, 68, 40, 44, 52, 58, 60, 49, 78, 68 };
            rrect(&c, 16, 24, 68, 52, 6, cream);
            rrect(&c, 22, 30, 56, 40, 3, th->accent);
            poly(&c, M, 5, cream);
            circle(&c, 64, 42, 6, cream);
        }
        break;
    case NTOS_ICON_APP_SETTINGS:
        tile(&c);
        rrect(&c, 20, 29, 60, 6, 3, cream);
        rrect(&c, 20, 47, 60, 6, 3, cream);
        rrect(&c, 20, 65, 60, 6, 3, cream);
        circle(&c, 36, 32, 11, th->accent);  circle(&c, 36, 32, 8, cream);
        circle(&c, 64, 50, 11, th->accent);  circle(&c, 64, 50, 8, cream);
        circle(&c, 46, 68, 11, th->accent);  circle(&c, 46, 68, 8, cream);
        break;
    case NTOS_ICON_APP_CLAUDE: {
        static const int16_t TAIL[] = { 30, 62, 30, 82, 50, 62 };
        tile(&c);
        rrect(&c, 18, 22, 64, 46, 10, cream);
        poly(&c, TAIL, 3, cream);
        circle(&c, 36, 45, 5, th->accent); circle(&c, 50, 45, 5, th->accent); circle(&c, 64, 45, 5, th->accent);
        break;
    }
    case NTOS_ICON_APP_BROWSER:                    /* globe: disc, two meridians and two parallels */
        tile(&c);
        circle(&c, 50, 50, 31, cream);
        circle(&c, 50, 50, 28, th->accent);
        circle(&c, 50, 50, 17, cream);  circle(&c, 50, 50, 14, th->accent);
        rrect(&c, 47, 20, 6, 60, 3, cream);
        rrect(&c, 20, 47, 60, 6, 3, cream);
        rrect(&c, 26, 33, 48, 4, 2, cream);
        rrect(&c, 26, 63, 48, 4, 2, cream);
        break;
    case NTOS_ICON_APP_VIDEO: {
        static const int16_t PL[] = { 40, 36, 40, 66, 66, 51 };
        tile(&c);
        rrect(&c, 16, 24, 68, 52, 8, cream);
        poly(&c, PL, 3, th->accent);
        break;
    }
    case NTOS_ICON_POWER:
        tile(&c);
        circle(&c, 50, 54, 26, cream);
        circle(&c, 50, 54, 19, th->accent);
        rrect(&c, 38, 20, 24, 30, 0, th->accent);                      /* the gap in the ring */
        rrect(&c, 46, 22, 8, 34, 4, cream);
        break;
    case NTOS_ICON_APP_ABOUT:
        ntos_logo_tile(gc, th, x, y, size, 0);
        break;
    default:
        tile(&c);
        rrect(&c, 28, 28, 44, 44, 8, cream);
        break;
    }
}

static int lc(int ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch; }

static int ext_in(const char *name, const char *list)
{
    const char *dot = 0;
    for (const char *p = name; *p; p++) if (*p == '.') dot = p;
    if (!dot || dot == name) return 0;
    dot++;
    size_t n = strlen(dot);
    const char *p = list;
    while (*p) {
        const char *q = p;
        while (*q && *q != ',') q++;
        if ((size_t)(q - p) == n) {
            size_t i = 0;
            while (i < n && lc((unsigned char)dot[i]) == lc((unsigned char)p[i])) i++;
            if (i == n) return 1;
        }
        p = *q ? q + 1 : q;
    }
    return 0;
}

int ntos_icon_for_name(const char *name)
{
    if (ext_in(name, "png,jpg,jpeg,bmp,webp")) return NTOS_ICON_IMAGE;
    if (ext_in(name, "avi")) return NTOS_ICON_VIDEO;
    if (ext_in(name, "txt,md,c,h,py,log,ini,cfg,json,xml,html,css,js,asm,sh,csv,conf")) return NTOS_ICON_TEXT;
    return NTOS_ICON_FILE;
}

int ntos_icon_for_app_id(const char *id)
{
    if (!strcmp(id, "files")) return NTOS_ICON_APP_FILES;
    if (!strcmp(id, "editor")) return NTOS_ICON_APP_EDITOR;
    if (!strcmp(id, "imgview")) return NTOS_ICON_APP_IMGVIEW;
    if (!strcmp(id, "settings")) return NTOS_ICON_APP_SETTINGS;
    if (!strcmp(id, "about")) return NTOS_ICON_APP_ABOUT;
    if (!strcmp(id, "claude-gui")) return NTOS_ICON_APP_CLAUDE;
    if (!strcmp(id, "browser")) return NTOS_ICON_APP_BROWSER;
    if (!strcmp(id, "video")) return NTOS_ICON_APP_VIDEO;
    if (!strcmp(id, "power")) return NTOS_ICON_POWER;
    return NTOS_ICON_APP_GENERIC;
}

static int ends_with(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcmp(s + a - b, suf);
}

int ntos_icon_for_title(const char *t)
{
    if (ends_with(t, "Text Editor")) return NTOS_ICON_APP_EDITOR;
    if (ends_with(t, "Image Viewer")) return NTOS_ICON_APP_IMGVIEW;
    if (ends_with(t, "Video Player")) return NTOS_ICON_APP_VIDEO;
    if (!strcmp(t, "Shut down NTOS")) return NTOS_ICON_POWER;
    if (ends_with(t, "Files")) return NTOS_ICON_APP_FILES;
    if (ends_with(t, "Settings")) return NTOS_ICON_APP_SETTINGS;
    if (ends_with(t, "About NTOS")) return NTOS_ICON_APP_ABOUT;
    if (ends_with(t, "Browser")) return NTOS_ICON_APP_BROWSER;
    if (!strcmp(t, "Claude")) return NTOS_ICON_APP_CLAUDE;
    return NTOS_ICON_APP_GENERIC;
}
