/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* The cascade: UA sheet, presentational attributes, <style>/<link> sheets and style="" attributes, ordered by
 * (importance, origin, specificity, source order); inheritance; conversion to computed values. */
#include "css.h"
#include <string.h>

/* Web-content defaults (page colours), not GUI chrome: exempt from the theme.h colour rule. */
static const char ua_css[] =
    "html,body,address,article,aside,blockquote,center,dd,details,dialog,dir,div,dl,dt,fieldset,figcaption,figure,footer,form,header,hgroup,"
    "main,menu,nav,ol,p,section,summary,ul,h1,h2,h3,h4,h5,h6,hr,pre,xmp,legend,optgroup,noscript,frameset,frame{display:block}"
    "head,link,meta,script,style,title,base,template,area,param,source,track,datalist,noframes,canvas,audio,video,iframe,object,embed,map{display:none}"
    "body{margin:8px}"
    "h1{font-size:2em;font-weight:bold;margin:.67em 0}h2{font-size:1.5em;font-weight:bold;margin:.83em 0}"
    "h3{font-size:1.17em;font-weight:bold;margin:1em 0}h4{font-weight:bold;margin:1.33em 0}"
    "h5{font-size:.83em;font-weight:bold;margin:1.67em 0}h6{font-size:.67em;font-weight:bold;margin:2.33em 0}"
    "p,dl,menu,pre,xmp,figure{margin:1em 0}ul,ol{margin:1em 0}blockquote{margin:1em 40px}dd{margin-left:40px}"
    "ul,ol,menu,dir{padding-left:40px}ul ul,ul ol,ol ul,ol ol{margin:0}"
    "ul{list-style-type:disc}ol{list-style-type:decimal}ul ul{list-style-type:circle}ul ul ul{list-style-type:square}li{display:list-item}"
    "pre,xmp,textarea{white-space:pre;font-family:monospace}code,kbd,samp,tt{font-family:monospace}"
    "b,strong,th{font-weight:bold}i,em,cite,var,dfn,address{font-style:italic}u,ins{text-decoration:underline}s,strike,del{text-decoration:line-through}"
    "a:link{color:#0000ee;text-decoration:underline}small{font-size:.83em}big{font-size:1.17em}"
    "sub{vertical-align:sub;font-size:.83em}sup{vertical-align:super;font-size:.83em}mark{background-color:#ffff00;color:#000}"
    "hr{border-top:1px solid #9a9a9a;margin:8px 0;height:0}center{text-align:center}"
    "table{display:table;border-spacing:2px;box-sizing:border-box}caption{display:table-caption;text-align:center}"
    "thead{display:table-header-group}tbody{display:table-row-group}tfoot{display:table-footer-group}tr{display:table-row}"
    "td,th{display:table-cell;padding:1px;vertical-align:middle}th{text-align:center}colgroup{display:table-column-group}col{display:table-column}"
    "details>summary{display:list-item;list-style-type:disclosure-closed;margin-left:16px;cursor:pointer}details[open]>summary{list-style-type:disclosure-open}"
    "details:not([open])>:not(summary){display:none}"
    "button,input,select,textarea{display:inline-block;border:2px solid #767676;padding:1px 6px;background-color:#efefef;color:#000}"
    "[hidden],input[type=hidden]{display:none}input[type=checkbox],input[type=radio]{padding:0}"
    "fieldset{border:2px groove #c0c0c0;padding:7px 12px 10px;margin:0 2px}legend{padding:0 2px}"
    "img{display:inline}";

const char *b_ua_css(void) { return ua_css; }

/* ---- computed style storage -------------------------------------------------------------------------------- */
const struct b_style *b_node_style(const struct b_node *n) { return n->style; }

static void style_defaults(struct b_style *s)
{
    memset(s, 0, sizeof *s);
    s->display = K_inline;
    s->position = K_static_;
    s->float_ = K_none; s->clear = K_none;
    s->visibility = K_visible;
    s->overflow_x = s->overflow_y = K_visible;
    s->box_sizing = K_content_box;
    s->text_align = K_left;
    s->text_decoration = K_none;
    s->text_transform = K_none;
    s->white_space = K_normal;
    s->vertical_align = K_baseline;
    s->list_style_type = K_disc;
    s->flex_dir = K_row; s->flex_wrap = K_nowrap; s->justify = K_flex_start; s->align_items = K_stretch; s->align_self = K_auto; s->justify_items = K_stretch; s->justify_self = K_auto;
    s->border_collapse = K_separate;
    s->color = 0xFF000000u;
    s->bg = 0;
    s->font_px = 16 * V_FP;
    s->line_height = -1;
    s->flex_shrink = V_FP;
    for (int i = 0; i < 4; i++) { s->margin[i].kind = L_PX; s->padding[i].kind = L_PX; }   /* unset = 0, not auto */
    for (int i = 0; i < 4; i++) { s->border_w[i] = 3 * V_FP; s->border_color[i] = COLOR_CURRENT; s->border_style[i] = K_none; }
}

static void inherit_from(struct b_style *s, const struct b_style *p)
{
    s->visibility = p->visibility;
    s->text_align = p->text_align;
    s->text_decoration = p->text_decoration;
    s->text_transform = p->text_transform;
    s->white_space = p->white_space;
    s->list_style_type = p->list_style_type;
    s->list_inside = p->list_inside;
    s->color = p->color;
    s->font_px = p->font_px;
    s->font_bold = p->font_bold; s->font_italic = p->font_italic; s->font_mono = p->font_mono;
    s->line_height = p->line_height; s->line_height_num = p->line_height_num;
    s->border_collapse = p->border_collapse;
    s->border_spacing = p->border_spacing;
    s->direction = p->direction;
    s->text_indent = p->text_indent;
}

/* ---- value conversion ------------------------------------------------------------------------------------- */
struct vctx { const struct b_styles *st; int32_t em; };            /* em in px x64 */

static int32_t px_of(const struct vctx *c, const struct b_val *v)
{
    switch (v->kind) {
    case V_PX: return v->n;
    case V_EM: return (int32_t)((int64_t)v->n * c->em / V_FP);
    case V_REM: return (int32_t)((int64_t)v->n * 16);
    case V_VW: return (int32_t)((int64_t)v->n * c->st->viewport_w / 100);
    case V_VH: return (int32_t)((int64_t)v->n * c->st->viewport_h / 100);
    case V_NUM: return v->n == 0 ? 0 : v->n;
    }
    return 0;
}

