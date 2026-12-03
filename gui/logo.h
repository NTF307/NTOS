/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS brand marks, drawn from polygons (docs/BRAND.md): the fox, the icon tile and the wordmark.
 * No image files; sharp at any size. Colours come from the theme. */
#ifndef NTOS_GUI_LOGO_H
#define NTOS_GUI_LOGO_H

#include "draw.h"
#include "theme.h"

enum ntos_logo_variant {
    NTOS_LOGO_LIGHT,     /* ink fox, red nose: for light backgrounds */
    NTOS_LOGO_DARK,      /* red fox, cream nose: for dark backgrounds */
};

#define NTOS_LOGO_W 230     /* the fox polygon is 230 x 245 design units (SVG viewBox adds a margin) */
#define NTOS_LOGO_H 245

/* Width of the fox drawn `height` px tall. */
int  ntos_logo_width(int height);
/* Fox with the top-left of its polygon bounds at (x,y), `height` px tall. */
void ntos_logo_draw(struct ntos_gc *gc, const struct ntos_theme *th, int variant, int x, int y, int height);
/* Rounded tile (deep red unless `tile` says otherwise) with the ink fox and cream nose, size x size px.
 * tile = 0 uses the brand deep red. Used as the start button. */
void ntos_logo_tile(struct ntos_gc *gc, const struct ntos_theme *th, int x, int y, int size, ntos_color tile);

/* Wordmark "NTOS": "NT" in the theme's wordmark_nt colour, "OS" in wordmark_os. y = top of the capitals. */
int  ntos_wordmark_width(int cap_height);
int  ntos_wordmark_draw(struct ntos_gc *gc, const struct ntos_theme *th, int x, int y, int cap_height);

/* generated data (gui/wordmark_data.c) */
extern const struct ntos_poly ntos_wm_nt, ntos_wm_os;
extern const int ntos_wm_width, ntos_wm_cap;

#endif
