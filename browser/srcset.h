/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* srcset, <picture> and <source>: which image file an <img> loads. All inputs come from web pages, so every read is bounded by the string end and the
 * output is cut at the buffer size. Device pixel ratio is 1; a "w" candidate counts as width / viewport width (sizes= is not used, 100vw is assumed). */
#ifndef BROWSER_SRCSET_H
#define BROWSER_SRCSET_H

#include <stddef.h>

/* 1 if a type= value names a format we can decode (PNG, JPEG, GIF, BMP, SVG, ICO); an empty or missing type is accepted. webp/avif and the rest: 0. */
int b_img_type_ok(const char *type);
/* 1 if a media= value holds for the viewport: only (min-width:Npx) and (max-width:Npx) joined with "and"; anything else does not match. NULL/empty matches. */
int b_img_media_ok(const char *media, int viewport_w);
/* Picks from "url [1.5x|640w], url ...": the smallest candidate whose density is at least 1, else the densest. Copies its URL to out and its density
 * in 1/64 units to *dens (64 = 1x). Returns 1, or 0 if there is no usable candidate. */
int b_srcset_pick(const char *srcset, int viewport_w, char *out, size_t cap, int *dens);

#endif