static void set_len(struct b_len *l, const struct b_val *v, const struct vctx *c)
{
    switch (v->kind) {
    case V_AUTO: l->kind = L_AUTO; l->v = 0; break;
    case V_PCT: l->kind = L_PCT; l->v = v->n; l->add = 0; break;
    case V_CALC: l->kind = L_CALC; l->v = v->n; l->add = (int32_t)v->color; break;
    case V_PX: case V_EM: case V_REM: case V_VW: case V_VH: case V_NUM: l->kind = L_PX; l->v = px_of(c, v); break;
    default: break;
    }
}

static int is_len_prop(int p)
{
    return (p >= P_MARGIN_TOP && p <= P_PADDING_LEFT) || (p >= P_WIDTH && p <= P_MAX_HEIGHT) || p == P_FLEX_BASIS || p == P_TEXT_INDENT ||
           (p >= P_TOP && p <= P_LEFT);
}

static struct b_len *len_field(struct b_style *s, int p)
{
    switch (p) {
    case P_MARGIN_TOP: case P_MARGIN_RIGHT: case P_MARGIN_BOTTOM: case P_MARGIN_LEFT: return &s->margin[p - P_MARGIN_TOP];
    case P_PADDING_TOP: case P_PADDING_RIGHT: case P_PADDING_BOTTOM: case P_PADDING_LEFT: return &s->padding[p - P_PADDING_TOP];
    case P_WIDTH: return &s->width;
    case P_HEIGHT: return &s->height;
    case P_MIN_WIDTH: return &s->min_w;
    case P_MAX_WIDTH: return &s->max_w;
    case P_MIN_HEIGHT: return &s->min_h;
    case P_MAX_HEIGHT: return &s->max_h;
    case P_FLEX_BASIS: return &s->flex_basis;
    case P_TEXT_INDENT: return &s->text_indent;
    case P_TOP: case P_RIGHT: case P_BOTTOM: case P_LEFT: return &s->off[p - P_TOP];     /* position: relative offsets */
    }
    return 0;
}

static uint8_t *kw_field(struct b_style *s, int p)
{
    switch (p) {
    case P_DISPLAY: return &s->display;
    case P_POSITION: return &s->position;
    case P_FLOAT: return &s->float_;
    case P_CLEAR: return &s->clear;
    case P_VISIBILITY: return &s->visibility;
    case P_OVERFLOW_X: return &s->overflow_x;
    case P_OVERFLOW_Y: return &s->overflow_y;
    case P_BOX_SIZING: return &s->box_sizing;
    case P_TEXT_ALIGN: return &s->text_align;
    case P_TEXT_DECORATION: return &s->text_decoration;
    case P_TEXT_TRANSFORM: return &s->text_transform;
    case P_WHITE_SPACE: return &s->white_space;
    case P_VERTICAL_ALIGN: return &s->vertical_align;
    case P_DIRECTION: return &s->direction;
    case P_TEXT_OVERFLOW: return &s->text_overflow;
    case P_LIST_STYLE_TYPE: return &s->list_style_type;
    case P_FLEX_DIRECTION: return &s->flex_dir;
    case P_FLEX_WRAP: return &s->flex_wrap;
    case P_JUSTIFY_CONTENT: return &s->justify;
    case P_ALIGN_ITEMS: return &s->align_items;
    case P_ALIGN_SELF: return &s->align_self;
    case P_JUSTIFY_ITEMS: return &s->justify_items;
    case P_JUSTIFY_SELF: return &s->justify_self;
    case P_BORDER_COLLAPSE: return &s->border_collapse;
    case P_BORDER_TOP_STYLE: case P_BORDER_RIGHT_STYLE: case P_BORDER_BOTTOM_STYLE: case P_BORDER_LEFT_STYLE: return &s->border_style[p - P_BORDER_TOP_STYLE];
    }
    return 0;
}

static void apply_decl(struct b_style *s, const struct b_style *par, const struct b_decl *d, const struct vctx *c, const struct b_style *def);

/* var(--a[, fallback]) replaced by the custom property's value (itself resolved) or the fallback; 0 when a name has neither or the text does not fit */
static int var_subst(const struct b_cust *cp, const char *in, size_t n, char *out, size_t cap, size_t *o, int depth)
{
    if (depth > 8) return 0;
    for (size_t i = 0; i < n; ) {
        if (i + 4 <= n && b_strneq_ci(in + i, "var(", 4)) {
            size_t j = i + 4, comma = 0;
            int d = 1;
            for (; j < n; j++) {
                if (in[j] == '(') d++;
                else if (in[j] == ')') { if (--d == 0) break; }
                else if (in[j] == ',' && d == 1 && !comma) comma = j;
            }
            if (j >= n) return 0;
            const char *nm = in + i + 4;
            size_t nl = (comma ? comma : j) - (i + 4);
            while (nl && b_isspace((unsigned char)*nm)) { nm++; nl--; }
            while (nl && b_isspace((unsigned char)nm[nl - 1])) nl--;
            const char *val = 0;
            for (const struct b_cust *q = cp; q && !val; q = q->next) if (strlen(q->name) == nl && !memcmp(q->name, nm, nl)) val = q->val;
            if (val) { if (!var_subst(cp, val, strlen(val), out, cap, o, depth + 1)) return 0; }
            else if (comma) {
                const char *fb = in + comma + 1;
                size_t fl = j - comma - 1;
                while (fl && b_isspace((unsigned char)*fb)) { fb++; fl--; }
                while (fl && b_isspace((unsigned char)fb[fl - 1])) fl--;
                if (!var_subst(cp, fb, fl, out, cap, o, depth + 1)) return 0;
            } else return 0;
            i = j + 1;
            continue;
        }
        if (*o + 1 >= cap) return 0;
        out[(*o)++] = in[i++];
    }
    return 1;
}

