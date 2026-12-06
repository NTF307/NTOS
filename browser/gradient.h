/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* CSS gradients as backgrounds: linear-gradient (angle or "to <side/corner>", stops with positions) and radial-gradient (circle / ellipse,
 * closest/farthest side/corner or lengths, "at <position>"). The function text is kept in the style and parsed when painted. */
#ifndef BROWSER_GRADIENT_H
#define BROWSER_GRADIENT_H

#include "../gui/draw.h"

/* Paints the gradient `text` ("linear-gradient(...)") over the box x,y,w,h, clipped to gc->clip. Returns 0 if the text is not a usable gradient. */
int b_gradient_paint(struct ntos_gc *gc, const char *text, int x, int y, int w, int h);
/* sin / cos of an angle in degrees, x1024 (shared with the SVG rasteriser) */
int b_iatan2(int64_t y, int64_t x);        /* atan2 in 1/16 degree, -180..180 */
int b_isin(int deg);
int b_icos(int deg);

#endif
