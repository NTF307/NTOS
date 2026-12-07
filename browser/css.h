/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* CSS: parser (rules, selectors, declarations with shorthand expansion), selector matching with specificity, and the
 * cascade that produces a computed style per element (style.c). A deliberate subset, see docs/BROWSER.md. */
#ifndef BROWSER_CSS_H
#define BROWSER_CSS_H

#include "html.h"

/* ---- keywords --------------------------------------------------------------------------------------------- */
#define B_KEYWORDS(X) \
    X(none) X(block) X(inline) X(inline_block, "inline-block") X(list_item, "list-item") X(table) X(table_row, "table-row") \
    X(table_cell, "table-cell") X(table_row_group, "table-row-group") X(table_header_group, "table-header-group") \
    X(table_footer_group, "table-footer-group") X(table_caption, "table-caption") X(table_column, "table-column") \
    X(table_column_group, "table-column-group") X(flex) X(inline_flex, "inline-flex") X(contents) X(grid) X(inline_grid, "inline-grid") X(inline_table, "inline-table") \
    X(static_, "static") X(relative) X(absolute) X(fixed) X(sticky) \
    X(left) X(right) X(center) X(justify) X(both) X(top) X(bottom) X(middle) X(baseline) X(sub) X(super) X(text_top, "text-top") X(text_bottom, "text-bottom") \
    X(ellipsis) X(disclosure_closed, "disclosure-closed") X(disclosure_open, "disclosure-open") X(normal) X(nowrap) X(pre) X(pre_wrap, "pre-wrap") X(pre_line, "pre-line") X(break_spaces, "break-spaces") \
    X(bold) X(bolder) X(lighter) X(italic) X(oblique) X(monospace) X(serif) X(sans_serif, "sans-serif") X(cursive) X(fantasy) \
    X(underline) X(overline) X(line_through, "line-through") X(blink) \
    X(uppercase) X(lowercase) X(capitalize) \
    X(visible) X(hidden) X(scroll) X(auto) X(collapse) X(separate) X(clip) \
    X(disc) X(circle) X(square) X(decimal) X(decimal_leading_zero, "decimal-leading-zero") X(lower_alpha, "lower-alpha") X(upper_alpha, "upper-alpha") \
    X(lower_latin, "lower-latin") X(upper_latin, "upper-latin") X(lower_roman, "lower-roman") X(upper_roman, "upper-roman") X(inside) X(outside) \
    X(solid) X(dashed) X(dotted) X(double_, "double") X(groove) X(ridge) X(inset) X(outset) \
    X(thin) X(medium) X(thick) \
    X(xx_small, "xx-small") X(x_small, "x-small") X(small_, "small") X(large) X(x_large, "x-large") X(xx_large, "xx-large") X(smaller) X(larger) \
    X(row) X(row_reverse, "row-reverse") X(column) X(column_reverse, "column-reverse") X(wrap) X(wrap_reverse, "wrap-reverse") \
    X(flex_start, "flex-start") X(flex_end, "flex-end") X(space_between, "space-between") X(space_around, "space-around") \
    X(space_evenly, "space-evenly") X(stretch) X(start) X(end) \
    X(border_box, "border-box") X(content_box, "content-box") \
    X(transparent) X(currentcolor) X(inherit) X(initial) X(unset) \
    X(min_content, "min-content") X(max_content, "max-content") X(fit_content, "fit-content") \
    X(ltr) X(rtl)

enum {
    K_NONE_ = 0,
#define B_K_NAME1(n) K_##n,
#define B_K_NAME2(n, s) K_##n,
#define B_K_PICK(_1, _2, NAME, ...) NAME
#define X(...) B_K_PICK(__VA_ARGS__, B_K_NAME2, B_K_NAME1)(__VA_ARGS__)
    B_KEYWORDS(X)
#undef X
    K_COUNT
};