static void var_apply(struct b_style *s, const struct b_style *par, const struct b_decl *d, const struct vctx *c, const struct b_style *def)
{
    struct b_vardecl *vd = (struct b_vardecl *)d->v.str;
    if (!vd->done || vd->tbl != s->cust) {
        char buf[1024];
        size_t o = 0;
        vd->done = 1; vd->tbl = s->cust; vd->res = 0;
        if (var_subst(s->cust, vd->raw, strlen(vd->raw), buf, sizeof buf, &o, 0)) vd->res = b_css_parse_value(&c->st->doc->arena, d->prop, buf, o, d->important, c->st->doc_base);
    }
    for (const struct b_decl *r = vd->res; r; r = r->next) apply_decl(s, par, r, c, def);
}

static void apply_decl(struct b_style *s, const struct b_style *par, const struct b_decl *d, const struct vctx *c, const struct b_style *def)
{
    int p = d->prop;
    const struct b_val *v = &d->v;
    if (v->kind == V_VAR) { var_apply(s, par, d, c, def); return; }
    if (p == P_CUSTOM || p == P_CONTENT) return;                        /* custom properties and content are read by compute() */
    if (p == P_COUNTER_RESET || p == P_COUNTER_INC) {
        const char *t = v->kind == V_STR && v->str && v->str[0] ? v->str : 0;
        if (p == P_COUNTER_RESET) s->ctr_reset = t; else s->ctr_inc = t;
        return;
    }
    if (v->kind == V_INHERIT || v->kind == V_INITIAL) {
        const struct b_style *src = v->kind == V_INHERIT ? (par ? par : def) : def;
        struct b_len *l = len_field(s, p);
        if (l) { *l = *len_field((struct b_style *)src, p); return; }
        uint8_t *k = kw_field(s, p);
        if (k) { *k = *kw_field((struct b_style *)src, p); return; }
        switch (p) {
        case P_COLOR: s->color = src->color; return;
        case P_BACKGROUND_COLOR: s->bg = src->bg; return;
        case P_FONT_SIZE: s->font_px = src->font_px; return;
        case P_FONT_WEIGHT: s->font_bold = src->font_bold; return;
        case P_FONT_STYLE: s->font_italic = src->font_italic; return;
        case P_FONT_FAMILY: s->font_mono = src->font_mono; return;
        case P_LINE_HEIGHT: s->line_height = src->line_height; s->line_height_num = src->line_height_num; return;
        case P_BORDER_TOP_WIDTH: case P_BORDER_RIGHT_WIDTH: case P_BORDER_BOTTOM_WIDTH: case P_BORDER_LEFT_WIDTH: s->border_w[p - P_BORDER_TOP_WIDTH] = src->border_w[p - P_BORDER_TOP_WIDTH]; return;
        case P_BORDER_TOP_COLOR: case P_BORDER_RIGHT_COLOR: case P_BORDER_BOTTOM_COLOR: case P_BORDER_LEFT_COLOR: s->border_color[p - P_BORDER_TOP_COLOR] = src->border_color[p - P_BORDER_TOP_COLOR]; return;
        case P_ROW_GAP: s->row_gap = src->row_gap; return;
        case P_COLUMN_GAP: s->column_gap = src->column_gap; return;
        case P_BORDER_SPACING: s->border_spacing = src->border_spacing; return;
        case P_FLEX_GROW: s->flex_grow = src->flex_grow; return;
        case P_FLEX_SHRINK: s->flex_shrink = src->flex_shrink; return;
        case P_ORDER: s->order = src->order; return;
        case P_Z_INDEX: s->z_index = src->z_index; s->z_set = src->z_set; return;
        case P_OPACITY: s->fx = (uint8_t)((s->fx & ~1) | (src->fx & 1)); return;
        case P_TRANSFORM: s->fx = (uint8_t)((s->fx & ~2) | (src->fx & 2)); return;
        case P_LIST_STYLE_POSITION: s->list_inside = src->list_inside; return;
        case P_BOX_SHADOW: s->shadow = src->shadow; return;
        case P_RADIUS_TL: case P_RADIUS_TR: case P_RADIUS_BR: case P_RADIUS_BL: {
            int i = p - P_RADIUS_TL;
            s->radius[i] = src->radius[i]; s->radius_pct = (uint8_t)((s->radius_pct & ~(1 << i)) | (src->radius_pct & (1 << i)));
            return;
        }
        }
        return;
    }
    if (is_len_prop(p)) {
        struct b_len *l = len_field(s, p);
        if (p == P_TEXT_INDENT && v->kind == V_AUTO) return;
        set_len(l, v, c);
        return;
    }
    uint8_t *k = kw_field(s, p);
    if (k && v->kind == V_KW) {
        if (p == P_TEXT_DECORATION) { *k = (uint8_t)v->kw; return; }
        *k = (uint8_t)v->kw;
        return;
    }
    switch (p) {
    case P_COLOR: if (v->kind == V_COLOR) s->color = v->color == COLOR_CURRENT ? (par ? par->color : 0xFF000000u) : v->color; break;
    case P_BACKGROUND_COLOR: if (v->kind == V_COLOR) s->bg = v->color == COLOR_CURRENT ? s->color : v->color; break;
    case P_BACKGROUND_IMAGE:
        if (v->kind == V_STR) {
            const char *t = v->str && v->str[0] ? v->str : 0;
            const char *par = t ? strchr(t, 40) : 0;
            int g = par && b_gradient_name(t, (size_t)(par - t));
            s->bg_grad = g ? t : 0;
            s->bg_image = g ? 0 : t;
        }
        break;
    case P_BORDER_TOP_COLOR: case P_BORDER_RIGHT_COLOR: case P_BORDER_BOTTOM_COLOR: case P_BORDER_LEFT_COLOR:
        if (v->kind == V_COLOR) s->border_color[p - P_BORDER_TOP_COLOR] = v->color;
        break;
    case P_BORDER_TOP_WIDTH: case P_BORDER_RIGHT_WIDTH: case P_BORDER_BOTTOM_WIDTH: case P_BORDER_LEFT_WIDTH:
        s->border_w[p - P_BORDER_TOP_WIDTH] = px_of(c, v);
        break;
    case P_FONT_SIZE:
        if (v->kind == V_PCT) s->font_px = (int32_t)((int64_t)v->n * (par ? par->font_px : 16 * V_FP) / (100 * V_FP));
        else if (v->kind == V_EM) s->font_px = (int32_t)((int64_t)v->n * (par ? par->font_px : 16 * V_FP) / V_FP);
        else s->font_px = px_of(c, v);
        if (s->font_px < 1 * V_FP) s->font_px = V_FP;
        break;
    case P_FONT_WEIGHT: s->font_bold = v->kw == K_bold; break;
    case P_FONT_STYLE: s->font_italic = v->kw == K_italic || v->kw == K_oblique; break;
    case P_FONT_FAMILY: s->font_mono = v->kw == K_monospace; break;
    case P_LINE_HEIGHT:
        if (v->kind == V_NUM) { s->line_height_num = v->n; s->line_height = -1; }
        else if (v->kind == V_AUTO) { s->line_height = -1; s->line_height_num = 0; }
        else if (v->kind == V_PCT) { s->line_height_num = (int32_t)((int64_t)v->n / 100); s->line_height = -1; }
        else { s->line_height = px_of(c, v); s->line_height_num = 0; }
        break;
    case P_ROW_GAP: s->row_gap = v->kind == V_PCT ? 0 : px_of(c, v); break;
    case P_COLUMN_GAP: s->column_gap = v->kind == V_PCT ? 0 : px_of(c, v); break;
    case P_BORDER_SPACING: s->border_spacing = px_of(c, v); break;
    case P_BOX_SHADOW: s->shadow = v->kind == V_STR ? (const struct b_shadow *)v->str : 0; break;
    case P_RADIUS_TL: case P_RADIUS_TR: case P_RADIUS_BR: case P_RADIUS_BL: {
        int i = p - P_RADIUS_TL, r;
        if (v->kind == V_PCT) { r = v->n / V_FP; s->radius_pct = (uint8_t)(s->radius_pct | (1 << i)); }
        else { r = px_of(c, v) / V_FP; s->radius_pct = (uint8_t)(s->radius_pct & ~(1 << i)); }
        s->radius[i] = (int16_t)(r < 0 ? 0 : r > 4000 ? 4000 : r);
        break;
    }
    case P_FLEX_GROW: s->flex_grow = v->n; break;
    case P_BG_REPEAT: if (v->kind == V_STR) s->bg_repeat = v->str && v->str[0] ? v->str : 0; break;
    case P_BG_SIZE: if (v->kind == V_STR) s->bg_size = v->str && v->str[0] ? v->str : 0; break;
    case P_BG_POS: if (v->kind == V_STR) s->bg_pos = v->str && v->str[0] ? v->str : 0; break;
    case P_ASPECT_RATIO: s->aspect = v->n; break;
    case P_FLEX_SHRINK: s->flex_shrink = v->n; break;
    case P_ORDER: s->order = v->n / V_FP; break;
    case P_Z_INDEX: s->z_index = v->kind == V_NUM ? v->n / V_FP : 0; s->z_set = v->kind == V_NUM; break;
    case P_OPACITY: s->fx = (uint8_t)((s->fx & ~1) | (v->kind == V_NUM && v->n < V_FP)); break;
    case P_TRANSFORM: s->fx = (uint8_t)((s->fx & ~2) | (v->kind == V_NUM ? 2 : 0)); break;
    case P_GRID_COLS: s->grid_cols = v->kind == V_STR && v->str && v->str[0] ? v->str : 0; break;
    case P_GRID_ROWS: s->grid_rows = v->kind == V_STR && v->str && v->str[0] ? v->str : 0; break;
    case P_GRID_AREAS: s->grid_areas = v->kind == V_STR && v->str && v->str[0] ? v->str : 0; break;
    case P_GRID_AUTO_ROWS: s->grid_auto_rows = v->kind == V_STR && v->str && v->str[0] ? v->str : 0; break;
    case P_GRID_AUTO_COLS: s->grid_auto_cols = v->kind == V_STR && v->str && v->str[0] ? v->str : 0; break;
    case P_GRID_FLOW: s->grid_flow = v->kind == V_STR && v->str ? (uint8_t)((strstr(v->str, "column") ? 1 : 0) | (strstr(v->str, "dense") ? 2 : 0)) : 0; break;
    case P_GRID_AREA: s->grid_area = v->kind == V_STR && v->str && v->str[0] ? v->str : 0; break;
    case P_GRID_COL_START: case P_GRID_COL_END: case P_GRID_ROW_START: case P_GRID_ROW_END:
        s->gpl[p - P_GRID_COL_START] = v->kind == V_STR && v->str && v->str[0] ? v->str : 0; break;
    case P_LIST_STYLE_POSITION: s->list_inside = v->kw == K_inside; break;
    case P_TABLE_LAYOUT: s->table_fixed = v->kw == K_fixed; break;
    default: break;
    }
}

