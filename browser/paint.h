/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Paint, hit-testing, selection, find-in-page and text extraction over the layout box tree. Page colours come from the
 * document's CSS; everything the browser itself adds (selection, find highlights, image placeholders) uses the theme. */
#ifndef BROWSER_PAINT_H
#define BROWSER_PAINT_H

#include "layout.h"
#include "../gui/draw.h"
#include "../gui/theme.h"

/* A caret position: a text fragment plus a byte offset into it. Fragments are totally ordered by box->aux. */
struct b_pos { const struct b_box *box; uint32_t off; };

struct b_view {
    const struct ntos_theme *theme;
    int x, y;                               /* screen position of the page origin (already includes -scroll) */
    struct b_pos sel_a, sel_b;              /* selection ends in any order; box == NULL means none */
    const char *find;                       /* highlight every match of this text (ASCII case-insensitive) or NULL */
    struct b_pos find_cur;                  /* the current match, drawn stronger */
};

struct b_paint_env {
    /* Decoded pixels (ARGB, straight alpha) of an <img>, or 0 while it is not available. */
    int (*image_pixels)(void *user, const struct b_node *img, const uint32_t **px, int *w, int *h, int *stride);
    void *user;
    /* The parsed <svg> of an <img> (or a CSS background-image) whose file is SVG: drawn by svg.c at the size it is shown at. Optional. */
    int (*image_svg)(void *user, const struct b_node *img, const struct b_node **svg);
    /* Called for an image (or a background image) whose box is at least partly inside the clip: animations only run for those. Optional. */
    void (*image_shown)(void *user, const struct b_node *img);
};

void b_paint(struct ntos_gc *gc, const struct b_layout *L, const struct b_view *v, const struct b_paint_env *env);

/* Inner scroll boxes (overflow:auto/scroll). Points are in page coordinates. */
struct b_sdrag { struct b_scroller *s; int axis, grab; };   /* axis 0 vertical, 1 horizontal */
/* Wheel over a scrollable box: scrolls the innermost one that can move by (dx, dy) px (positive = right / down). Returns 1 if one did. */
int b_scroll_wheel(struct b_layout *L, int px, int py, int dx, int dy);
/* The innermost scrollable box under a point, or NULL (keyboard scrolling follows the last one clicked). */
struct b_scroller *b_scroller_at(struct b_layout *L, int px, int py);
/* Press on a scroll bar: returns 1 when a thumb drag started (*d filled), 2 when a track click paged, 0 if not on a bar. */
int b_scroll_press(struct b_layout *L, int px, int py, struct b_sdrag *d);
void b_scroll_drag(const struct b_sdrag *d, int px, int py);

struct b_hit {
    const struct b_box *box;                /* innermost box under the point */
    const struct b_node *link;              /* the <a> it is in, or NULL */
    struct b_pos pos;                       /* set when the point is on text */
};
/* Point in page coordinates. Returns 1 if a box was hit. */
int b_hit_test(const struct b_layout *L, int px, int py, struct b_hit *out);
/* The text position closest to a page point (for extending a selection by dragging). Returns 0 if the page has no text. */
int b_nearest_pos(const struct b_layout *L, int px, int py, struct b_pos *out);
/* Selects the word around a position. */
void b_word_at(struct b_pos p, struct b_pos *a, struct b_pos *b);
int b_pos_cmp(struct b_pos a, struct b_pos b);

/* Find: next match after `after` (NULL = from the top), forward or backward, wrapping. *page_y receives the match's top. */
int b_find_next(const struct b_layout *L, const char *needle, const struct b_pos *after, int backwards, struct b_pos *out, int *page_y);
int b_find_count(const struct b_layout *L, const char *needle);

/* Selected text, lines separated by '\n'. NUL-terminated, truncated at cap; returns the length. */
size_t b_extract_text(const struct b_layout *L, struct b_pos a, struct b_pos b, char *buf, size_t cap);

/* Form controls on the page, in document order, with their page-coordinate rectangles (the border box, and the content box
 * inside the border and padding). The UI draws live control state over them and routes the mouse and keys. Returns the count
 * (at most max); controls past max are left out. */
struct b_ctlbox {
    const struct b_node *node;
    const struct b_style *style;
    int x, y, w, h;
    int cx, cy, cw, ch;
};
int b_layout_controls(const struct b_layout *L, struct b_ctlbox *out, int max);
/* Page-coordinate border boxes {x, y, w, h} of the elements with these node ids (the union of their boxes; r[i] stays 0 for an element
 * without a box, e.g. display:none). Returns how many were found. At most B_RECT_MAX ids. */
#define B_RECT_MAX 64
int b_layout_node_rects(const struct b_layout *L, const uint32_t *ids, int n, int (*r)[4]);

#endif