/* ---- values ----------------------------------------------------------------------------------------------- */
enum { V_NONE = 0, V_KW, V_NUM, V_PX, V_EM, V_REM, V_PCT, V_COLOR, V_AUTO, V_INHERIT, V_INITIAL, V_VW, V_VH, V_STR, V_CALC, V_VAR };      /* V_CALC: n = percent part, color = px part (x64, as int32) */
#define V_FP 64                                         /* fixed point: 1/64 */
#define COLOR_CURRENT 0x01000000u                       /* V_COLOR payload meaning currentColor (alpha byte 01, never a real colour) */

/* 1 if the function name (n bytes) is [repeating-]linear-gradient, [repeating-]radial-gradient or [repeating-]conic-gradient */
int b_gradient_name(const char *s, size_t n);

struct b_val {
    uint8_t kind;
    uint8_t kw2;                                        /* second keyword (e.g. overflow x/y) */
    uint16_t kw;
    int32_t n;                                          /* x64 */
    uint32_t color;                                     /* 0xAARRGGBB */
    const char *str;
};

enum {
    P_NONE = 0,
    P_DISPLAY, P_POSITION, P_FLOAT, P_CLEAR, P_VISIBILITY, P_OVERFLOW_X, P_OVERFLOW_Y,
    P_MARGIN_TOP, P_MARGIN_RIGHT, P_MARGIN_BOTTOM, P_MARGIN_LEFT,
    P_PADDING_TOP, P_PADDING_RIGHT, P_PADDING_BOTTOM, P_PADDING_LEFT,
    P_BORDER_TOP_WIDTH, P_BORDER_RIGHT_WIDTH, P_BORDER_BOTTOM_WIDTH, P_BORDER_LEFT_WIDTH,
    P_BORDER_TOP_STYLE, P_BORDER_RIGHT_STYLE, P_BORDER_BOTTOM_STYLE, P_BORDER_LEFT_STYLE,
    P_BORDER_TOP_COLOR, P_BORDER_RIGHT_COLOR, P_BORDER_BOTTOM_COLOR, P_BORDER_LEFT_COLOR,
    P_WIDTH, P_HEIGHT, P_MIN_WIDTH, P_MAX_WIDTH, P_MIN_HEIGHT, P_MAX_HEIGHT, P_BOX_SIZING,
    P_COLOR, P_BACKGROUND_COLOR, P_BACKGROUND_IMAGE, P_BG_REPEAT, P_BG_SIZE, P_BG_POS, P_ASPECT_RATIO,
    P_FONT_SIZE, P_FONT_WEIGHT, P_FONT_STYLE, P_FONT_FAMILY, P_LINE_HEIGHT,
    P_TEXT_ALIGN, P_TEXT_DECORATION, P_TEXT_TRANSFORM, P_TEXT_INDENT, P_WHITE_SPACE, P_VERTICAL_ALIGN, P_LETTER_SPACING,
    P_LIST_STYLE_TYPE, P_LIST_STYLE_POSITION,
    P_FLEX_DIRECTION, P_FLEX_WRAP, P_JUSTIFY_CONTENT, P_ALIGN_ITEMS, P_ALIGN_SELF, P_FLEX_GROW, P_FLEX_SHRINK, P_FLEX_BASIS,
    P_ROW_GAP, P_COLUMN_GAP, P_ORDER,
    P_BORDER_COLLAPSE, P_BORDER_SPACING, P_TABLE_LAYOUT, P_CAPTION_SIDE,
    P_CURSOR, P_OPACITY, P_TRANSFORM, P_TOP, P_RIGHT, P_BOTTOM, P_LEFT, P_Z_INDEX, P_DIRECTION,
    P_TEXT_OVERFLOW, P_GRID_COLS,                                        /* the grid properties below are kept as text and read at layout */
    P_GRID_ROWS, P_GRID_AREAS, P_GRID_AUTO_ROWS, P_GRID_AREA, P_GRID_COLUMN, P_GRID_ROW,   /* grid-column / grid-row are split into the four start/end ones */
    P_GRID_COL_START, P_GRID_COL_END, P_GRID_ROW_START, P_GRID_ROW_END, P_JUSTIFY_ITEMS, P_JUSTIFY_SELF,
    P_GRID_AUTO_COLS, P_GRID_FLOW, P_GRID_TEMPLATE, P_GRID,                /* the last two are shorthands, split into the ones above */
    P_CUSTOM,                                                            /* --name: value (v.str is a struct b_cust) */
    P_RADIUS_TL, P_RADIUS_TR, P_RADIUS_BR, P_RADIUS_BL, P_BORDER_RADIUS,   /* border-radius is split into the four corners */
    P_BOX_SHADOW,                                                        /* v.str is a struct b_shadow list (NULL: none) */
    P_CONTENT, P_COUNTER_RESET, P_COUNTER_INC,                           /* content: v.str is the encoded value (NULL: none); the counters are "name n ..." text */
    P_COUNT
};