/* ---- presentational attributes ----------------------------------------------------------------------------- */
static struct b_decl *hint_decl(struct b_arena *a, struct b_decl **tail_, const char *css)
{
    struct b_decl *h = b_css_parse_decls(a, css, strlen(css));
    if (h) { struct b_decl *t = h; while (t->next) t = t->next; t->next = *tail_; *tail_ = h; }
    return h;
}

static void length_hint(struct b_arena *a, struct b_decl **list, const char *prop, const char *val)
{
    char css[160];
    size_t n = strlen(val), k = 0, digits = 0;
    while (n && b_isspace((unsigned char)*val)) { val++; n--; }
    const char *pp = prop;
    while (*pp && k + 1 < sizeof css) css[k++] = *pp++;
    css[k++] = ':';
    size_t i = 0;
    for (; i < n && k + 4 < sizeof css && (b_isdigit((unsigned char)val[i]) || val[i] == '.'); i++) { css[k++] = val[i]; digits++; }
    if (!digits) return;
    if (i < n && val[i] == '%') css[k++] = '%'; else { css[k++] = 'p'; css[k++] = 'x'; }
    css[k] = 0;
    hint_decl(a, list, css);
}

static void color_hint(struct b_arena *a, struct b_decl **list, const char *prop, const char *val)
{
    uint32_t c;
    char css[128];
    size_t vl = strlen(val);
    if (vl > 60) return;
    /* legacy colours may omit the '#': "ff0000" */
    int hexonly = vl == 6;
    for (size_t i = 0; hexonly && i < vl; i++) if (!((val[i] >= '0' && val[i] <= '9') || (b_lower(val[i]) >= 'a' && b_lower(val[i]) <= 'f'))) hexonly = 0;
    size_t k = 0;
    while (*prop && k < 30) css[k++] = *prop++;
    css[k++] = ':';
    if (hexonly) css[k++] = '#';
    for (size_t i = 0; i < vl; i++) css[k++] = val[i];
    css[k] = 0;
    if (hexonly || b_parse_color(val, vl, &c)) hint_decl(a, list, css);
}

