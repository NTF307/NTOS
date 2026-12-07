/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Layout: turns the styled DOM into a box tree of integer-pixel boxes.
 *   - block formatting with margin collapsing and simple left/right floats,
 *   - inline formatting: greedy line breaking on the NTOS faces, text-align, vertical-align baseline/sub/super/middle,
 *   - list markers, auto-layout tables (colspan/rowspan), simplified flexbox, replaced images.
 * Coordinates: every box has x,y,w,h of its border box relative to the content origin of its parent box. The content
 * origin of a box is (m_left_border + padding) from its own top-left, see b_box_content_x/y. */
#ifndef BROWSER_LAYOUT_H
#define BROWSER_LAYOUT_H

#include "css.h"
#include "../gui/font.h"

enum { BK_BLOCK = 0, BK_LINE, BK_TEXT, BK_IMG, BK_MARKER };
enum { BF_INLINE = 1, BF_FLOAT = 2, BF_ANON = 4, BF_ROW = 8, BF_CELL = 16, BF_TABLE = 32, BF_FLEX = 64, BF_LISTITEM = 128 };
enum { BP_NONE = 0, BP_ABS, BP_FIXED };         /* b_box.pos: out-of-flow positioned boxes, children of their containing block, painted last */
enum { MK_NONE = 0, MK_DISC, MK_CIRCLE, MK_SQUARE, MK_TEXT, MK_TRI_R, MK_TRI_D };

struct b_box {
    uint8_t kind, flags, deco, marker, pos; /* deco: K_underline / K_line_through / K_none for text */
    const struct b_node *node;              /* source element (NULL for lines, anonymous boxes and text) */
    const struct b_style *style;
    int32_t x, y, w, h;                     /* border box, relative to the parent's content origin */
    int16_t mar[4], pad[4], bor[4];         /* top, right, bottom, left */
    int16_t base, raise;                    /* inline: baseline offset from the top of the box; vertical shift */
    int16_t rx, ry;                         /* inline position: relative offset, applied after the line is placed */
    struct b_box *first, *last, *next, *parent;
    /* text fragments and markers */
    const char *text; uint32_t len;
    const struct ntos_font *font;
    uint32_t color, bg;
    const struct b_node *link;              /* the <a> this text sits in, or NULL */
    const struct b_node *tn;                /* the DOM text node a text fragment came from (anchors scroll to it), or NULL */
    /* anonymous scratch used while building */
    int32_t aux;
};

struct b_layout_env {
    /* Natural size of an <img> if its data is known (returns 1), else 0. */
    int (*image_size)(void *user, const struct b_node *img, int *w, int *h);
    void *user;
};

struct b_fixed { struct b_box *box; int32_t x0, y0; struct b_fixed *next; };   /* position:fixed boxes: layout position at scroll 0 */

/* An overflow:auto/scroll box whose content is taller than the box. Scrolling moves its children (like b_fixed), so hit testing,
 * selection and form control positions all see the scrolled coordinates. */
struct b_sticky;
struct b_scroller { struct b_box *box; int32_t content_h, view_h, scroll, content_w, view_w, scroll_x; struct b_scroller *next; struct b_sticky *stk; /* position:sticky boxes inside it */ };   /* an axis that cannot scroll has content == view */

/* position:sticky block (any of top/right/bottom/left given). It sticks to the page viewport, or, inside an overflow:auto/scroll box that scrolls,
 * to that box's padding edge (sc). ax/ay: where it sits with nothing scrolled, in px from the page origin (or from the padding edge of sc->box);
 * x0/y0: its box position (relative to its parent) then. The box may move only inside [lox,hix] x [loy,hiy] (its container's content box, in the
 * same space). direct: the box is a child of sc->box, which already moves it when it scrolls. */
struct b_sticky { struct b_box *box; struct b_scroller *sc; int32_t x0, y0, ax, ay, off[4], lox, hix, loy, hiy; int direct; struct b_sticky *next, *snext; };

struct b_layout {
    struct b_arena arena;
    struct b_box *root;                     /* box of <html> (NULL for an empty document) */
    int32_t height;                         /* document height in px */
    int32_t width;                          /* widest extent in px (>= viewport when content overflows) */
    int viewport_w, viewport_h;
    int cut;                                /* 1: the page did not fit the memory budget (the layout or the parse ran out) and is shown in part */
    struct b_fixed *fixed;                  /* every position:fixed box, see b_layout_scroll */
    struct b_sticky *sticky;                /* position:sticky boxes with a top offset, see b_layout_scroll */
    struct b_scroller *scrollers;           /* scrollable inner boxes, see b_scroller_set */
};

/* Lays out an already styled document. mem_limit bounds the box arena (0 = unlimited). Returns 0, or -1 when memory ran out
 * (the partial tree stays valid). */
int  b_layout_document(struct b_layout *L, const struct b_mem *mem, struct b_styles *st, int viewport_w, int viewport_h,
                       const struct b_layout_env *env, size_t mem_limit);
void b_layout_free(struct b_layout *L);
/* Keeps position:fixed boxes at the same place in the viewport: call with the current scroll before painting or hit testing. */
void b_layout_scroll(struct b_layout *L, int sx, int sy);
/* Scrolls an inner box to y (clamped to its range). Returns 1 if it moved. */
int b_scroller_set(struct b_scroller *s, int y);
/* Same for the horizontal offset. */
int b_scroller_setx(struct b_scroller *s, int x);
/* Scrolls by a delta on both axes; returns 1 if anything moved. */
int b_scroller_move(struct b_scroller *s, int dx, int dy);

/* The face a style maps to (CSS font-size to the nearest of the 5 faces). */
const struct ntos_font *b_style_font(const struct b_style *s);
int b_box_content_x(const struct b_box *b);
int b_box_content_y(const struct b_box *b);

/* Serialise a box tree (used by the goldens): (kind x,y wxh children) with text in quotes. */
size_t b_layout_dump(const struct b_box *b, char *buf, size_t cap);

#endif