struct b_decl { uint8_t prop, important; struct b_val v; struct b_decl *next; };

/* box-shadow: lengths in px (em taken as 16 px), the colour as parsed (COLOR_CURRENT = the element's text colour) */
struct b_shadow { int16_t dx, dy, blur, spread; uint32_t color; uint8_t inset; const struct b_shadow *next; };

/* CSS custom properties. A declaration whose value has var() is kept as text (kind V_VAR, v.str is a struct b_vardecl) and resolved against the element's
 * custom properties when its style is computed; the answer is cached for the table it was resolved with. */
struct b_cust { const char *name, *val; const struct b_cust *next; };   /* name with its "--"; the nearest definition comes first */
struct b_vardecl { const char *raw; const struct b_cust *tbl; struct b_decl *res; uint8_t done; };
/* The declarations a property value (text, n bytes) stands for: what the parser would have emitted, without the var() handling. */
struct b_decl *b_css_parse_value(struct b_arena *a, int prop, const char *t, size_t n, int important, const char *base);

/* ---- selectors ---------------------------------------------------------------------------------------------- */
enum { A_EXISTS, A_EQ, A_INCLUDES, A_DASH, A_PREFIX, A_SUFFIX, A_SUBSTR };
struct b_selattr { const char *name, *value; uint8_t op; };
enum { PS_FIRST_CHILD = 1, PS_LAST_CHILD = 2, PS_ONLY_CHILD = 4, PS_HOVER = 8, PS_LINK = 16, PS_ROOT = 32, PS_EMPTY = 64, PS_NEVER = 128,
       PS_FOCUS = 256, PS_FIRST_OF_TYPE = 512, PS_LAST_OF_TYPE = 1024, PS_CHECKED = 2048 };

struct b_cmp;
struct b_alt { struct b_cmp *c; int n; uint8_t neg; struct b_alt *next; };   /* :is(a, b) / :where(...) (any must match) or :not(a, b) (none may) */
struct b_cmp {                                          /* one compound selector */
    const char *tag;                                    /* NULL or "*" = any */
    const char *id;
    const char **classes; int nclasses;
    struct b_selattr *attrs; int nattrs;
    uint16_t pseudo;                                    /* PS_* */
    int8_t nth_a, nth_b; uint8_t has_nth;               /* :nth-child(an+b) */
    struct b_alt *alts;                                 /* :is() / :where() / :not() lists of compound selectors */
    uint8_t pel;                                        /* 1 = ::before, 2 = ::after (on the subject only): the rule styles a generated box, not the element */
    uint8_t comb;                                       /* how this compound relates to the one on its left: ' ' > + ~ ; 0 for the first */
};

struct b_sel { struct b_cmp *c; int n; uint32_t spec; };   /* c[0] is the leftmost compound, c[n-1] the subject */