static struct b_decl *presentational(struct b_arena *a, const struct b_node *n)
{
    struct b_decl *list = 0;
    const char *v;
    int t = n->tag;
    if ((v = b_attr(n, "align"))) {
        if (t == B_T_table || t == B_T_img) {
            if (b_streq_ci(v, "left")) hint_decl(a, &list, "float:left");
            else if (b_streq_ci(v, "right")) hint_decl(a, &list, "float:right");
            else if (b_streq_ci(v, "center") && t == B_T_table) hint_decl(a, &list, "margin-left:auto;margin-right:auto");
        } else if (b_streq_ci(v, "center") || b_streq_ci(v, "left") || b_streq_ci(v, "right") || b_streq_ci(v, "justify")) {
            char css[40];
            size_t k = 0;
            const char *pre = "text-align:";
            while (*pre) css[k++] = *pre++;
            for (const char *q = v; *q && k < 38; q++) css[k++] = (char)b_lower((unsigned char)*q);
            css[k] = 0;
            hint_decl(a, &list, css);
        }
    }
    if ((v = b_attr(n, "valign")) && (t == B_T_td || t == B_T_th || t == B_T_tr || t == B_T_tbody)) {
        if (b_streq_ci(v, "top")) hint_decl(a, &list, "vertical-align:top");
        else if (b_streq_ci(v, "bottom")) hint_decl(a, &list, "vertical-align:bottom");
        else if (b_streq_ci(v, "middle")) hint_decl(a, &list, "vertical-align:middle");
    }
    if ((v = b_attr(n, "bgcolor"))) color_hint(a, &list, "background-color", v);
    if (t == B_T_body) {
        if ((v = b_attr(n, "text"))) color_hint(a, &list, "color", v);
    }
    if (t == B_T_font) {
        if ((v = b_attr(n, "color"))) color_hint(a, &list, "color", v);
        if ((v = b_attr(n, "size"))) {
            static const char *const sz[] = { "x-small", "small", "medium", "large", "x-large", "xx-large", "xx-large" };
            int k = (v[0] == '+' || v[0] == '-') ? 3 + (v[0] == '-' ? -(v[1] - '0') : (v[1] - '0')) : (v[0] - '0') - 1;
            if (k < 0) k = 0;
            if (k > 6) k = 6;
            if (b_isdigit((unsigned char)v[v[0] == '+' || v[0] == '-' ? 1 : 0])) {
                char css[40] = "font-size:";
                strcat(css, sz[k]);
                hint_decl(a, &list, css);
            }
        }
        if ((v = b_attr(n, "face")) && (strstr(v, "mono") || strstr(v, "Courier") || strstr(v, "courier"))) hint_decl(a, &list, "font-family:monospace");
    }
    if (t == B_T_img || t == B_T_svg || t == B_T_table || t == B_T_td || t == B_T_th || t == B_T_hr || t == B_T_col || t == B_T_iframe) {
        if ((v = b_attr(n, "width"))) length_hint(a, &list, "width", v);
        if ((v = b_attr(n, "height"))) length_hint(a, &list, "height", v);
    }
    if (t == B_T_img) {
        if ((v = b_attr(n, "hspace"))) { length_hint(a, &list, "margin-left", v); length_hint(a, &list, "margin-right", v); }
        if ((v = b_attr(n, "vspace"))) { length_hint(a, &list, "margin-top", v); length_hint(a, &list, "margin-bottom", v); }
        if ((v = b_attr(n, "border")) && v[0] != '0') hint_decl(a, &list, "border:1px solid");
    }
    if (t == B_T_table) {
        if ((v = b_attr(n, "border")) && v[0] && v[0] != '0') hint_decl(a, &list, "border:1px solid #808080");
        if ((v = b_attr(n, "cellspacing"))) length_hint(a, &list, "border-spacing", v);
    }
    return list;
}

/* table: cellpadding applies to the cells, and border>0 draws a thin cell border */
static void table_cell_hints(struct b_arena *a, const struct b_node *cell, struct b_decl **list)
{
    const struct b_node *t = cell->parent;
    while (t && t->tag != B_T_table) t = t->parent;
    if (!t) return;
    const char *v;
    if ((v = b_attr(t, "cellpadding"))) {
        length_hint(a, list, "padding-top", v); length_hint(a, list, "padding-right", v);
        length_hint(a, list, "padding-bottom", v); length_hint(a, list, "padding-left", v);
    }
    if ((v = b_attr(t, "border")) && v[0] && v[0] != '0') hint_decl(a, list, "border:1px solid #a0a0a0");
}

/* ---- cascade ----------------------------------------------------------------------------------------------- */
struct pair { uint64_t key; const struct b_decl *d; };

#define MAX_PAIRS 4096
static struct pair pairs[MAX_PAIRS];                 /* scratch for one element at a time */
static int npairs;

static void add_pairs(const struct b_decl *list, uint64_t base)
{
    for (const struct b_decl *d = list; d && npairs < MAX_PAIRS; d = d->next) {
        /* importance outranks everything: author !important > UA !important is the CSS rule; we keep UA important out of it */
        uint64_t lvl = d->important ? 1ull << 56 : 0;
        pairs[npairs].key = lvl | base;
        pairs[npairs].d = d;
        npairs++;
    }
}

static void sort_pairs(void)
{
    for (int i = 1; i < npairs; i++) {
        struct pair t = pairs[i];
        int j = i - 1;
        while (j >= 0 && pairs[j].key > t.key) { pairs[j + 1] = pairs[j]; j--; }
        pairs[j + 1] = t;
    }
}

#define KEY(origin, spec, order) (((uint64_t)(origin) << 48) | ((uint64_t)(spec) << 20) | (uint64_t)((order) & 0xFFFFF))

static void rules_of(struct b_styles *st, const struct b_node *n, struct b_rule *head)
{
    for (struct b_rule *r = head; r; r = r->bucket_next)
        if (b_sel_match(&r->sel, n, st->hover)) add_pairs(r->decls, KEY(r->origin ? 2 : 0, r->sel.spec, r->order));
}

