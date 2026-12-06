/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Inline <svg>, basic subset: width/height/viewBox; rect (rx), circle, ellipse, line, polyline, polygon, path (M L H V C Q Z, absolute and
 * relative); fill, stroke, stroke-width, opacity (attributes or style="" on the element, inherited through <g>); <g transform="translate scale matrix">.
 * The element is a replaced box (like <img>): its children are never laid out, they are drawn by b_svg_paint. */
#ifndef BROWSER_SVG_H
#define BROWSER_SVG_H

#include "html.h"
#include "../gui/draw.h"

/* Intrinsic size: the viewBox size, else 300x150. */
void b_svg_size(const struct b_node *svg, int *w, int *h);
/* Draws into the box x,y,w,h (clipped to it); `cur` is the colour for currentColor. */
void b_svg_paint(struct ntos_gc *gc, const struct b_node *svg, uint32_t cur, int x, int y, int w, int h);

/* Starts a paint pass: the work budgets (elements, polygon fills, pixels) are shared by every SVG drawn until the next call, so tiling one SVG
 * over a big box or a page of hostile ones stays bounded. b_paint calls it. */
void b_svg_frame_begin(void);

#endif