struct b_rule {
    struct b_sel sel;
    struct b_decl *decls;
    uint32_t order;
    uint8_t origin;                                     /* 0 = user agent, 1 = author */
    struct b_rule *bucket_next;
};

struct b_sheet {
    struct b_arena *arena;
    struct b_rule **rules; int nrules, cap;
    uint32_t next_order;
    int viewport_w;                                     /* for @media (min/max-width) */
    int viewport_h;                                     /* for @media (min/max-height) */
    const char *base;                                   /* what relative url()s in the text being parsed resolve against (NULL = leave them as written) */
    int bp[16], nbp;                                    /* widths where some @media result flips: it depends on (viewport_w >= bp[i]) */
    int bph[16], nbph;                                  /* the same for heights */
    struct b_rule *pseudo;                              /* the ::before / ::after rules, in source order (not in the buckets) */
    /* lookup buckets built by b_sheet_index() */
    struct b_rule **by_id, **by_class, **by_tag, *universal;
    int nbuckets;
    int indexed;
};

void b_sheet_init(struct b_sheet *s, struct b_arena *a, int viewport_w);
/* Parse CSS text and append its rules. origin 0 = UA, 1 = author. Never fails on bad input (it skips it). */
void b_css_parse(struct b_sheet *s, const char *css, size_t len, int origin);
void b_sheet_index(struct b_sheet *s);
/* Parse a style="..." attribute into a declaration list. */
struct b_decl *b_css_parse_decls(struct b_arena *a, const char *css, size_t len);
/* the same with a base address for url() values (a style="" attribute resolves against the document) */
struct b_decl *b_css_parse_decls_base(struct b_arena *a, const char *css, size_t len, const char *base);

struct b_hover { const struct b_node *node; };
int b_sel_match(const struct b_sel *sel, const struct b_node *n, const struct b_node *hover);
/* the same for a rule with ::before / ::after: does its subject part match the element the box belongs to */
int b_sel_match_pseudo(const struct b_sel *sel, const struct b_node *n, const struct b_node *hover);

/* ---- computed style ------------------------------------------------------------------------------------------ */
struct b_len { int32_t v, add; uint8_t kind; };         /* kind: 0 = auto, 1 = px, 2 = percent, 3 = percent + add px (calc); v, add x64 */
enum { L_AUTO = 0, L_PX = 1, L_PCT = 2, L_CALC = 3 };