static uint32_t hash_ci(const char *s)
{
    uint32_t h = 5381;
    while (*s) h = h * 33 + (uint32_t)b_lower((unsigned char)*s++);
    return h;
}

/* Computed styles are shared: a page of 20000 <p> has a handful of distinct styles, not 20000 x 480 bytes. */
#define NIBUCK 1024
struct b_snode { struct b_snode *next; uint32_t h; struct b_style s; };
static const struct b_style *intern_style(struct b_styles *st, const struct b_style *t)
{
    uint32_t h = 2166136261u;
    const uint8_t *p = (const uint8_t *)t;
    for (size_t i = 0; i < sizeof *t; i++) { h ^= p[i]; h *= 16777619u; }
    if (!st->ibuck) {
        st->ibuck = b_alloc(&st->doc->arena, sizeof(struct b_snode *) * NIBUCK);
        if (!st->ibuck) return 0;
    }
    struct b_snode **head = &st->ibuck[h % NIBUCK];
    for (struct b_snode *q = *head; q; q = q->next) if (q->h == h && !memcmp(&q->s, t, sizeof *t)) return &q->s;
    struct b_snode *q = b_alloc(&st->doc->arena, sizeof *q);
    if (!q) return 0;
    q->h = h; q->s = *t;
    q->next = *head; *head = q;
    st->nintern++;
    return &q->s;
}

/* ---- generated content: ::before / ::after and counters --------------------------------------------------------------------------------------------- */
static void ctr_apply(struct b_styles *st, const char *spec, int reset)         /* "name [n] name [n]": reset sets, increment adds (a missing counter starts at 0) */
{
    const char *p = spec;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        const char *w = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        size_t l = (size_t)(p - w);
        if (!l) break;
        while (*p == ' ' || *p == '\t') p++;
        int neg = 0, got = 0, v = 0;
        const char *q = p;
        if (*q == '-' || *q == '+') { neg = *q == '-'; q++; }
        while (*q >= '0' && *q <= '9') { if (v < 100000) v = v * 10 + (*q - '0'); q++; got = 1; }
        if (got && (*q == 0 || *q == ' ' || *q == '\t')) { p = q; if (neg) v = -v; } else v = reset ? 0 : 1;
        if (l >= sizeof st->ctr[0].name) continue;
        int i = 0;
        while (i < st->nctr && (strlen(st->ctr[i].name) != l || memcmp(st->ctr[i].name, w, l))) i++;
        if (i == st->nctr) {
            if (st->nctr >= 16) continue;
            memcpy(st->ctr[i].name, w, l); st->ctr[i].name[l] = 0; st->ctr[i].v = 0; st->nctr++;
        }
        if (reset) st->ctr[i].v = v; else st->ctr[i].v += v;
    }
}

static size_t ctr_text(int v, const char *style, char *o)                       /* a counter value as text: decimal, decimal-leading-zero, lower/upper-alpha/latin */
{
    char t[16];
    size_t n = 0;
    if (!strcmp(style, "lower-alpha") || !strcmp(style, "lower-latin") || !strcmp(style, "upper-alpha") || !strcmp(style, "upper-latin")) {
        if (v >= 1) {
            char u[8];
            size_t k = 0;
            for (int x = v; x > 0 && k < sizeof u; x = (x - 1) / 26) u[k++] = (char)((x - 1) % 26);
            while (k) o[n++] = (char)((style[0] == 'u' ? 'A' : 'a') + u[--k]);
            return n;
        }
    }
    int neg = v < 0;
    unsigned u = neg ? (unsigned)-(long long)v : (unsigned)v;
    size_t k = 0;
    do { t[k++] = (char)('0' + u % 10); u /= 10; } while (u && k < sizeof t);
    if (neg) o[n++] = '-';
    if (!strcmp(style, "decimal-leading-zero") && k < 2 && !neg) o[n++] = '0';
    while (k) o[n++] = t[--k];
    return n;
}

static size_t content_resolve(const struct b_styles *st, const struct b_node *el, const char *enc, char *out, size_t cap)
{
    size_t n = 0;
    for (const char *p = enc; *p && n + 24 < cap; ) {
        if (*p == 1 || *p == 3) {
            int isctr = *p == 3;
            const char *nm = ++p;
            while (*p && *p != 2) p++;
            size_t nl = (size_t)(p - nm);
            if (*p) p++;
            const char *sty = p;
            if (isctr) { while (*p && *p != 4) p++; }
            size_t sl = (size_t)(p - sty);
            if (isctr && *p) p++;
            if (!isctr) {
                char nb[64];
                if (nl >= sizeof nb) continue;
                memcpy(nb, nm, nl); nb[nl] = 0;
                const char *av = b_attr(el, nb);
                if (av) { size_t l = strlen(av); if (l > cap - n - 1) l = cap - n - 1; memcpy(out + n, av, l); n += l; }
            } else {
                char sb[32];
                int v = 0;
                for (int i = 0; i < st->nctr; i++) if (strlen(st->ctr[i].name) == nl && !memcmp(st->ctr[i].name, nm, nl)) v = st->ctr[i].v;
                if (sl >= sizeof sb) sl = 0;
                memcpy(sb, sty, sl); sb[sl] = 0;
                n += ctr_text(v, sb, out + n);
            }
            continue;
        }
        out[n++] = *p++;
    }
    out[n] = 0;
    return n;
}

static void synth_unlink(struct b_node *par, struct b_node *c)
{
    if (c->prev) c->prev->next = c->next; else par->first = c->next;
    if (c->next) c->next->prev = c->prev; else par->last = c->prev;
    c->prev = c->next = 0; c->parent = 0; c->style = 0; c->box = 0;
}

