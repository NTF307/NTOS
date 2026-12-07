/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Print to PDF (raster): the laid-out page is painted onto A4 pages and each page is stored as a few strips of an image (Flate with PNG predictors,
 * made by the screenshot PNG encoder). The text is not selectable; what you see on the screen is what comes out. */
#ifndef BROWSER_PDF_H
#define BROWSER_PDF_H

#include <stddef.h>
#include <stdint.h>
#include "layout.h"
#include "paint.h"

#define B_PDF_MAX_PAGES 40

/* The PDF of the whole document in *out (allocated with re: re(ctx, NULL, n) allocates, re(ctx, p, 0) frees, re(ctx, p, n) resizes), *pages = how
 * many pages. The page is laid out at L->viewport_w css px and scaled to the A4 width (the width of the window sets the size of the text).
 * Breaks fall between lines where they can. v supplies the theme (selection and find highlights are not printed). The layout is scrolled to 0.
 * More than B_PDF_MAX_PAGES pages: the rest is left out and *cut is set. Returns 0, -1 out of memory, -2 nothing to print. */
int b_pdf_build(struct b_layout *L, const struct b_view *v, const struct b_paint_env *env, void *(*re)(void *ctx, void *p, size_t n), void *ctx,
                uint8_t **out, size_t *len, int *pages, int *cut);

/* The file name for a printed page: the title (untrusted) cleaned like a download name and ".pdf" added; the host of url if there is no
 * usable title; "page.pdf" at the last. At most cap-1 characters. */
void b_pdf_name(const char *title, const char *url, char *out, size_t cap);

#endif