struct b_style {
    uint8_t display, position, float_, clear, visibility, overflow_x, overflow_y, box_sizing;
    uint8_t text_align, text_decoration, text_transform, white_space, vertical_align, direction, text_overflow;
    uint8_t font_bold, font_italic, font_mono;
    uint8_t list_style_type, list_inside;
    uint8_t flex_dir, flex_wrap, justify, align_items, align_self;
    uint8_t border_collapse, table_fixed;
    uint8_t border_style[4];                            /* 0 none 1 solid 2 dashed 3 dotted 4 double ... (K_*) */
    struct b_len off[4];                                /* top, right, bottom, left (position: relative) */
    struct b_len margin[4], padding[4], width, height, min_w, max_w, min_h, max_h, flex_basis, text_indent;
    int32_t border_w[4];                                /* px x64 */
    uint32_t border_color[4], color, bg;
    int32_t font_px;                                    /* x64 */
    int32_t line_height;                                /* x64 px; <0 = normal; resolved against the used face at layout */
    int32_t line_height_num;                            /* x64 multiplier when the author gave a number, else 0 */
    int32_t flex_grow, flex_shrink;                     /* x64 */
    int32_t row_gap, column_gap;                        /* px x64 */
    int32_t border_spacing;                             /* px x64 */
    int32_t order;
    int32_t z_index;                                    /* integer; 0 when auto */
    uint8_t fx;                                         /* bit 0: opacity < 1, bit 1: a transform: either makes a stacking context (nothing is composited or transformed) */
    uint8_t z_set;                                      /* z_index is an integer (not auto): the box makes a stacking context of its own */
    const char *bg_image;
    const char *bg_repeat, *bg_size, *bg_pos;           /* background-repeat / -size / -position: the value text, read when painted */
    int32_t aspect;                                     /* aspect-ratio width/height x4096; 0 = auto */
    const char *bg_grad;                                /* "linear-gradient(...)" / "radial-gradient(...)" text, painted by gradient.c */
    const char *grid_cols, *grid_rows, *grid_areas, *grid_auto_rows, *grid_auto_cols;   /* grid-template-columns / -rows / -areas, grid-auto-rows: text, parsed at layout against the container */
    const char *grid_area;                              /* grid-area (a name, or "r / c / r / c") */
    const char *gpl[4];                                 /* grid-column-start, -end, grid-row-start, -end: text ("2", "-1", "span 2", "name") */
    uint8_t justify_items, justify_self;
    uint8_t grid_flow;                                  /* grid-auto-flow: 1 = column, 2 = dense */
    const struct b_cust *cust;                          /* the custom properties in effect (inherited), nearest first */
    const struct b_shadow *shadow;                      /* box-shadow, first layer first */
    const char *ctr_reset, *ctr_inc;                    /* counter-reset / counter-increment: "name n name n" */
    int16_t radius[4];                                  /* border-radius: top-left, top-right, bottom-right, bottom-left, in px or (radius_pct bit set) percent */
    uint8_t radius_pct;
};
/* margin/padding/border index order: 0 top, 1 right, 2 bottom, 3 left */

struct b_styles {                                       /* per-document style context */
    struct b_doc *doc;
    struct b_sheet sheet;
    int viewport_w, viewport_h;
    const struct b_node *hover;
    const char *doc_base;                               /* set by the caller before b_style_document: the document address (after <base>), for <style> and style="" url()s */
    const char *const *sheet_base;                      /* the same per <link>ed sheet: its own final address (entries may be NULL) */
    struct b_snode **ibuck;                             /* interned computed styles (identical styles are stored once and shared; never modified) */
    int nintern;                                        /* distinct styles stored */
    struct b_style *tmp;                                /* the style being computed (one at a time: it is interned before the children are visited) */
    int nsynth;                                         /* ::before / ::after boxes created (capped) */
    struct { char name[24]; int v; } ctr[16]; int nctr; /* CSS counters, in document order (no nesting scopes) */
};

/* Build the UA sheet, collect <style> elements (and the caller-supplied external sheets) and compute every element's style.
 * ext_css[i] are the texts of external stylesheets in document order of their <link>s (may be NULL). */
int b_style_document(struct b_styles *st, struct b_doc *d, int viewport_w, int viewport_h, const char *const *ext_css, const size_t *ext_len, int next);
/* The same, telling where each piece of CSS came from so url() values resolve against it: doc_base for <style> and style="" (the document's
 * address after <base>), sheet_base[i] for the i-th <link>ed sheet (its final address). Both must stay valid as long as the styles are used. */
int b_style_document_base(struct b_styles *st, struct b_doc *d, int viewport_w, int viewport_h, const char *const *ext_css, const size_t *ext_len, int next,
                          const char *doc_base, const char *const *sheet_base);
/* Recompute styles after hover changes (cheap enough for pages of this size). */
void b_style_recompute(struct b_styles *st);
/* 1 if moving the viewport to new_w x new_h changes the outcome of an @media query the sheets contained (so styles must be redone). */
int b_style_needs_restyle(const struct b_styles *st, int new_w, int new_h);
const struct b_style *b_node_style(const struct b_node *n);
/* <link rel=stylesheet href> targets in document order (up to max); returns the count. */
int b_style_links(const struct b_doc *d, const char **hrefs, int max);

int b_parse_color(const char *s, size_t n, uint32_t *out);
const char *b_ua_css(void);

#endif