/* make sure `el` has a ::before / ::after child exactly when some rule for it matches (computing it decides whether it has content) */
__attribute__((noinline)) static void pseudo_update(struct b_styles *st, struct b_node *el)
{
    struct b_sheet *sh = &st->sheet;
    for (int which = 1; which <= 2; which++) {
        struct b_node *sn = 0;
        for (struct b_node *k = el->first; k && !sn; k = k->next) if (k->synth == which) sn = k;
        int any = 0;
        for (struct b_rule *r = sh->pseudo; r && !any; r = r->bucket_next)
            if (r->sel.c[r->sel.n - 1].pel == which && b_sel_match_pseudo(&r->sel, el, st->hover)) any = 1;
        if (!any) { if (sn) synth_unlink(el, sn); continue; }
        if (!sn) {
            if (st->nsynth >= 30000) continue;
            sn = b_alloc(&st->doc->arena, sizeof *sn);
            if (!sn) continue;
            sn->type = B_NODE_ELEMENT; sn->name = which == 1 ? "::before" : "::after"; sn->synth = (uint8_t)which; sn->id = 0xFFFFFFFFu;
            st->nsynth++;
        } else if (which == 1 ? el->first == sn : el->last == sn) continue;
        else synth_unlink(el, sn);
        sn->parent = el;
        if (which == 1) { sn->next = el->first; sn->prev = 0; if (el->first) el->first->prev = sn; else el->last = sn; el->first = sn; }
        else { sn->prev = el->last; sn->next = 0; if (el->last) el->last->next = sn; else el->first = sn; el->last = sn; }
    }
}

/* the box's text: replace its only child */
static void synth_text(struct b_styles *st, struct b_node *sn, const char *text, size_t len)
{
    struct b_node *t = sn->first;
    if (!len) { if (t) { sn->first = sn->last = 0; } return; }
    if (!t) {
        t = b_alloc(&st->doc->arena, sizeof *t);
        if (!t) return;
        t->type = B_NODE_TEXT; t->name = "#text"; t->id = 0xFFFFFFFFu; t->synth = sn->synth; t->parent = sn;
        sn->first = sn->last = t;
    }
    t->text = b_strndup(&st->doc->arena, text, len);
    t->len = t->text ? (uint32_t)len : 0;
}

/* the text of a generated box: the last content declaration among the cascade's pairs; 0 when it has none (normal / none) */
__attribute__((noinline)) static int synth_content(struct b_styles *st, struct b_node *n)       /* out of compute(): its frame must stay small, the walk recurses */
{
    const char *enc = 0;
    int have = 0;
    for (int i = npairs - 1; i >= 0 && !have; i--) if (pairs[i].d->prop == P_CONTENT && pairs[i].d->v.kind == V_STR) { have = 1; enc = pairs[i].d->v.str; }
    if (!have || !enc) return 0;
    char txt[600];
    size_t tl = content_resolve(st, n->parent, enc, txt, sizeof txt);
    synth_text(st, n, txt, tl);
    return 1;
}

static void compute(struct b_styles *st, struct b_node *n, const struct b_style *par, struct b_style *defaults)
{
    struct b_sheet *sh = &st->sheet;
    struct b_style *s = st->tmp;
    style_defaults(s);
    if (par) inherit_from(s, par);
    npairs = 0;
    n->style = 0;
    if (n->synth) {                                             /* a generated box: only the ::before / ::after rules of its element apply */
        for (struct b_rule *r = sh->pseudo; r; r = r->bucket_next)
            if (r->sel.c[r->sel.n - 1].pel == n->synth && b_sel_match_pseudo(&r->sel, n->parent, st->hover)) add_pairs(r->decls, KEY(r->origin ? 2 : 0, r->sel.spec, r->order));
    }
    /* candidate rules */
    const char *id = n->synth ? 0 : b_attr(n, "id");
    if (id && sh->by_id) rules_of(st, n, sh->by_id[hash_ci(id) % sh->nbuckets]);
    const char *cl = n->synth ? 0 : b_attr(n, "class");
    if (cl && sh->by_class) {
        const char *p = cl;
        while (*p) {
            while (*p && b_isspace((unsigned char)*p)) p++;
            const char *w = p;
            while (*p && !b_isspace((unsigned char)*p)) p++;
            if (p > w) {
                char tmp[64];
                size_t l = (size_t)(p - w);
                if (l < sizeof tmp) { memcpy(tmp, w, l); tmp[l] = 0; rules_of(st, n, sh->by_class[hash_ci(tmp) % sh->nbuckets]); }
            }
        }
    }
    if (!n->synth && sh->by_tag) rules_of(st, n, sh->by_tag[hash_ci(n->name) % sh->nbuckets]);
    if (!n->synth) rules_of(st, n, sh->universal);
    /* presentational hints sit between UA and author rules */
    struct b_decl *hints = n->synth ? 0 : presentational(&st->doc->arena, n);
    if (n->tag == B_T_td || n->tag == B_T_th) table_cell_hints(&st->doc->arena, n, &hints);
    add_pairs(hints, KEY(1, 0, 0));
    const char *sa = n->synth ? 0 : b_attr(n, "style");
    if (sa) add_pairs(b_css_parse_decls_base(&st->doc->arena, sa, strlen(sa), st->doc_base), KEY(3, 0, 0));
    sort_pairs();
    s->cust = par ? par->cust : 0;                                      /* custom properties inherit; this element's own come first */
    for (int i = 0; i < npairs; i++) {
        if (pairs[i].d->prop != P_CUSTOM) continue;
        const struct b_cust *cu = (const struct b_cust *)pairs[i].d->v.str, *old = 0;
        for (const struct b_cust *q = s->cust; q && !old; q = q->next) if (!strcmp(q->name, cu->name)) old = q;
        if (old && !strcmp(old->val, cu->val)) continue;
        struct b_cust *nn = b_alloc(&st->doc->arena, sizeof *nn);
        if (!nn) break;
        nn->name = cu->name; nn->val = cu->val; nn->next = s->cust;
        s->cust = nn;
    }
    /* pass 1: font-size (so em units resolve against the final size) */
    struct vctx c = { st, s->font_px };
    for (int i = 0; i < npairs; i++) if (pairs[i].d->prop == P_FONT_SIZE) apply_decl(s, par, pairs[i].d, &c, defaults);
    c.em = s->font_px;
    int has_color = 0;
    for (int i = 0; i < npairs; i++) if (pairs[i].d->prop == P_COLOR) { apply_decl(s, par, pairs[i].d, &c, defaults); has_color = 1; }
    (void)has_color;
    for (int i = 0; i < npairs; i++) {
        int p = pairs[i].d->prop;
        if (p != P_FONT_SIZE && p != P_COLOR) apply_decl(s, par, pairs[i].d, &c, defaults);
    }
    /* resolve computed values */
    for (int i = 0; i < 4; i++) {
        if (s->border_style[i] == K_none || s->border_style[i] == K_hidden) s->border_w[i] = 0;
        if (s->border_color[i] == COLOR_CURRENT) s->border_color[i] = s->color;
        else if ((s->border_color[i] >> 24) == 0) s->border_color[i] = s->border_color[i];
    }
    if (s->display == K_inline && (s->float_ == K_left || s->float_ == K_right)) s->display = K_block;
    if (s->float_ != K_none && (s->display == K_inline_block || s->display == K_inline)) s->display = K_block;
    if (s->position == K_absolute || s->position == K_fixed) { if (s->display == K_inline) s->display = K_block; }
    if (s->ctr_reset) ctr_apply(st, s->ctr_reset, 1);
    if (s->ctr_inc) ctr_apply(st, s->ctr_inc, 0);
    if (n->synth && !synth_content(st, n)) return;              /* none / normal: style stays NULL and the caller removes the box */
    const struct b_style *shared = intern_style(st, s);          /* s is the scratch copy: the children get the shared one */
    if (!shared) return;
    n->style = (void *)shared;                                 /* shared styles are read-only after this */
    if (!n->synth && sh->pseudo) pseudo_update(st, n);
    for (struct b_node *ch = n->first, *nx; ch; ch = nx) {
        nx = ch->next;
        if (ch->type != B_NODE_ELEMENT) continue;
        compute(st, ch, shared, defaults);
        if (ch->synth && !ch->style) synth_unlink(n, ch);
    }
}

/* ---- document ---------------------------------------------------------------------------------------------- */
static int link_is_stylesheet(const struct b_node *n)
{
    const char *rel = b_attr(n, "rel");
    if (!n->tag || n->tag != B_T_link || !rel) return 0;
    char buf[64];
    size_t k = 0;
    for (; rel[k] && k + 1 < sizeof buf; k++) buf[k] = (char)b_lower((unsigned char)rel[k]);
    buf[k] = 0;
    if (!strstr(buf, "stylesheet") || strstr(buf, "alternate")) return 0;
    const char *media = b_attr(n, "media");
    if (media && (b_streq_ci(media, "print") || b_streq_ci(media, "speech"))) return 0;
    return b_attr(n, "href") != 0;
}

static void walk_sheets(struct b_styles *st, struct b_node *n, const char *const *ext, const size_t *ext_len, int next, int *ei)
{
    for (struct b_node *c = n->first; c; c = c->next) {
        if (c->type != B_NODE_ELEMENT) continue;
        if (c->tag == B_T_style) {
            const char *media = b_attr(c, "media");
            if (media && (b_streq_ci(media, "print") || b_streq_ci(media, "speech"))) continue;
            st->sheet.base = st->doc_base;
            for (struct b_node *t = c->first; t; t = t->next) if (t->type == B_NODE_TEXT) b_css_parse(&st->sheet, t->text, t->len, 1);
        } else if (link_is_stylesheet(c)) {
            int i = (*ei)++;
            st->sheet.base = st->sheet_base && st->sheet_base[i] && st->sheet_base[i][0] ? st->sheet_base[i] : st->doc_base;
            if (i < next && ext && ext[i]) b_css_parse(&st->sheet, ext[i], ext_len ? ext_len[i] : strlen(ext[i]), 1);
        } else if (c->tag == B_T_head || c->tag == B_T_html || c->tag == B_T_body) walk_sheets(st, c, ext, ext_len, next, ei);
        else if (c->first && c->tag != B_T_script) walk_sheets(st, c, ext, ext_len, next, ei);
    }
}

int b_style_links(const struct b_doc *d, const char **hrefs, int max)
{
    int n = 0;
    const struct b_node *c = d->root;
    while (c) {                                                         /* iterative document-order walk */
        if (c->type == B_NODE_ELEMENT && link_is_stylesheet(c)) { if (n < max) hrefs[n] = b_attr(c, "href"); n++; }
        if (c->first) { c = c->first; continue; }
        while (c && !c->next) c = c->parent;
        if (!c) break;
        c = c->next;
    }
    return n < max ? n : max;
}

static struct b_style defaults_style;

int b_style_document(struct b_styles *st, struct b_doc *d, int viewport_w, int viewport_h, const char *const *ext_css, const size_t *ext_len, int next)
{
    return b_style_document_base(st, d, viewport_w, viewport_h, ext_css, ext_len, next, 0, 0);
}

int b_style_document_base(struct b_styles *st, struct b_doc *d, int viewport_w, int viewport_h, const char *const *ext_css, const size_t *ext_len, int next,
                          const char *doc_base, const char *const *sheet_base)
{
    memset(st, 0, sizeof *st);
    st->doc_base = doc_base; st->sheet_base = sheet_base;
    st->doc = d;
    st->viewport_w = viewport_w;
    st->viewport_h = viewport_h;
    st->tmp = b_alloc(&d->arena, sizeof *st->tmp);
    if (!st->tmp) return -1;
    b_sheet_init(&st->sheet, &d->arena, viewport_w);
    st->sheet.viewport_h = viewport_h;
    st->sheet.base = 0;
    b_css_parse(&st->sheet, ua_css, sizeof ua_css - 1, 0);
    int ei = 0;
    walk_sheets(st, d->root, ext_css, ext_len, next, &ei);
    b_sheet_index(&st->sheet);
    style_defaults(&defaults_style);
    if (d->html) compute(st, d->html, 0, &defaults_style);
    return d->arena.oom ? -1 : 0;
}

int b_style_needs_restyle(const struct b_styles *st, int new_w, int new_h)
{
    for (int i = 0; i < st->sheet.nbp; i++)
        if ((st->viewport_w >= st->sheet.bp[i]) != (new_w >= st->sheet.bp[i])) return 1;
    for (int i = 0; i < st->sheet.nbph; i++)
        if ((st->viewport_h >= st->sheet.bph[i]) != (new_h >= st->sheet.bph[i])) return 1;
    return 0;
}

void b_style_recompute(struct b_styles *st)
{
    st->nctr = 0;
    if (st->doc->html) compute(st, st->doc->html, 0, &defaults_style);
}
