/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "css.h"
#include "url.h"
#include <string.h>

/* ---- keyword table ----------------------------------------------------------------------------------------- */
#define B_S1(n) #n,
#define B_S2(n, s) s,
#define B_SPICK(_1, _2, NAME, ...) NAME
#define X(...) B_SPICK(__VA_ARGS__, B_S2, B_S1)(__VA_ARGS__)
static const char *const kw_names[K_COUNT] = { "", B_KEYWORDS(X) };
#undef X

static int kw_lookup(const char *s, size_t n)
{
    for (int i = 1; i < K_COUNT; i++)
        if (strlen(kw_names[i]) == n && b_strneq_ci(kw_names[i], s, n)) return i;
    return 0;
}

/* ---- colours ----------------------------------------------------------------------------------------------- */
/* CSS named colours: web-content values, not GUI chrome, exempt from the theme.h colour rule. */
static const struct { const char *n; uint32_t c; } named[] = {
    { "black", 0x000000 }, { "silver", 0xC0C0C0 }, { "gray", 0x808080 }, { "grey", 0x808080 }, { "white", 0xFFFFFF }, { "maroon", 0x800000 },
    { "red", 0xFF0000 }, { "purple", 0x800080 }, { "fuchsia", 0xFF00FF }, { "magenta", 0xFF00FF }, { "green", 0x008000 }, { "lime", 0x00FF00 },
    { "olive", 0x808000 }, { "yellow", 0xFFFF00 }, { "navy", 0x000080 }, { "blue", 0x0000FF }, { "teal", 0x008080 }, { "aqua", 0x00FFFF },
    { "cyan", 0x00FFFF }, { "orange", 0xFFA500 }, { "aliceblue", 0xF0F8FF }, { "antiquewhite", 0xFAEBD7 }, { "aquamarine", 0x7FFFD4 },
    { "azure", 0xF0FFFF }, { "beige", 0xF5F5DC }, { "bisque", 0xFFE4C4 }, { "blanchedalmond", 0xFFEBCD }, { "blueviolet", 0x8A2BE2 },
    { "brown", 0xA52A2A }, { "burlywood", 0xDEB887 }, { "cadetblue", 0x5F9EA0 }, { "chartreuse", 0x7FFF00 }, { "chocolate", 0xD2691E },
    { "coral", 0xFF7F50 }, { "cornflowerblue", 0x6495ED }, { "cornsilk", 0xFFF8DC }, { "crimson", 0xDC143C }, { "darkblue", 0x00008B },
    { "darkcyan", 0x008B8B }, { "darkgoldenrod", 0xB8860B }, { "darkgray", 0xA9A9A9 }, { "darkgrey", 0xA9A9A9 }, { "darkgreen", 0x006400 },
    { "darkkhaki", 0xBDB76B }, { "darkmagenta", 0x8B008B }, { "darkolivegreen", 0x556B2F }, { "darkorange", 0xFF8C00 }, { "darkorchid", 0x9932CC },
    { "darkred", 0x8B0000 }, { "darksalmon", 0xE9967A }, { "darkseagreen", 0x8FBC8F }, { "darkslateblue", 0x483D8B }, { "darkslategray", 0x2F4F4F },
    { "darkslategrey", 0x2F4F4F }, { "darkturquoise", 0x00CED1 }, { "darkviolet", 0x9400D3 }, { "deeppink", 0xFF1493 }, { "deepskyblue", 0x00BFFF },
    { "dimgray", 0x696969 }, { "dimgrey", 0x696969 }, { "dodgerblue", 0x1E90FF }, { "firebrick", 0xB22222 }, { "floralwhite", 0xFFFAF0 },
    { "forestgreen", 0x228B22 }, { "gainsboro", 0xDCDCDC }, { "ghostwhite", 0xF8F8FF }, { "gold", 0xFFD700 }, { "goldenrod", 0xDAA520 },
    { "greenyellow", 0xADFF2F }, { "honeydew", 0xF0FFF0 }, { "hotpink", 0xFF69B4 }, { "indianred", 0xCD5C5C }, { "indigo", 0x4B0082 },
    { "ivory", 0xFFFFF0 }, { "khaki", 0xF0E68C }, { "lavender", 0xE6E6FA }, { "lavenderblush", 0xFFF0F5 }, { "lawngreen", 0x7CFC00 },
    { "lemonchiffon", 0xFFFACD }, { "lightblue", 0xADD8E6 }, { "lightcoral", 0xF08080 }, { "lightcyan", 0xE0FFFF }, { "lightgoldenrodyellow", 0xFAFAD2 },
    { "lightgray", 0xD3D3D3 }, { "lightgrey", 0xD3D3D3 }, { "lightgreen", 0x90EE90 }, { "lightpink", 0xFFB6C1 }, { "lightsalmon", 0xFFA07A },
    { "lightseagreen", 0x20B2AA }, { "lightskyblue", 0x87CEFA }, { "lightslategray", 0x778899 }, { "lightslategrey", 0x778899 },
    { "lightsteelblue", 0xB0C4DE }, { "lightyellow", 0xFFFFE0 }, { "limegreen", 0x32CD32 }, { "linen", 0xFAF0E6 }, { "mediumaquamarine", 0x66CDAA },
    { "mediumblue", 0x0000CD }, { "mediumorchid", 0xBA55D3 }, { "mediumpurple", 0x9370DB }, { "mediumseagreen", 0x3CB371 },
    { "mediumslateblue", 0x7B68EE }, { "mediumspringgreen", 0x00FA9A }, { "mediumturquoise", 0x48D1CC }, { "mediumvioletred", 0xC71585 },
    { "midnightblue", 0x191970 }, { "mintcream", 0xF5FFFA }, { "mistyrose", 0xFFE4E1 }, { "moccasin", 0xFFE4B5 }, { "navajowhite", 0xFFDEAD },
    { "oldlace", 0xFDF5E6 }, { "olivedrab", 0x6B8E23 }, { "orangered", 0xFF4500 }, { "orchid", 0xDA70D6 }, { "palegoldenrod", 0xEEE8AA },
    { "palegreen", 0x98FB98 }, { "paleturquoise", 0xAFEEEE }, { "palevioletred", 0xDB7093 }, { "papayawhip", 0xFFEFD5 }, { "peachpuff", 0xFFDAB9 },
    { "peru", 0xCD853F }, { "pink", 0xFFC0CB }, { "plum", 0xDDA0DD }, { "powderblue", 0xB0E0E6 }, { "rosybrown", 0xBC8F8F }, { "royalblue", 0x4169E1 },
    { "saddlebrown", 0x8B4513 }, { "salmon", 0xFA8072 }, { "sandybrown", 0xF4A460 }, { "seagreen", 0x2E8B57 }, { "seashell", 0xFFF5EE },
    { "sienna", 0xA0522D }, { "skyblue", 0x87CEEB }, { "slateblue", 0x6A5ACD }, { "slategray", 0x708090 }, { "slategrey", 0x708090 },
    { "snow", 0xFFFAFA }, { "springgreen", 0x00FF7F }, { "steelblue", 0x4682B4 }, { "tan", 0xD2B48C }, { "thistle", 0xD8BFD8 }, { "tomato", 0xFF6347 },
    { "turquoise", 0x40E0D0 }, { "violet", 0xEE82EE }, { "wheat", 0xF5DEB3 }, { "whitesmoke", 0xF5F5F5 }, { "yellowgreen", 0x9ACD32 },
    { "rebeccapurple", 0x663399 },
};

static int hexv(int c) { return b_isdigit(c) ? c - '0' : (b_lower(c) >= 'a' && b_lower(c) <= 'f') ? b_lower(c) - 'a' + 10 : -1; }

static uint32_t argb(int a, int r, int g, int b)
{
    if (a < 0) a = 0; if (a > 255) a = 255;
    if (r < 0) r = 0; if (r > 255) r = 255;
    if (g < 0) g = 0; if (g > 255) g = 255;
    if (b < 0) b = 0; if (b > 255) b = 255;
    return (uint32_t)a << 24 | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

/* number with optional fraction -> x1000 */
static int num_x1000(const char **pp, const char *end, long long *out, int *had_pct)
{
    const char *p = *pp;
    int neg = 0;
    if (p < end && (*p == '+' || *p == '-')) { neg = *p == '-'; p++; }
    long long v = 0, frac = 0, scale = 1;
    int digits = 0;
    while (p < end && b_isdigit(*p)) { if (v < 200000) v = v * 10 + (*p - '0');          /* x1000 must fit a 32-bit long (Windows) */ p++; digits++; }
    if (p < end && *p == '.') {
        p++;
        while (p < end && b_isdigit(*p)) { if (scale < 1000) { frac = frac * 10 + (*p - '0'); scale *= 10; } p++; digits++; }
    }
    if (!digits) return 0;
    frac = frac * (1000 / scale);
    *out = (v * 1000 + frac) * (neg ? -1 : 1);
    if (had_pct) *had_pct = p < end && *p == '%';
    *pp = p;
    return 1;
}

static int color_arg(const char **pp, const char *end, int pct_max, long long *out)
{
    const char *p = *pp;
    while (p < end && (b_isspace(*p) || *p == ',' || *p == '/')) p++;
    int pct = 0;
    long long v;
    if (!num_x1000(&p, end, &v, &pct)) return 0;
    if (pct) { p++; v = (long long)((long long)v * pct_max / 100); }
    *pp = p;
    *out = v;
    return 1;
}

static int hsl_to_rgb(long long h1000, long long s1000, long long l1000, int *r, int *g, int *b)
{
    long long h = h1000 / 1000 % 360;
    if (h < 0) h += 360;
    long long s = s1000 > 100000 ? 100000 : s1000 < 0 ? 0 : s1000, l = l1000 > 100000 ? 100000 : l1000 < 0 ? 0 : l1000;     /* x1000 percent */
    long long c = (long long)((long long)(100000 - (2 * l > 100000 ? 2 * l - 100000 : 100000 - 2 * l)) * s / 100000);                                 /* chroma x1000/100 */
    long long hp = h * 1000 / 60, hm = hp % 2000;
    long long x = c * (1000 - (hm > 1000 ? hm - 1000 : 1000 - hm)) / 1000;
    long long r1 = 0, g1 = 0, b1 = 0;
    switch ((int)(hp / 1000)) {
    case 0: r1 = c; g1 = x; break;
    case 1: r1 = x; g1 = c; break;
    case 2: g1 = c; b1 = x; break;
    case 3: g1 = x; b1 = c; break;
    case 4: r1 = x; b1 = c; break;
    default: r1 = c; b1 = x; break;
    }
    long long m = l - c / 2;
    *r = (int)((r1 + m) * 255 / 100000);
    *g = (int)((g1 + m) * 255 / 100000);
    *b = (int)((b1 + m) * 255 / 100000);
    return 1;
}

int b_parse_color(const char *s, size_t n, uint32_t *out)
{
    while (n && b_isspace((unsigned char)*s)) { s++; n--; }
    while (n && b_isspace((unsigned char)s[n - 1])) n--;
    if (!n) return 0;
    if (s[0] == '#') {
        int d[8], k = 0;
        for (size_t i = 1; i < n && k < 8; i++) { d[k] = hexv((unsigned char)s[i]); if (d[k] < 0) return 0; k++; }
        if (k == 3 || k == 4) {
            *out = argb(k == 4 ? d[3] * 17 : 255, d[0] * 17, d[1] * 17, d[2] * 17);
            return 1;
        }
        if (k == 6 || k == 8) {
            *out = argb(k == 8 ? d[6] * 16 + d[7] : 255, d[0] * 16 + d[1], d[2] * 16 + d[3], d[4] * 16 + d[5]);
            return 1;
        }
        return 0;
    }
    if (n == 11 && b_strneq_ci(s, "transparent", 11)) { *out = 0; return 1; }
    if ((n > 4 && b_strneq_ci(s, "rgb(", 4)) || (n > 5 && b_strneq_ci(s, "rgba(", 5))) {
        const char *p = s + (b_lower((unsigned char)s[3]) == 'a' ? 5 : 4), *e = s + n;
        long long r, g, b, a = 1000;
        if (!color_arg(&p, e, 255, &r) || !color_arg(&p, e, 255, &g) || !color_arg(&p, e, 255, &b)) return 0;
        if (color_arg(&p, e, 1, &a)) { /* alpha: 0..1 or percent */ }
        *out = argb((int)(a * 255 / 1000), (int)(r / 1000), (int)(g / 1000), (int)(b / 1000));
        return 1;
    }
    if ((n > 4 && b_strneq_ci(s, "hsl(", 4)) || (n > 5 && b_strneq_ci(s, "hsla(", 5))) {
        const char *p = s + (b_lower((unsigned char)s[3]) == 'a' ? 5 : 4), *e = s + n;
        long long h, sa, l, a = 1000;
        if (!color_arg(&p, e, 100, &h)) return 0;
        if (p + 3 <= e && b_strneq_ci(p, "deg", 3)) p += 3;
        if (!color_arg(&p, e, 100, &sa) || !color_arg(&p, e, 100, &l)) return 0;
        if (color_arg(&p, e, 1, &a)) { }
        int r, g, b;
        hsl_to_rgb(h, sa, l, &r, &g, &b);                                     /* s and l are percentages x1000 */
        *out = argb((int)(a * 255 / 1000), r, g, b);
        return 1;
    }
    for (size_t i = 0; i < sizeof named / sizeof named[0]; i++)
        if (strlen(named[i].n) == n && b_strneq_ci(named[i].n, s, n)) { *out = 0xFF000000u | named[i].c; return 1; }
    return 0;
}

/* ---- property table ---------------------------------------------------------------------------------------- */
enum { SH_MARGIN = 200, SH_PADDING, SH_BORDER, SH_BORDER_TOP, SH_BORDER_RIGHT, SH_BORDER_BOTTOM, SH_BORDER_LEFT, SH_BORDER_WIDTH,
       SH_BORDER_STYLE, SH_BORDER_COLOR, SH_BACKGROUND, SH_FONT, SH_LIST_STYLE, SH_FLEX, SH_FLEX_FLOW, SH_GAP, SH_OVERFLOW,
       SH_TEXT_DECORATION, SH_PLACE_ITEMS, SH_PLACE_SELF, SH_BORDER_RADIUS_IGNORED };

static const struct { const char *n; uint8_t p; } props[] = {
    { "display", P_DISPLAY }, { "position", P_POSITION }, { "float", P_FLOAT }, { "clear", P_CLEAR }, { "visibility", P_VISIBILITY },
    { "overflow-x", P_OVERFLOW_X }, { "overflow-y", P_OVERFLOW_Y }, { "overflow", SH_OVERFLOW },
    { "margin-top", P_MARGIN_TOP }, { "margin-right", P_MARGIN_RIGHT }, { "margin-bottom", P_MARGIN_BOTTOM }, { "margin-left", P_MARGIN_LEFT },
    { "padding-top", P_PADDING_TOP }, { "padding-right", P_PADDING_RIGHT }, { "padding-bottom", P_PADDING_BOTTOM }, { "padding-left", P_PADDING_LEFT },
    { "border-top-width", P_BORDER_TOP_WIDTH }, { "border-right-width", P_BORDER_RIGHT_WIDTH }, { "border-bottom-width", P_BORDER_BOTTOM_WIDTH },
    { "border-left-width", P_BORDER_LEFT_WIDTH }, { "border-top-style", P_BORDER_TOP_STYLE }, { "border-right-style", P_BORDER_RIGHT_STYLE },
    { "border-bottom-style", P_BORDER_BOTTOM_STYLE }, { "border-left-style", P_BORDER_LEFT_STYLE }, { "border-top-color", P_BORDER_TOP_COLOR },
    { "border-right-color", P_BORDER_RIGHT_COLOR }, { "border-bottom-color", P_BORDER_BOTTOM_COLOR }, { "border-left-color", P_BORDER_LEFT_COLOR },
    { "width", P_WIDTH }, { "height", P_HEIGHT }, { "min-width", P_MIN_WIDTH }, { "max-width", P_MAX_WIDTH }, { "min-height", P_MIN_HEIGHT },
    { "max-height", P_MAX_HEIGHT }, { "box-sizing", P_BOX_SIZING }, { "color", P_COLOR }, { "background-color", P_BACKGROUND_COLOR },
    { "background-image", P_BACKGROUND_IMAGE }, { "background-repeat", P_BG_REPEAT }, { "background-size", P_BG_SIZE }, { "background-position", P_BG_POS }, { "aspect-ratio", P_ASPECT_RATIO }, { "font-size", P_FONT_SIZE }, { "font-weight", P_FONT_WEIGHT }, { "font-style", P_FONT_STYLE },
    { "font-family", P_FONT_FAMILY }, { "line-height", P_LINE_HEIGHT }, { "text-align", P_TEXT_ALIGN }, { "text-decoration-line", P_TEXT_DECORATION },
    { "text-transform", P_TEXT_TRANSFORM }, { "text-indent", P_TEXT_INDENT }, { "white-space", P_WHITE_SPACE }, { "vertical-align", P_VERTICAL_ALIGN },
    { "letter-spacing", P_LETTER_SPACING }, { "list-style-type", P_LIST_STYLE_TYPE }, { "list-style-position", P_LIST_STYLE_POSITION },
    { "flex-direction", P_FLEX_DIRECTION }, { "flex-wrap", P_FLEX_WRAP }, { "justify-content", P_JUSTIFY_CONTENT }, { "align-items", P_ALIGN_ITEMS },
    { "align-self", P_ALIGN_SELF }, { "flex-grow", P_FLEX_GROW }, { "flex-shrink", P_FLEX_SHRINK }, { "flex-basis", P_FLEX_BASIS },
    { "row-gap", P_ROW_GAP }, { "column-gap", P_COLUMN_GAP }, { "grid-row-gap", P_ROW_GAP }, { "grid-column-gap", P_COLUMN_GAP }, { "order", P_ORDER }, { "grid-template-columns", P_GRID_COLS }, { "grid-column", P_GRID_COLUMN }, { "grid-row", P_GRID_ROW },
    { "grid-template-rows", P_GRID_ROWS }, { "grid-template-areas", P_GRID_AREAS }, { "grid-auto-rows", P_GRID_AUTO_ROWS }, { "grid-auto-columns", P_GRID_AUTO_COLS }, { "border-radius", P_BORDER_RADIUS }, { "box-shadow", P_BOX_SHADOW }, { "content", P_CONTENT }, { "counter-reset", P_COUNTER_RESET }, { "counter-increment", P_COUNTER_INC }, { "border-top-left-radius", P_RADIUS_TL }, { "border-top-right-radius", P_RADIUS_TR }, { "border-bottom-right-radius", P_RADIUS_BR }, { "border-bottom-left-radius", P_RADIUS_BL }, { "grid-auto-flow", P_GRID_FLOW }, { "grid-template", P_GRID_TEMPLATE }, { "grid", P_GRID }, { "grid-area", P_GRID_AREA },
    { "grid-column-start", P_GRID_COL_START }, { "grid-column-end", P_GRID_COL_END }, { "grid-row-start", P_GRID_ROW_START }, { "grid-row-end", P_GRID_ROW_END },
    { "justify-items", P_JUSTIFY_ITEMS }, { "justify-self", P_JUSTIFY_SELF },
    { "border-collapse", P_BORDER_COLLAPSE }, { "border-spacing", P_BORDER_SPACING }, { "table-layout", P_TABLE_LAYOUT },
    { "caption-side", P_CAPTION_SIDE }, { "cursor", P_CURSOR }, { "opacity", P_OPACITY }, { "transform", P_TRANSFORM }, { "top", P_TOP }, { "right", P_RIGHT },
    { "bottom", P_BOTTOM }, { "left", P_LEFT }, { "z-index", P_Z_INDEX }, { "text-overflow", P_TEXT_OVERFLOW }, { "direction", P_DIRECTION },
    { "margin", SH_MARGIN }, { "padding", SH_PADDING }, { "border", SH_BORDER }, { "border-top", SH_BORDER_TOP }, { "border-right", SH_BORDER_RIGHT },
    { "border-bottom", SH_BORDER_BOTTOM }, { "border-left", SH_BORDER_LEFT }, { "border-width", SH_BORDER_WIDTH }, { "border-style", SH_BORDER_STYLE },
    { "border-color", SH_BORDER_COLOR }, { "background", SH_BACKGROUND }, { "font", SH_FONT }, { "list-style", SH_LIST_STYLE }, { "flex", SH_FLEX },
    { "flex-flow", SH_FLEX_FLOW }, { "gap", SH_GAP }, { "grid-gap", SH_GAP }, { "place-items", SH_PLACE_ITEMS }, { "place-self", SH_PLACE_SELF }, { "text-decoration", SH_TEXT_DECORATION },
};

static int prop_lookup(const char *s, size_t n)
{
    for (size_t i = 0; i < sizeof props / sizeof props[0]; i++)
        if (strlen(props[i].n) == n && b_strneq_ci(props[i].n, s, n)) return props[i].p;
    return 0;
}

/* ---- value tokens ------------------------------------------------------------------------------------------ */
enum { T_END, T_IDENT, T_NUM, T_HASH, T_STR, T_FUNC, T_COMMA, T_SLASH, T_OTHER };
struct tok { int kind; const char *s; size_t n; long long num; uint8_t unit; int has_unit; const char *arg; size_t argn; };

enum { U_NONE, U_PX, U_EM, U_REM, U_PCT, U_PT, U_VW, U_VH, U_EX, U_CM, U_MM, U_IN, U_PC, U_Q, U_OTHER };

static void tok_next(const char **pp, const char *end, struct tok *t)
{
    const char *p = *pp;
    while (p < end && b_isspace((unsigned char)*p)) p++;
    memset(t, 0, sizeof *t);
    if (p >= end) { t->kind = T_END; *pp = p; return; }
    t->s = p;
    char c = *p;
    if (c == ',') { t->kind = T_COMMA; p++; }
    else if (c == '/') { t->kind = T_SLASH; p++; }
    else if (c == '"' || c == '\'') {
        p++;
        t->s = p;
        while (p < end && *p != c) { if (*p == '\\' && p + 1 < end) p++; p++; }
        t->n = (size_t)(p - t->s);
        if (p < end) p++;
        t->kind = T_STR;
    } else if (c == '#') {
        p++;
        t->s = p;
        while (p < end && (b_isalnum((unsigned char)*p) || *p == '-' || *p == '_')) p++;
        t->n = (size_t)(p - t->s);
        t->kind = T_HASH;
    } else if (b_isdigit((unsigned char)c) || ((c == '.' || c == '-' || c == '+') && p + 1 < end && (b_isdigit((unsigned char)p[1]) || (p[1] == '.' && p + 2 < end && b_isdigit((unsigned char)p[2]))))) {
        const char *q = p;
        long long v;
        if (!num_x1000(&q, end, &v, 0)) { t->kind = T_OTHER; p++; }
        else {
            t->kind = T_NUM; t->num = v;
            const char *u = q;
            while (q < end && (b_isalpha((unsigned char)*q) || *q == '%')) q++;
            size_t ul = (size_t)(q - u);
            t->has_unit = ul > 0;
            if (!ul) t->unit = U_NONE;
            else if (ul == 1 && *u == '%') t->unit = U_PCT;
            else if (ul == 2 && b_strneq_ci(u, "px", 2)) t->unit = U_PX;
            else if (ul == 2 && b_strneq_ci(u, "em", 2)) t->unit = U_EM;
            else if (ul == 3 && b_strneq_ci(u, "rem", 3)) t->unit = U_REM;
            else if (ul == 2 && b_strneq_ci(u, "pt", 2)) t->unit = U_PT;
            else if (ul == 2 && b_strneq_ci(u, "vw", 2)) t->unit = U_VW;
            else if (ul == 2 && b_strneq_ci(u, "vh", 2)) t->unit = U_VH;
            else if (ul == 2 && b_strneq_ci(u, "ex", 2)) t->unit = U_EX;
            else if (ul == 2 && b_strneq_ci(u, "cm", 2)) t->unit = U_CM;
            else if (ul == 2 && b_strneq_ci(u, "mm", 2)) t->unit = U_MM;
            else if (ul == 2 && b_strneq_ci(u, "in", 2)) t->unit = U_IN;
            else if (ul == 2 && b_strneq_ci(u, "pc", 2)) t->unit = U_PC;
            else t->unit = U_OTHER;
            t->s = p; t->n = (size_t)(q - p);
            p = q;
        }
    } else if (b_isalpha((unsigned char)c) || c == '-' || c == '_' || (unsigned char)c >= 0x80) {
        while (p < end && (b_isalnum((unsigned char)*p) || *p == '-' || *p == '_' || (unsigned char)*p >= 0x80)) p++;
        t->n = (size_t)(p - t->s);
        t->kind = T_IDENT;
        if (p < end && *p == '(') {                                           /* function: grab the balanced argument text */
            int depth = 0;
            const char *a = p + 1;
            const char *q = p;
            while (q < end) {
                if (*q == '(') depth++;
                else if (*q == ')') { depth--; if (depth == 0) break; }
                else if (*q == '"' || *q == '\'') { char qc = *q++; while (q < end && *q != qc) q++; }
                q++;
            }
            if (q > end) q = end;                                              /* a string cut off by the end skipped one byte too many */
            t->kind = T_FUNC;
            t->arg = a;
            t->argn = (size_t)(q - a);
            p = q < end ? q + 1 : end;
        }
    } else { t->kind = T_OTHER; p++; t->n = 1; }
    *pp = p;
}

/* ---- declarations ------------------------------------------------------------------------------------------ */
struct dctx { struct b_arena *a; struct b_decl *head, **tail; int important; const char *base; };

/* A copy of text in the arena; on out-of-memory the empty string, so a declaration value is never a NULL pointer. */
static const char *sdup(struct b_arena *a, const char *s, size_t n) { const char *r = b_strndup(a, s, n); return r ? r : ""; }

/* the text of a url(...) value: resolved against the address the declaration came from when there is one */
static const char *url_text(struct dctx *c, const char *a, size_t n)
{
    char in[1024], out[1024];
    if (c->base && c->base[0] && n > 0 && n < sizeof in) {
        memcpy(in, a, n);
        in[n] = 0;
        if (b_url_resolve(c->base, in, out, sizeof out) == 0) return sdup(c->a, out, strlen(out));
    }
    return sdup(c->a, a, n);
}

static void emit(struct dctx *c, int prop, struct b_val v)
{
    struct b_decl *d = b_alloc(c->a, sizeof *d);
    if (!d) return;
    d->prop = (uint8_t)prop;
    d->important = (uint8_t)c->important;
    d->v = v;
    *c->tail = d;
    c->tail = &d->next;
}

static struct b_val kwv(int kw) { struct b_val v = { V_KW, 0, (uint16_t)kw, 0, 0, 0 }; return v; }

/* length-ish token -> value; returns 0 if the token is not a length/percent/number */
static int tok_len(const struct tok *t, struct b_val *v, int allow_bare_number)
{
    memset(v, 0, sizeof *v);
    if (t->kind != T_NUM) return 0;
    long long n = t->num;                                                   /* x1000 */
    int fx = (int)(n * V_FP / 1000);
    switch (t->unit) {
    case U_NONE:
        if (n == 0) { v->kind = V_PX; v->n = 0; return 1; }
        if (!allow_bare_number) return 0;
        v->kind = V_NUM; v->n = fx; return 1;
    case U_PX: v->kind = V_PX; v->n = fx; return 1;
    case U_EM: v->kind = V_EM; v->n = fx; return 1;
    case U_REM: v->kind = V_REM; v->n = fx; return 1;
    case U_EX: v->kind = V_EM; v->n = fx / 2; return 1;
    case U_PCT: v->kind = V_PCT; v->n = fx; return 1;
    case U_PT: v->kind = V_PX; v->n = (int)(n * V_FP * 4 / 3 / 1000); return 1;
    case U_PC: v->kind = V_PX; v->n = fx * 16; return 1;
    case U_IN: v->kind = V_PX; v->n = fx * 96; return 1;
    case U_CM: v->kind = V_PX; v->n = (int)(n * V_FP * 3780 / 100000); return 1;
    case U_MM: v->kind = V_PX; v->n = (int)(n * V_FP * 378 / 100000); return 1;
    case U_VW: v->kind = V_VW; v->n = fx; return 1;
    case U_VH: v->kind = V_VH; v->n = fx; return 1;
    default: return 0;
    }
}

/* calc(): sums/differences/products of lengths; one percentage part and one absolute part (px, pt, em, rem) are kept: calc(100% - 40px) */
static int calc_eval(const char *s, size_t n, struct b_val *out)
{
    long long sum = 0;               /* x64 px, em counted as 16px */
    int sign = 1;
    int have_em = 0;
    const char *p = s, *e = s + n;
    long long cur = 0, curp = 0, sump = 0;
    int have = 0;
    char pend = 0;
    while (p < e) {
        while (p < e && b_isspace((unsigned char)*p)) p++;
        if (p >= e) break;
        if (*p == '+' || *p == '-' || *p == '*' || *p == '/') {
            if ((*p == '+' || *p == '-') && p + 1 < e && b_isdigit((unsigned char)p[1]) && !have) { /* sign of a number */ }
            else { pend = *p++; continue; }
        }
        struct tok t;
        const char *q = p;
        tok_next(&q, e, &t);
        p = q;
        if (t.kind != T_NUM) return 0;
        struct b_val v;
        if (!tok_len(&t, &v, 1)) return 0;
        if (v.kind == V_VW || v.kind == V_VH) return 0;
        long long x = v.n, xp = 0;
        if (v.kind == V_PCT) { xp = v.n; x = 0; }
        if (v.kind == V_EM || v.kind == V_REM) { x = x * 16; have_em = 1; }
        if (v.kind == V_NUM) {                                           /* multiplier / divisor */
            if (pend == '*') { cur = cur * v.n / V_FP; curp = curp * v.n / V_FP; pend = 0; continue; }
            if (pend == '/') { if (!v.n) return 0; cur = cur * V_FP / v.n; curp = curp * V_FP / v.n; pend = 0; continue; }
        }
        if (pend == '*') { if (xp) return 0; cur = cur * x / V_FP; curp = curp * x / V_FP; pend = 0; continue; }
        if (have) { sum += sign * cur; sump += sign * curp; }
        sign = pend == '-' ? -1 : 1;
        cur = x; curp = xp;
        have = 1;
        pend = 0;
    }
    if (have) { sum += sign * cur; sump += sign * curp; }
    (void)have_em;
    if (sump) { out->kind = V_CALC; out->n = (int32_t)sump; out->color = (uint32_t)(int32_t)sum; return 1; }
    out->kind = V_PX;
    out->n = (int32_t)sum;
    return 1;
}

static int parse_length_value(const char **pp, const char *end, struct b_val *v, int allow_pct, int allow_num)
{
    struct tok t;
    const char *p = *pp;
    tok_next(&p, end, &t);
    if (t.kind == T_NUM) {
        if (!tok_len(&t, v, allow_num)) return 0;
        if (v->kind == V_PCT && !allow_pct) return 0;
        *pp = p;
        return 1;
    }
    if (t.kind == T_IDENT) {
        int kw = kw_lookup(t.s, t.n);
        if (kw == K_auto) { memset(v, 0, sizeof *v); v->kind = V_AUTO; *pp = p; return 1; }
        if (kw == K_inherit) { memset(v, 0, sizeof *v); v->kind = V_INHERIT; *pp = p; return 1; }
        if (kw == K_initial || kw == K_unset) { memset(v, 0, sizeof *v); v->kind = V_INITIAL; *pp = p; return 1; }
        if (kw == K_none || kw == K_normal) { memset(v, 0, sizeof *v); v->kind = V_AUTO; *pp = p; return 1; }
        if (kw == K_fit_content || kw == K_min_content || kw == K_max_content) { memset(v, 0, sizeof *v); v->kind = V_AUTO; *pp = p; return 1; }
        return 0;
    }
    if (t.kind == T_FUNC && (b_strneq_ci(t.s, "calc", 4) && t.n == 4)) {
        memset(v, 0, sizeof *v);
        if (!calc_eval(t.arg, t.argn, v)) return 0;
        if (v->kind == V_CALC && !allow_pct) return 0;
        *pp = p;
        return 1;
    }
    if (t.kind == T_FUNC && ((t.n == 3 && b_strneq_ci(t.s, "min", 3)) || (t.n == 3 && b_strneq_ci(t.s, "max", 3)) || (t.n == 5 && b_strneq_ci(t.s, "clamp", 5)))) {
        /* take the first argument that is a plain length */
        const char *q = t.arg, *qe = t.arg + t.argn;
        struct b_val tmp;
        if (parse_length_value(&q, qe, &tmp, allow_pct, allow_num)) { *v = tmp; *pp = p; return 1; }
        return 0;
    }
    return 0;
}

static int parse_color_token(const struct tok *t, struct b_val *v)
{
    memset(v, 0, sizeof *v);
    uint32_t c;
    if (t->kind == T_HASH) {
        char buf[16];
        if (t->n + 1 >= sizeof buf) return 0;
        buf[0] = '#';
        memcpy(buf + 1, t->s, t->n);
        if (!b_parse_color(buf, t->n + 1, &c)) return 0;
        v->kind = V_COLOR; v->color = c;
        return 1;
    }
    if (t->kind == T_IDENT) {
        if (t->n == 12 && b_strneq_ci(t->s, "currentcolor", 12)) { v->kind = V_COLOR; v->color = COLOR_CURRENT; return 1; }
        if (!b_parse_color(t->s, t->n, &c)) return 0;
        v->kind = V_COLOR; v->color = c;
        return 1;
    }
    if (t->kind == T_FUNC) {
        char buf[96];
        size_t fn = t->n, an = t->argn;
        if (fn + an + 3 >= sizeof buf) return 0;
        memcpy(buf, t->s, fn); buf[fn] = '(';
        memcpy(buf + fn + 1, t->arg, an); buf[fn + 1 + an] = ')';
        if (!b_parse_color(buf, fn + an + 2, &c)) return 0;
        v->kind = V_COLOR; v->color = c;
        return 1;
    }
    return 0;
}

int b_gradient_name(const char *s, size_t n)
{
    if (n > 10 && b_strneq_ci(s, "repeating-", 10)) { s += 10; n -= 10; }
    return (n == 15 && (b_strneq_ci(s, "linear-gradient", 15) || b_strneq_ci(s, "radial-gradient", 15))) || (n == 14 && b_strneq_ci(s, "conic-gradient", 14));
}

/* The first stop colour stands in as background-color (so light text on a gradient does not land on white); the gradient itself is painted by gradient.c. */
static int gradient_color(const struct tok *t, struct b_val *v)
{
    if (t->kind != T_FUNC || !b_gradient_name(t->s, t->n)) return 0;
    const char *q = t->arg, *qe = t->arg + t->argn;
    for (;;) {
        struct tok u;
        tok_next(&q, qe, &u);
        if (u.kind == T_END) return 0;
        if (parse_color_token(&u, v)) return 1;
    }
}

static int parse_color_value(const char **pp, const char *end, struct b_val *v)
{
    struct tok t;
    const char *p = *pp;
    tok_next(&p, end, &t);
    if (t.kind == T_IDENT) {
        int kw = kw_lookup(t.s, t.n);
        if (kw == K_inherit) { memset(v, 0, sizeof *v); v->kind = V_INHERIT; *pp = p; return 1; }
        if (kw == K_initial || kw == K_unset) { memset(v, 0, sizeof *v); v->kind = V_INITIAL; *pp = p; return 1; }
    }
    if (!parse_color_token(&t, v)) return 0;
    *pp = p;
    return 1;
}

static int is_style_kw(int kw) { return kw == K_none || kw == K_solid || kw == K_dashed || kw == K_dotted || kw == K_double_ || kw == K_groove || kw == K_ridge || kw == K_inset || kw == K_outset || kw == K_hidden; }

static int parse_border_width(const char **pp, const char *end, struct b_val *v)
{
    struct tok t;
    const char *p = *pp;
    tok_next(&p, end, &t);
    memset(v, 0, sizeof *v);
    if (t.kind == T_IDENT) {
        int kw = kw_lookup(t.s, t.n);
        int px = kw == K_thin ? 1 : kw == K_medium ? 3 : kw == K_thick ? 5 : -1;
        if (px < 0) { if (kw == K_inherit) { v->kind = V_INHERIT; *pp = p; return 1; } return 0; }
        v->kind = V_PX; v->n = px * V_FP; *pp = p; return 1;
    }
    if (t.kind == T_NUM && tok_len(&t, v, 0) && v->kind != V_PCT) { *pp = p; return 1; }
    return 0;
}

static void emit4(struct dctx *c, int first_prop, struct b_val vals[4], int n)
{
    struct b_val t, r, b, l;
    t = vals[0];
    r = n >= 2 ? vals[1] : t;
    b = n >= 3 ? vals[2] : t;
    l = n >= 4 ? vals[3] : r;
    emit(c, first_prop + 0, t); emit(c, first_prop + 1, r); emit(c, first_prop + 2, b); emit(c, first_prop + 3, l);
}

/* border shorthands: width / style / colour in any order */
static void border_side(struct dctx *c, const char *p, const char *end, int sides_mask)
{
    struct b_val w = { V_PX, 0, 0, 3 * V_FP, 0, 0 }, col = { V_COLOR, 0, 0, 0, COLOR_CURRENT, 0 }, st = kwv(K_none);
    int got_style = 0;
    for (;;) {
        struct tok t;
        const char *q = p;
        tok_next(&q, end, &t);
        if (t.kind == T_END) break;
        struct b_val v;
        const char *q2 = p;
        if (parse_border_width(&q2, end, &v)) { w = v; p = q2; continue; }
        if (t.kind == T_IDENT && is_style_kw(kw_lookup(t.s, t.n))) { st = kwv(kw_lookup(t.s, t.n)); got_style = 1; p = q; continue; }
        if (parse_color_token(&t, &v)) { col = v; p = q; continue; }
        if (t.kind == T_IDENT && kw_lookup(t.s, t.n) == K_inherit) { w.kind = st.kind = col.kind = V_INHERIT; p = q; continue; }
        return;                                                             /* anything else: drop the declaration */
    }
    (void)got_style;
    for (int s = 0; s < 4; s++) {
        if (!(sides_mask & (1 << s))) continue;
        emit(c, P_BORDER_TOP_WIDTH + s, w);
        emit(c, P_BORDER_TOP_STYLE + s, st);
        emit(c, P_BORDER_TOP_COLOR + s, col);
    }
}

static int font_size_value(const char **pp, const char *end, struct b_val *v)
{
    struct tok t;
    const char *p = *pp;
    tok_next(&p, end, &t);
    memset(v, 0, sizeof *v);
    if (t.kind == T_IDENT) {
        int kw = kw_lookup(t.s, t.n);
        static const struct { int kw; int px; } abs_sizes[] = { { K_xx_small, 9 }, { K_x_small, 10 }, { K_small_, 13 }, { K_medium, 16 }, { K_large, 18 }, { K_x_large, 24 }, { K_xx_large, 32 } };
        for (unsigned i = 0; i < sizeof abs_sizes / sizeof abs_sizes[0]; i++)
            if (abs_sizes[i].kw == kw) { v->kind = V_PX; v->n = abs_sizes[i].px * V_FP; *pp = p; return 1; }
        if (kw == K_smaller) { v->kind = V_EM; v->n = V_FP * 5 / 6; *pp = p; return 1; }
        if (kw == K_larger) { v->kind = V_EM; v->n = V_FP * 6 / 5; *pp = p; return 1; }
        if (kw == K_inherit) { v->kind = V_INHERIT; *pp = p; return 1; }
        if (kw == K_initial || kw == K_unset) { v->kind = V_INITIAL; *pp = p; return 1; }
        return 0;
    }
    return parse_length_value(pp, end, v, 1, 0);
}

static void family_value(const char *p, const char *end, struct b_val *v)
{
    memset(v, 0, sizeof *v);
    v->kind = V_KW;
    v->kw = K_sans_serif;
    for (; p < end; p++) {
        if ((end - p >= 9 && b_strneq_ci(p, "monospace", 9)) || (end - p >= 7 && b_strneq_ci(p, "courier", 7)) || (end - p >= 8 && b_strneq_ci(p, "consolas", 8)) ||
            (end - p >= 5 && b_strneq_ci(p, "menlo", 5)) || (end - p >= 6 && b_strneq_ci(p, "monaco", 6)) || (end - p >= 4 && b_strneq_ci(p, "mono", 4))) { v->kw = K_monospace; return; }
        if (*p == ',') {
            /* only the first family decides unless it is a generic fallback */
            if (v->kw == K_sans_serif) { /* keep scanning: a later monospace generic still counts only if the first was unknown */ }
        }
    }
}

static void emit_weight(struct dctx *c, const struct tok *t)
{
    struct b_val v = kwv(K_normal);
    if (t->kind == T_NUM) { v.kw = t->num >= 600000 ? K_bold : K_normal; }
    else { int kw = kw_lookup(t->s, t->n); v.kw = kw == K_bold || kw == K_bolder ? K_bold : K_normal; }
    emit(c, P_FONT_WEIGHT, v);
}

/* grid-template / grid: "<rows> / <columns>", rows possibly as "area" strings each followed by a size; grid also takes "<rows> / auto-flow [dense] <auto columns>"
 * and "auto-flow [dense] <auto rows> / <columns>". Every longhand the shorthand covers is emitted, the ones it does not mention as empty (the initial value). */
static void gs_emit(struct dctx *c, int prop, const char *a, const char *e)
{
    struct b_val v;
    while (a < e && b_isspace((unsigned char)*a)) a++;
    while (e > a && b_isspace((unsigned char)e[-1])) e--;
    if (e - a == 4 && b_strneq_ci(a, "none", 4)) e = a;
    memset(&v, 0, sizeof v);
    v.kind = V_STR; v.str = sdup(c->a, a, (size_t)(e - a));
    emit(c, prop, v);
}

static int gs_autoflow(const char **a, const char *e, int *dense)           /* "auto-flow [dense]" / "dense auto-flow" at the start: 1 and *a moved past it */
{
    const char *p = *a;
    int d = 0;
    while (p < e && b_isspace((unsigned char)*p)) p++;
    if (e - p >= 5 && b_strneq_ci(p, "dense", 5) && (e - p == 5 || b_isspace((unsigned char)p[5]))) { d = 1; p += 5; while (p < e && b_isspace((unsigned char)*p)) p++; }
    if (e - p < 9 || !b_strneq_ci(p, "auto-flow", 9) || (e - p > 9 && !b_isspace((unsigned char)p[9]))) return 0;
    p += 9;
    while (p < e && b_isspace((unsigned char)*p)) p++;
    if (!d && e - p >= 5 && b_strneq_ci(p, "dense", 5) && (e - p == 5 || b_isspace((unsigned char)p[5]))) { d = 1; p += 5; }
    *a = p; *dense = d;
    return 1;
}

static void grid_shorthand(struct dctx *c, int full, const char *vs, const char *ve)
{
    const char *sl = 0, *p;
    int depth = 0;
    char q = 0;
    for (p = vs; p < ve; p++) {
        if (q) { if (*p == q) q = 0; }
        else if (*p == '"' || *p == '\'') q = *p;
        else if (*p == '(') depth++;
        else if (*p == ')' && depth) depth--;
        else if (*p == '/' && !depth) { sl = p; break; }
    }
    const char *le = sl ? sl : ve, *ra = sl ? sl + 1 : ve, *la = vs;
    int dense = 0;
    struct b_val v;
    memset(&v, 0, sizeof v);
    v.kind = V_STR;
    if (full && sl && gs_autoflow(&ra, ve, &dense)) {                           /* rows / auto-flow [dense] auto-columns */
        gs_emit(c, P_GRID_ROWS, la, le); gs_emit(c, P_GRID_COLS, la, la); gs_emit(c, P_GRID_AREAS, la, la);
        gs_emit(c, P_GRID_AUTO_COLS, ra, ve); gs_emit(c, P_GRID_AUTO_ROWS, la, la);
        v.str = dense ? "column dense" : "column"; emit(c, P_GRID_FLOW, v);
        return;
    }
    if (full && sl && gs_autoflow(&la, le, &dense)) {                           /* auto-flow [dense] auto-rows / columns */
        gs_emit(c, P_GRID_AUTO_ROWS, la, le); gs_emit(c, P_GRID_COLS, ra, ve); gs_emit(c, P_GRID_ROWS, la, la); gs_emit(c, P_GRID_AREAS, la, la);
        gs_emit(c, P_GRID_AUTO_COLS, la, la);
        v.str = dense ? "dense" : "row"; emit(c, P_GRID_FLOW, v);
        return;
    }
    size_t cap = (size_t)(le - la) + 1;
    char *areas = b_alloc(c->a, cap), *rows = b_alloc(c->a, cap + 8 * cap);          /* a missing size becomes " auto": at most 5 bytes per string of 3+ */
    if (!areas || !rows) return;
    size_t na = 0, nr = 0;
    int any = 0;
    for (p = la; p < le; ) {
        while (p < le && b_isspace((unsigned char)*p)) p++;
        if (p >= le) break;
        if (*p == '"' || *p == '\'') {                                          /* an area row, then its size up to the next string */
            const char *e = memchr(p + 1, *p, (size_t)(le - p - 1));
            if (!e) break;
            if (na) areas[na++] = ' ';
            memcpy(areas + na, p, (size_t)(e - p + 1)); na += (size_t)(e - p + 1);
            any = 1;
            p = e + 1;
            const char *s0 = p;
            while (p < le && *p != '"' && *p != '\'') p++;
            const char *s1 = p;
            while (s0 < s1 && b_isspace((unsigned char)*s0)) s0++;
            while (s1 > s0 && b_isspace((unsigned char)s1[-1])) s1--;
            if (nr) rows[nr++] = ' ';
            if (s1 > s0) { memcpy(rows + nr, s0, (size_t)(s1 - s0)); nr += (size_t)(s1 - s0); }
            else { memcpy(rows + nr, "auto", 4); nr += 4; }
        } else {                                                                   /* plain track sizes: "auto 1fr" */
            const char *s0 = p;
            while (p < le && *p != '"' && *p != '\'') p++;
            if (nr) rows[nr++] = ' ';
            memcpy(rows + nr, s0, (size_t)(p - s0)); nr += (size_t)(p - s0);
        }
    }
    areas[na] = 0; rows[nr] = 0;
    gs_emit(c, P_GRID_AREAS, areas, areas + na);
    gs_emit(c, P_GRID_ROWS, rows, rows + nr);
    gs_emit(c, P_GRID_COLS, ra, ve);
    (void)any;
    if (full) { gs_emit(c, P_GRID_AUTO_ROWS, la, la); gs_emit(c, P_GRID_AUTO_COLS, la, la); v.str = "row"; emit(c, P_GRID_FLOW, v); }
}

/* box-shadow: "none" or comma separated "[inset] dx dy [blur [spread]] [colour]" layers (any order of the colour and inset); up to 4 layers are kept */
static int shadow_len(const char **pp, const char *end, int *out)
{
    struct b_val v;
    const char *q = *pp;
    if (!parse_length_value(&q, end, &v, 0, 1)) return 0;
    int n = 0;
    switch (v.kind) {
    case V_PX: case V_NUM: n = v.n / V_FP; break;
    case V_EM: n = (int)((int64_t)v.n * 16 / V_FP); break;
    case V_REM: n = (int)((int64_t)v.n * 16 / V_FP); break;
    default: return 0;
    }
    *out = n < -2000 ? -2000 : n > 2000 ? 2000 : n;
    *pp = q;
    return 1;
}

static void box_shadow(struct dctx *c, const char *p, const char *ve)
{
    struct b_shadow *head = 0, **tail = &head;
    struct b_val v;
    int n = 0, bad = 0;
    struct tok t;
    const char *q = p;
    tok_next(&q, ve, &t);
    if (t.kind == T_IDENT && kw_lookup(t.s, t.n) == K_none) { p = ve; n = -1; }        /* none: an empty list */
    else if (t.kind == T_IDENT && (kw_lookup(t.s, t.n) == K_inherit || kw_lookup(t.s, t.n) == K_initial || kw_lookup(t.s, t.n) == K_unset)) {
        memset(&v, 0, sizeof v);
        v.kind = kw_lookup(t.s, t.n) == K_inherit ? V_INHERIT : V_INITIAL;
        emit(c, P_BOX_SHADOW, v);
        return;
    }
    while (p < ve && n >= 0 && !bad) {
        struct b_shadow sh;
        int nl = 0, l[4] = { 0, 0, 0, 0 }, have_col = 0;
        memset(&sh, 0, sizeof sh);
        sh.color = COLOR_CURRENT;
        for (;;) {
            const char *s0 = p;
            tok_next(&s0, ve, &t);
            if (t.kind == T_END) { p = s0; break; }
            if (t.kind == T_COMMA) { p = s0; break; }
            if (t.kind == T_IDENT && t.n == 5 && b_strneq_ci(t.s, "inset", 5)) { sh.inset = 1; p = s0; continue; }
            if (nl < 4 && shadow_len(&p, ve, &l[nl])) { nl++; continue; }
            if (!have_col && parse_color_value(&p, ve, &v) && v.kind == V_COLOR) { sh.color = v.color; have_col = 1; continue; }
            bad = 1;
            break;
        }
        if (bad || nl < 2) { bad = 1; break; }
        sh.dx = (int16_t)l[0]; sh.dy = (int16_t)l[1];
        sh.blur = (int16_t)(nl > 2 ? (l[2] < 0 ? 0 : l[2] > 200 ? 200 : l[2]) : 0);
        sh.spread = (int16_t)(nl > 3 ? l[3] : 0);
        if (++n > 4) continue;                                                       /* more layers than are kept: parsed, dropped */
        struct b_shadow *o = b_alloc(c->a, sizeof *o);
        if (!o) { bad = 1; break; }
        *o = sh;
        *tail = o; tail = (struct b_shadow **)&o->next;
    }
    if (bad) return;
    memset(&v, 0, sizeof v);
    v.kind = V_STR; v.str = (const char *)head;
    emit(c, P_BOX_SHADOW, v);
}

static int b_isxdigit(int c) { return b_isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

/* content: "none" / "normal" (no box) or a sequence of strings, attr(x), counter(x[, style]), counters(x, "sep"), open-quote, close-quote. Kept as one text:
 * literal bytes, attr as 1 name 2, counter as 3 name 2 style 4. */
static size_t content_str(char *o, size_t n, size_t cap, const char *s, size_t l)
{
    for (size_t i = 0; i < l && n + 5 < cap; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == '\\') {
            if (++i >= l) break;
            if (b_isxdigit((unsigned char)s[i])) {
                unsigned long cp = 0;
                int k = 0;
                while (i < l && k < 6 && b_isxdigit((unsigned char)s[i])) { cp = cp * 16 + (unsigned long)(b_isdigit((unsigned char)s[i]) ? s[i] - '0' : (b_lower((unsigned char)s[i]) - 'a' + 10)); i++; k++; }
                if (i < l && b_isspace((unsigned char)s[i])) i++;
                i--;
                if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) cp = 0xFFFD;
                if (cp < 0x80) o[n++] = (char)cp;
                else if (cp < 0x800) { o[n++] = (char)(0xC0 | cp >> 6); o[n++] = (char)(0x80 | (cp & 63)); }
                else if (cp < 0x10000) { o[n++] = (char)(0xE0 | cp >> 12); o[n++] = (char)(0x80 | (cp >> 6 & 63)); o[n++] = (char)(0x80 | (cp & 63)); }
                else { o[n++] = (char)(0xF0 | cp >> 18); o[n++] = (char)(0x80 | (cp >> 12 & 63)); o[n++] = (char)(0x80 | (cp >> 6 & 63)); o[n++] = (char)(0x80 | (cp & 63)); }
                continue;
            }
            if (s[i] == '\n') continue;                       /* an escaped newline continues the string */
            ch = (unsigned char)s[i];
        }
        if (ch < 0x20 && ch != '\n') continue;                   /* the markers must not come from the page */
        if (ch == 0x7F) continue;
        o[n++] = (char)ch;
    }
    return n;
}

static void content_value(struct dctx *c, const char *p, const char *ve)
{
    char buf[512];
    size_t n = 0;
    int bad = 0, any = 0;
    struct tok t;
    struct b_val v;
    memset(&v, 0, sizeof v);
    v.kind = V_STR;
    for (;;) {
        tok_next(&p, ve, &t);
        if (t.kind == T_END || t.kind == T_SLASH) break;                  /* "/ alt text" is dropped */
        any = 1;
        if (n + 80 >= sizeof buf) break;
        if (t.kind == T_STR) n = content_str(buf, n, sizeof buf, t.s, t.n);
        else if (t.kind == T_IDENT) {
            if ((t.n == 4 && b_strneq_ci(t.s, "none", 4)) || (t.n == 6 && b_strneq_ci(t.s, "normal", 6))) { emit(c, P_CONTENT, v); return; }
            if (t.n == 10 && b_strneq_ci(t.s, "open-quote", 10)) { memcpy(buf + n, "\xE2\x80\x9C", 3); n += 3; }
            else if (t.n == 11 && b_strneq_ci(t.s, "close-quote", 11)) { memcpy(buf + n, "\xE2\x80\x9D", 3); n += 3; }
            else if (t.n == 13 && b_strneq_ci(t.s, "no-open-quote", 13)) { }
            else if (t.n == 14 && b_strneq_ci(t.s, "no-close-quote", 14)) { }
            else bad = 1;
        } else if (t.kind == T_FUNC) {
            const char *a = t.arg, *e = t.arg + t.argn;
            while (a < e && b_isspace((unsigned char)*a)) a++;
            const char *ne = a;
            while (ne < e && *ne != ',' && !b_isspace((unsigned char)*ne)) ne++;
            size_t nl = (size_t)(ne - a);
            if (nl == 0 || nl > 60) { bad = 1; break; }
            if (t.n == 4 && b_strneq_ci(t.s, "attr", 4)) { buf[n++] = 1; memcpy(buf + n, a, nl); n += nl; buf[n++] = 2; }
            else if ((t.n == 7 && b_strneq_ci(t.s, "counter", 7)) || (t.n == 8 && b_strneq_ci(t.s, "counters", 8))) {
                buf[n++] = 3; memcpy(buf + n, a, nl); n += nl; buf[n++] = 2;
                const char *cm = memchr(a, ',', (size_t)(e - a));
                if (cm && t.n == 7) {                                                  /* counter(x, style) */
                    cm++;
                    while (cm < e && b_isspace((unsigned char)*cm)) cm++;
                    const char *se = cm;
                    while (se < e && (b_isalnum((unsigned char)*se) || *se == '-')) se++;
                    if (se - cm > 0 && se - cm < 30) { memcpy(buf + n, cm, (size_t)(se - cm)); n += (size_t)(se - cm); }
                }
                buf[n++] = 4;
            } else bad = 1;
        } else bad = 1;
        if (bad) break;
    }
    if (bad || !any) return;
    v.str = sdup(c->a, buf, n);
    emit(c, P_CONTENT, v);
}

static void counter_value(struct dctx *c, int prop, const char *p, const char *ve)
{
    struct b_val v;
    while (p < ve && b_isspace((unsigned char)*p)) p++;
    while (ve > p && b_isspace((unsigned char)ve[-1])) ve--;
    if (ve - p == 4 && b_strneq_ci(p, "none", 4)) ve = p;
    memset(&v, 0, sizeof v);
    v.kind = V_STR; v.str = sdup(c->a, p, (size_t)(ve - p));
    emit(c, prop, v);
}

static void parse_declaration(struct dctx *c, int prop, const char *vs, const char *ve)
{
    struct b_val v;
    const char *p = vs;
    struct tok t;
    /* global keywords work for every property */
    {
        const char *q = vs;
        tok_next(&q, ve, &t);
        if (t.kind == T_IDENT) {
            int kw = kw_lookup(t.s, t.n);
            if (kw == K_inherit || kw == K_initial || kw == K_unset) {
                const char *r = q;
                struct tok t2;
                tok_next(&r, ve, &t2);
                if (t2.kind == T_END && prop < SH_MARGIN) {
                    memset(&v, 0, sizeof v);
                    v.kind = kw == K_inherit ? V_INHERIT : V_INITIAL;
                    emit(c, prop, v);
                    return;
                }
            }
        }
    }
    switch (prop) {
    case P_DISPLAY: case P_POSITION: case P_FLOAT: case P_CLEAR: case P_VISIBILITY: case P_OVERFLOW_X: case P_OVERFLOW_Y: case P_BOX_SIZING:
    case P_FONT_STYLE: case P_TEXT_ALIGN: case P_TEXT_TRANSFORM: case P_WHITE_SPACE: case P_LIST_STYLE_TYPE: case P_LIST_STYLE_POSITION:
    case P_FLEX_DIRECTION: case P_FLEX_WRAP: case P_JUSTIFY_CONTENT: case P_ALIGN_ITEMS: case P_ALIGN_SELF: case P_JUSTIFY_ITEMS: case P_JUSTIFY_SELF: case P_BORDER_COLLAPSE:
    case P_TABLE_LAYOUT: case P_CAPTION_SIDE: case P_CURSOR: case P_DIRECTION: case P_TEXT_OVERFLOW:
    case P_BORDER_TOP_STYLE: case P_BORDER_RIGHT_STYLE: case P_BORDER_BOTTOM_STYLE: case P_BORDER_LEFT_STYLE: {
        tok_next(&p, ve, &t);
        if (t.kind != T_IDENT) return;
        int kw = kw_lookup(t.s, t.n);
        if (!kw) return;
        emit(c, prop, kwv(kw));
        return;
    }
    case P_VERTICAL_ALIGN: {
        tok_next(&p, ve, &t);
        if (t.kind == T_IDENT) { int kw = kw_lookup(t.s, t.n); if (kw) emit(c, prop, kwv(kw)); }
        else if (t.kind == T_NUM) emit(c, prop, kwv(K_baseline));
        return;
    }
    case SH_OVERFLOW: {
        tok_next(&p, ve, &t);
        if (t.kind != T_IDENT) return;
        int a = kw_lookup(t.s, t.n), b = a;
        tok_next(&p, ve, &t);
        if (t.kind == T_IDENT) b = kw_lookup(t.s, t.n);
        emit(c, P_OVERFLOW_X, kwv(a));
        emit(c, P_OVERFLOW_Y, kwv(b));
        return;
    }
    case P_MARGIN_TOP: case P_MARGIN_RIGHT: case P_MARGIN_BOTTOM: case P_MARGIN_LEFT: case P_WIDTH: case P_HEIGHT: case P_MIN_WIDTH: case P_MAX_WIDTH:
    case P_MIN_HEIGHT: case P_MAX_HEIGHT: case P_FLEX_BASIS: case P_TEXT_INDENT: case P_TOP: case P_RIGHT: case P_BOTTOM: case P_LEFT:
    case P_PADDING_TOP: case P_PADDING_RIGHT: case P_PADDING_BOTTOM: case P_PADDING_LEFT: case P_ROW_GAP: case P_COLUMN_GAP: case P_LETTER_SPACING:
        if (parse_length_value(&p, ve, &v, 1, 0)) emit(c, prop, v);
        return;
    case P_BORDER_TOP_WIDTH: case P_BORDER_RIGHT_WIDTH: case P_BORDER_BOTTOM_WIDTH: case P_BORDER_LEFT_WIDTH:
        if (parse_border_width(&p, ve, &v)) emit(c, prop, v);
        return;
    case P_COLOR: case P_BACKGROUND_COLOR:
    case P_BORDER_TOP_COLOR: case P_BORDER_RIGHT_COLOR: case P_BORDER_BOTTOM_COLOR: case P_BORDER_LEFT_COLOR:
        if (parse_color_value(&p, ve, &v)) emit(c, prop, v);
        return;
    case P_FONT_SIZE:
        if (font_size_value(&p, ve, &v)) emit(c, prop, v);
        return;
    case P_FONT_WEIGHT:
        tok_next(&p, ve, &t);
        if (t.kind == T_NUM || t.kind == T_IDENT) emit_weight(c, &t);
        return;
    case P_FONT_FAMILY:
        family_value(vs, ve, &v);
        emit(c, prop, v);
        return;
    case P_LINE_HEIGHT: {
        tok_next(&p, ve, &t);
        if (t.kind == T_NUM) {
            if (!t.has_unit) { memset(&v, 0, sizeof v); v.kind = V_NUM; v.n = (int32_t)(t.num * V_FP / 1000); emit(c, prop, v); }
            else if (tok_len(&t, &v, 0)) emit(c, prop, v);
        } else if (t.kind == T_IDENT) {
            int kw = kw_lookup(t.s, t.n);
            if (kw == K_normal) { memset(&v, 0, sizeof v); v.kind = V_AUTO; emit(c, prop, v); }
        }
        return;
    }
    case P_ASPECT_RATIO: {                                  /* "16 / 9", "1.5", "auto 4/3", "auto" */
        long long num = 0, den = 1000;
        int got = 0;
        tok_next(&p, ve, &t);
        if (t.kind == T_IDENT && b_strneq_ci(t.s, "auto", 4)) tok_next(&p, ve, &t);
        if (t.kind == T_NUM) {
            num = t.num; got = 1;
            const char *q = p;
            tok_next(&q, ve, &t);
            if (t.kind == T_SLASH) { p = q; tok_next(&p, ve, &t); if (t.kind == T_NUM && t.num > 0) den = t.num; else got = 0; }
        }
        memset(&v, 0, sizeof v);
        v.kind = V_NUM; v.n = got && num > 0 ? (int32_t)(num * 4096 / den) : 0;
        emit(c, prop, v);
        return;
    }
    case P_TRANSFORM:                                           /* only whether there is one: it makes a stacking context */
        tok_next(&p, ve, &t);
        memset(&v, 0, sizeof v);
        if (t.kind == T_FUNC) { v.kind = V_NUM; v.n = 1; emit(c, prop, v); }
        else if (t.kind == T_IDENT && kw_lookup(t.s, t.n) == K_none) { v.kind = V_AUTO; emit(c, prop, v); }
        return;
    case P_FLEX_GROW: case P_FLEX_SHRINK: case P_ORDER: case P_OPACITY: case P_Z_INDEX:
        tok_next(&p, ve, &t);
        if (prop == P_Z_INDEX && t.kind == T_IDENT && kw_lookup(t.s, t.n) == K_auto) { memset(&v, 0, sizeof v); v.kind = V_AUTO; emit(c, prop, v); return; }     /* resets an earlier integer */
        if (t.kind == T_NUM) { memset(&v, 0, sizeof v); v.kind = V_NUM; v.n = (int32_t)(t.num * V_FP / 1000); emit(c, prop, v); }
        return;
    case P_BORDER_SPACING:
        if (parse_length_value(&p, ve, &v, 0, 0)) emit(c, prop, v);
        return;
    case P_GRID_COLS: case P_GRID_ROWS: case P_GRID_AREAS: case P_GRID_AUTO_ROWS: case P_GRID_AUTO_COLS: case P_GRID_FLOW: case P_GRID_AREA:
    case P_GRID_COL_START: case P_GRID_COL_END: case P_GRID_ROW_START: case P_GRID_ROW_END:
        memset(&v, 0, sizeof v);
        v.kind = V_STR;
        v.str = sdup(c->a, vs, (size_t)(ve - vs));
        emit(c, prop, v);
        return;
    case P_GRID_TEMPLATE: case P_GRID: grid_shorthand(c, prop == P_GRID, vs, ve); return;
    case P_BOX_SHADOW: box_shadow(c, p, ve); return;
    case P_CONTENT: content_value(c, p, ve); return;
    case P_COUNTER_RESET: case P_COUNTER_INC: counter_value(c, prop, p, ve); return;
    case P_RADIUS_TL: case P_RADIUS_TR: case P_RADIUS_BR: case P_RADIUS_BL:         /* "a b" (elliptical): the horizontal radius is used for both */
        if (parse_length_value(&p, ve, &v, 1, 1)) emit(c, prop, v);
        return;
    case P_BORDER_RADIUS: {                                                         /* 1 to 4 values, then an optional "/ vertical radii" that is ignored */
        struct b_val r[4];
        int n = 0;
        while (n < 4 && p < ve) {
            while (p < ve && b_isspace((unsigned char)*p)) p++;
            if (p >= ve || *p == '/') break;
            if (!parse_length_value(&p, ve, &r[n], 1, 1)) return;
            n++;
        }
        if (!n) return;
        emit4(c, P_RADIUS_TL, r, n);
        return;
    }
    case P_GRID_COLUMN: case P_GRID_ROW: {                                 /* "a / b": the start and the end line, as text */
        const char *sl = memchr(vs, '/', (size_t)(ve - vs));
        int col = prop == P_GRID_COLUMN;
        memset(&v, 0, sizeof v);
        v.kind = V_STR;
        v.str = sdup(c->a, vs, (size_t)((sl ? sl : ve) - vs));
        emit(c, col ? P_GRID_COL_START : P_GRID_ROW_START, v);
        v.str = sl ? sdup(c->a, sl + 1, (size_t)(ve - sl - 1)) : "";
        emit(c, col ? P_GRID_COL_END : P_GRID_ROW_END, v);
        return;
    }
    case P_BG_REPEAT: case P_BG_SIZE: case P_BG_POS: {
        const char *a = p, *e = ve;
        while (a < e && b_isspace((unsigned char)*a)) a++;
        while (e > a && b_isspace((unsigned char)e[-1])) e--;
        memset(&v, 0, sizeof v);
        v.kind = V_STR; v.str = sdup(c->a, a, (size_t)(e - a));
        emit(c, prop, v);
        return;
    }
    case P_BACKGROUND_IMAGE: {
        tok_next(&p, ve, &t);
        if (gradient_color(&t, &v)) {
            emit(c, P_BACKGROUND_COLOR, v);
            memset(&v, 0, sizeof v);
            v.kind = V_STR; v.str = sdup(c->a, t.s, (size_t)(t.arg + t.argn + (t.arg + t.argn < ve ? 1 : 0) - t.s));
            emit(c, P_BACKGROUND_IMAGE, v);
            return;
        }
        if (t.kind == T_FUNC && t.n == 3 && b_strneq_ci(t.s, "url", 3)) {
            const char *a = t.arg, *e = t.arg + t.argn;
            while (a < e && (b_isspace((unsigned char)*a) || *a == '"' || *a == '\'')) a++;
            while (e > a && (b_isspace((unsigned char)e[-1]) || e[-1] == '"' || e[-1] == '\'')) e--;
            memset(&v, 0, sizeof v);
            v.kind = V_STR; v.str = url_text(c, a, (size_t)(e - a));
            emit(c, prop, v);
        } else { memset(&v, 0, sizeof v); v.kind = V_STR; emit(c, prop, v); }
        return;
    }
    case SH_MARGIN: case SH_PADDING: {
        struct b_val vals[4];
        int n = 0;
        while (n < 4 && parse_length_value(&p, ve, &vals[n], 1, 0)) n++;
        if (!n) return;
        struct tok te;
        const char *q = p;
        tok_next(&q, ve, &te);
        if (te.kind != T_END) return;
        emit4(c, prop == SH_MARGIN ? P_MARGIN_TOP : P_PADDING_TOP, vals, n);
        return;
    }
    case SH_BORDER_WIDTH: {
        struct b_val vals[4];
        int n = 0;
        while (n < 4 && parse_border_width(&p, ve, &vals[n])) n++;
        if (n) emit4(c, P_BORDER_TOP_WIDTH, vals, n);
        return;
    }
    case SH_BORDER_COLOR: {
        struct b_val vals[4];
        int n = 0;
        while (n < 4 && parse_color_value(&p, ve, &vals[n])) n++;
        if (n) emit4(c, P_BORDER_TOP_COLOR, vals, n);
        return;
    }
    case SH_BORDER_STYLE: {
        struct b_val vals[4];
        int n = 0;
        while (n < 4) {
            tok_next(&p, ve, &t);
            if (t.kind != T_IDENT || !kw_lookup(t.s, t.n)) break;
            vals[n++] = kwv(kw_lookup(t.s, t.n));
        }
        if (n) emit4(c, P_BORDER_TOP_STYLE, vals, n);
        return;
    }
    case SH_BORDER: border_side(c, vs, ve, 15); return;
    case SH_BORDER_TOP: border_side(c, vs, ve, 1); return;
    case SH_BORDER_RIGHT: border_side(c, vs, ve, 2); return;
    case SH_BORDER_BOTTOM: border_side(c, vs, ve, 4); return;
    case SH_BORDER_LEFT: border_side(c, vs, ve, 8); return;
    case SH_BACKGROUND: {
        int got_color = 0, insize = 0, rep_seen = 0;
        char posb[48], sizeb[48], repb[24];
        posb[0] = sizeb[0] = repb[0] = 0;
        for (;;) {
            const char *q = p;
            tok_next(&q, ve, &t);
            if (t.kind == T_END) break;
            {   /* background-repeat / -position / -size words and numbers: kept as text */
                const char *ts = p;
                while (ts < q && b_isspace((unsigned char)*ts)) ts++;
                size_t tl = (size_t)(q - ts);
                if (t.kind == T_SLASH) { insize = 1; p = q; continue; }
                if (t.kind == T_IDENT && (b_strneq_ci(ts, "repeat", 6) || b_strneq_ci(ts, "no-repeat", 9) || b_strneq_ci(ts, "space", 5) || b_strneq_ci(ts, "round", 5))) {
                    if (tl + 1 + strlen(repb) < sizeof repb) { if (repb[0]) strcat(repb, " "); strncat(repb, ts, tl); }
                    rep_seen = 1; insize = 0; p = q; continue;
                }
                int word = t.kind == T_IDENT && (b_strneq_ci(ts, "left", 4) || b_strneq_ci(ts, "right", 5) || b_strneq_ci(ts, "top", 3) || b_strneq_ci(ts, "bottom", 6) ||
                           b_strneq_ci(ts, "center", 6) || b_strneq_ci(ts, "cover", 5) || b_strneq_ci(ts, "contain", 7) || b_strneq_ci(ts, "auto", 4));
                if (word || t.kind == T_NUM) {
                    char *dst = insize ? sizeb : posb;
                    if (strlen(dst) + 1 + tl < sizeof posb) { if (dst[0]) strcat(dst, " "); strncat(dst, ts, tl); }
                    p = q; continue;
                }
            }
            if (parse_color_token(&t, &v)) { emit(c, P_BACKGROUND_COLOR, v); got_color = 1; }
            else if (gradient_color(&t, &v)) {
                emit(c, P_BACKGROUND_COLOR, v); got_color = 1;
                memset(&v, 0, sizeof v);
                v.kind = V_STR; v.str = sdup(c->a, t.s, (size_t)(t.arg + t.argn + (t.arg + t.argn < ve ? 1 : 0) - t.s));
                emit(c, P_BACKGROUND_IMAGE, v);
            }
            else if (t.kind == T_FUNC && t.n == 3 && b_strneq_ci(t.s, "url", 3)) {
                const char *a = t.arg, *e = t.arg + t.argn;
                while (a < e && (b_isspace((unsigned char)*a) || *a == '"' || *a == '\'')) a++;
                while (e > a && (b_isspace((unsigned char)e[-1]) || e[-1] == '"' || e[-1] == '\'')) e--;
                memset(&v, 0, sizeof v);
                v.kind = V_STR; v.str = url_text(c, a, (size_t)(e - a));
                emit(c, P_BACKGROUND_IMAGE, v);
            }
            p = q;
        }
        if (!got_color) { memset(&v, 0, sizeof v); v.kind = V_COLOR; v.color = 0; emit(c, P_BACKGROUND_COLOR, v); }
        (void)rep_seen;
        memset(&v, 0, sizeof v);
        v.kind = V_STR;
        v.str = sdup(c->a, repb, strlen(repb)); emit(c, P_BG_REPEAT, v);                     /* the shorthand resets them */
        v.str = sdup(c->a, sizeb, strlen(sizeb)); emit(c, P_BG_SIZE, v);
        v.str = sdup(c->a, posb, strlen(posb)); emit(c, P_BG_POS, v);
        return;
    }
    case SH_FONT: {
        /* [style] [variant] [weight] size[/line-height] family */
        struct b_val size;
        int have_size = 0;
        for (;;) {
            const char *q = p;
            tok_next(&q, ve, &t);
            if (t.kind == T_END) break;
            if (t.kind == T_IDENT) {
                int kw = kw_lookup(t.s, t.n);
                if (kw == K_italic || kw == K_oblique) { emit(c, P_FONT_STYLE, kwv(K_italic)); p = q; continue; }
                if (kw == K_normal) { p = q; continue; }
                if (kw == K_bold || kw == K_bolder) { emit(c, P_FONT_WEIGHT, kwv(K_bold)); p = q; continue; }
                if (kw == K_lighter) { emit(c, P_FONT_WEIGHT, kwv(K_normal)); p = q; continue; }
            }
            if (t.kind == T_NUM && !t.has_unit && t.num >= 100000 && t.num <= 900000) { emit_weight(c, &t); p = q; continue; }
            const char *r = p;
            if (font_size_value(&r, ve, &size)) { have_size = 1; p = r; }
            break;
        }
        if (!have_size) return;
        emit(c, P_FONT_SIZE, size);
        const char *q = p;
        tok_next(&q, ve, &t);
        if (t.kind == T_SLASH) {
            p = q;
            tok_next(&p, ve, &t);
            if (t.kind == T_NUM) {
                if (!t.has_unit) { memset(&v, 0, sizeof v); v.kind = V_NUM; v.n = (int32_t)(t.num * V_FP / 1000); emit(c, P_LINE_HEIGHT, v); }
                else if (tok_len(&t, &v, 0)) emit(c, P_LINE_HEIGHT, v);
            }
        }
        family_value(p, ve, &v);
        emit(c, P_FONT_FAMILY, v);
        return;
    }
    case SH_LIST_STYLE: {
        for (;;) {
            tok_next(&p, ve, &t);
            if (t.kind == T_END) break;
            if (t.kind == T_IDENT) {
                int kw = kw_lookup(t.s, t.n);
                if (kw == K_inside || kw == K_outside) emit(c, P_LIST_STYLE_POSITION, kwv(kw));
                else if (kw) emit(c, P_LIST_STYLE_TYPE, kwv(kw));
            } else if (t.kind == T_FUNC) { /* url(): ignored */ }
        }
        return;
    }
    case SH_FLEX: {
        long long nums[3];
        int n = 0, got_basis = 0;
        struct b_val basis = { V_AUTO, 0, 0, 0, 0, 0 };
        for (;;) {
            tok_next(&p, ve, &t);
            if (t.kind == T_END) break;
            if (t.kind == T_NUM && !t.has_unit && n < 2) { nums[n++] = t.num; continue; }
            if (t.kind == T_NUM && tok_len(&t, &v, 0)) { basis = v; got_basis = 1; continue; }
            if (t.kind == T_IDENT) {
                int kw = kw_lookup(t.s, t.n);
                if (kw == K_none) { nums[0] = 0; nums[1] = 0; n = 2; }
                else if (kw == K_auto) { nums[0] = 1000; nums[1] = 1000; n = 2; }
                else if (kw == K_initial) { nums[0] = 0; nums[1] = 1000; n = 2; }
            }
        }
        long long grow = n >= 1 ? nums[0] : 1000, shrink = n >= 2 ? nums[1] : 1000;
        memset(&v, 0, sizeof v); v.kind = V_NUM; v.n = (int32_t)(grow * V_FP / 1000); emit(c, P_FLEX_GROW, v);
        v.n = (int32_t)(shrink * V_FP / 1000); emit(c, P_FLEX_SHRINK, v);
        if (!got_basis && n >= 1) { basis.kind = V_PX; basis.n = 0; }                /* "flex: 1" means basis 0 */
        emit(c, P_FLEX_BASIS, basis);
        return;
    }
    case SH_FLEX_FLOW: {
        for (;;) {
            tok_next(&p, ve, &t);
            if (t.kind == T_END) break;
            int kw = t.kind == T_IDENT ? kw_lookup(t.s, t.n) : 0;
            if (kw == K_row || kw == K_row_reverse || kw == K_column || kw == K_column_reverse) emit(c, P_FLEX_DIRECTION, kwv(kw));
            else if (kw == K_wrap || kw == K_nowrap || kw == K_wrap_reverse) emit(c, P_FLEX_WRAP, kwv(kw));
        }
        return;
    }
    case SH_PLACE_ITEMS: case SH_PLACE_SELF: {                            /* "align [justify]" */
        int kws[2] = { 0, 0 }, k = 0;
        for (; k < 2; k++) {
            tok_next(&p, ve, &t);
            if (t.kind != T_IDENT) break;
            kws[k] = kw_lookup(t.s, t.n);
            if (!kws[k]) return;
        }
        if (!k) return;
        if (k == 1) kws[1] = kws[0];
        emit(c, prop == SH_PLACE_ITEMS ? P_ALIGN_ITEMS : P_ALIGN_SELF, kwv(kws[0]));
        emit(c, prop == SH_PLACE_ITEMS ? P_JUSTIFY_ITEMS : P_JUSTIFY_SELF, kwv(kws[1]));
        return;
    }
    case SH_GAP: {
        struct b_val a, b;
        if (!parse_length_value(&p, ve, &a, 1, 0)) return;
        if (!parse_length_value(&p, ve, &b, 1, 0)) b = a;
        emit(c, P_ROW_GAP, a);
        emit(c, P_COLUMN_GAP, b);
        return;
    }
    case SH_TEXT_DECORATION: {
        int line = K_none;
        for (;;) {
            tok_next(&p, ve, &t);
            if (t.kind == T_END) break;
            int kw = t.kind == T_IDENT ? kw_lookup(t.s, t.n) : 0;
            if (kw == K_underline || kw == K_line_through || kw == K_overline) line = kw;
        }
        emit(c, P_TEXT_DECORATION, kwv(line));
        return;
    }
    case P_TEXT_DECORATION: {
        int line = K_none;
        for (;;) {
            tok_next(&p, ve, &t);
            if (t.kind == T_END) break;
            int kw = t.kind == T_IDENT ? kw_lookup(t.s, t.n) : 0;
            if (kw == K_underline || kw == K_line_through || kw == K_overline) line = kw;
        }
        emit(c, P_TEXT_DECORATION, kwv(line));
        return;
    }
    default: return;
    }
}

/* Parse "a:b;c:d" (up to len). Stops at an unbalanced '}' when stop_at_brace is set; returns the number of bytes consumed. */
static int has_var(const char *s, size_t n)
{
    for (size_t i = 0; i + 4 <= n; i++) if ((s[i] | 32) == 'v' && b_strneq_ci(s + i, "var(", 4)) return 1;
    return 0;
}

static size_t parse_decl_block(struct dctx *c, const char *s, size_t len, int stop_at_brace)
{
    size_t i = 0;
    while (i < len) {
        while (i < len && (b_isspace((unsigned char)s[i]) || s[i] == ';')) i++;
        if (i >= len) break;
        if (s[i] == '/' && i + 1 < len && s[i + 1] == '*') { i += 2; while (i + 1 < len && !(s[i] == '*' && s[i + 1] == '/')) i++; i += 2; continue; }
        if (s[i] == '}') { if (stop_at_brace) break; i++; continue; }
        size_t ns = i;
        while (i < len && s[i] != ':' && s[i] != ';' && s[i] != '}' && s[i] != '{') i++;
        if (i >= len || s[i] != ':') {                                       /* junk until the next ';' */
            while (i < len && s[i] != ';' && s[i] != '}') { if (s[i] == '{') { int d = 1; i++; while (i < len && d) { if (s[i] == '{') d++; else if (s[i] == '}') d--; i++; } continue; } i++; }
            continue;
        }
        size_t ne = i;
        while (ne > ns && b_isspace((unsigned char)s[ne - 1])) ne--;
        i++;
        size_t vs = i;
        int depth = 0;
        while (i < len) {
            char ch = s[i];
            if (ch == '"' || ch == '\'') { i++; while (i < len && s[i] != ch) { if (s[i] == '\\' && i + 1 < len) i++; i++; } i++; continue; }
            if (ch == '(') depth++;
            else if (ch == ')') { if (depth) depth--; }
            else if (depth == 0 && (ch == ';' || ch == '}')) break;
            i++;
        }
        size_t ve = i;
        while (ve > vs && b_isspace((unsigned char)s[ve - 1])) ve--;
        c->important = 0;
        if (ve - vs >= 10) {
            size_t k = ve;
            while (k > vs && b_isspace((unsigned char)s[k - 1])) k--;
            if (k - vs >= 9 && b_strneq_ci(s + k - 9, "important", 9)) {
                size_t m = k - 9;
                while (m > vs && b_isspace((unsigned char)s[m - 1])) m--;
                if (m > vs && s[m - 1] == '!') { c->important = 1; ve = m - 1; while (ve > vs && b_isspace((unsigned char)s[ve - 1])) ve--; }
            }
        }
        if (ne - ns > 2 && s[ns] == '-' && s[ns + 1] == '-') {               /* a custom property: kept as text */
            struct b_cust *cu = b_alloc(c->a, sizeof *cu);
            if (cu) {
                struct b_val v;
                cu->name = sdup(c->a, s + ns, ne - ns); cu->val = sdup(c->a, s + vs, ve - vs); cu->next = 0;
                memset(&v, 0, sizeof v);
                v.kind = V_STR; v.str = (const char *)cu;
                emit(c, P_CUSTOM, v);
            }
        } else if (ne > ns && s[ns] != '-') {                                /* vendor prefixes are skipped */
            int prop = prop_lookup(s + ns, ne - ns);
            if (prop && has_var(s + vs, ve - vs)) {                         /* resolved when the element's style is computed */
                struct b_vardecl *vd = b_alloc(c->a, sizeof *vd);
                if (vd) {
                    struct b_val v;
                    memset(vd, 0, sizeof *vd);
                    vd->raw = sdup(c->a, s + vs, ve - vs);
                    memset(&v, 0, sizeof v);
                    v.kind = V_VAR; v.str = (const char *)vd;
                    emit(c, prop, v);
                }
            } else if (prop) parse_declaration(c, prop, s + vs, s + ve);
        }
        if (i < len && s[i] == '}' && stop_at_brace) break;
    }
    return i;
}

struct b_decl *b_css_parse_value(struct b_arena *a, int prop, const char *t, size_t n, int important, const char *base)
{
    struct dctx c = { a, 0, 0, 0, base };
    c.tail = &c.head;
    c.important = important;
    parse_declaration(&c, prop, t, t + n);
    return c.head;
}

struct b_decl *b_css_parse_decls_base(struct b_arena *a, const char *css, size_t len, const char *base)
{
    struct dctx c = { a, 0, 0, 0, base };
    c.tail = &c.head;
    parse_decl_block(&c, css, len, 0);
    return c.head;
}

struct b_decl *b_css_parse_decls(struct b_arena *a, const char *css, size_t len) { return b_css_parse_decls_base(a, css, len, 0); }

/* ---- selectors --------------------------------------------------------------------------------------------- */
struct sp { const char *s; size_t i, n; struct b_arena *a; int bad; uint32_t spec; };

static void sp_ws(struct sp *p)
{
    for (;;) {
        while (p->i < p->n && b_isspace((unsigned char)p->s[p->i])) p->i++;
        if (p->i + 1 < p->n && p->s[p->i] == '/' && p->s[p->i + 1] == '*') {
            p->i += 2;
            while (p->i + 1 < p->n && !(p->s[p->i] == '*' && p->s[p->i + 1] == '/')) p->i++;
            p->i += 2;
            if (p->i > p->n) p->i = p->n;
        } else break;
    }
}

static size_t sp_ident(struct sp *p, const char **start)
{
    size_t i = p->i;
    *start = p->s + i;
    while (i < p->n && (b_isalnum((unsigned char)p->s[i]) || p->s[i] == '-' || p->s[i] == '_' || (unsigned char)p->s[i] >= 0x80 || (p->s[i] == '\\' && i + 1 < p->n))) {
        if (p->s[i] == '\\') i++;
        i++;
    }
    size_t l = i - p->i;
    p->i = i;
    return l;
}

static int parse_compound(struct sp *p, struct b_cmp *c, int allow_not)
{
    memset(c, 0, sizeof *c);
    const char *cls[16];
    int ncls = 0;
    struct b_selattr at[8];
    int nat = 0;
    int any = 0;
    if (p->i < p->n && p->s[p->i] == '*') { p->i++; any = 1; }
    else {
        const char *id;
        size_t l = sp_ident(p, &id);
        if (l) {
            char *t = b_strndup(p->a, id, l);
            if (!t) { p->bad = 1; return 0; }
            for (char *q = t; *q; q++) *q = (char)b_lower((unsigned char)*q);
            c->tag = t;
            p->spec += 1;
            any = 1;
        }
    }
    while (p->i < p->n) {
        char ch = p->s[p->i];
        if (ch == '#') {
            p->i++;
            const char *id;
            size_t l = sp_ident(p, &id);
            if (!l) { p->bad = 1; return 0; }
            c->id = b_strndup(p->a, id, l);
            if (!c->id) { p->bad = 1; return 0; }
            p->spec += 0x10000;
            any = 1;
        } else if (ch == '.') {
            p->i++;
            const char *id;
            size_t l = sp_ident(p, &id);
            if (!l || ncls >= 16) { p->bad = 1; return 0; }
            cls[ncls] = b_strndup(p->a, id, l);
            if (!cls[ncls++]) { p->bad = 1; return 0; }
            p->spec += 0x100;
            any = 1;
        } else if (ch == '[') {
            p->i++;
            sp_ws(p);
            const char *id;
            size_t l = sp_ident(p, &id);
            if (!l || nat >= 8) { p->bad = 1; return 0; }
            struct b_selattr *a = &at[nat++];
            a->name = b_strndup(p->a, id, l);
            if (!a->name) { p->bad = 1; return 0; }
            for (char *q = (char *)a->name; *q; q++) *q = (char)b_lower((unsigned char)*q);
            a->value = ""; a->op = A_EXISTS;
            sp_ws(p);
            if (p->i < p->n && p->s[p->i] != ']') {
                char o = p->s[p->i];
                if (o == '=') { a->op = A_EQ; p->i++; }
                else if (p->i + 1 < p->n && p->s[p->i + 1] == '=') {
                    a->op = o == '~' ? A_INCLUDES : o == '|' ? A_DASH : o == '^' ? A_PREFIX : o == '$' ? A_SUFFIX : o == '*' ? A_SUBSTR : 255;
                    if (a->op == 255) { p->bad = 1; return 0; }
                    p->i += 2;
                } else { p->bad = 1; return 0; }
                sp_ws(p);
                const char *vs;
                size_t vl;
                if (p->i < p->n && (p->s[p->i] == '"' || p->s[p->i] == '\'')) {
                    char q = p->s[p->i++];
                    vs = p->s + p->i;
                    while (p->i < p->n && p->s[p->i] != q) p->i++;
                    vl = (size_t)(p->s + p->i - vs);
                    if (p->i < p->n) p->i++;
                } else { vl = sp_ident(p, &vs); }
                a->value = sdup(p->a, vs, vl);
                sp_ws(p);
                if (p->i < p->n && (p->s[p->i] == 'i' || p->s[p->i] == 'I')) { p->i++; sp_ws(p); }
            }
            if (p->i >= p->n || p->s[p->i] != ']') { p->bad = 1; return 0; }
            p->i++;
            p->spec += 0x100;
            any = 1;
        } else if (ch == ':') {
            p->i++;
            int dbl = p->i < p->n && p->s[p->i] == ':';
            if (dbl) p->i++;
            const char *id;
            size_t l = sp_ident(p, &id);
            if (!l) { p->bad = 1; return 0; }
            if (dbl) {
                if (l == 6 && b_strneq_ci(id, "before", 6)) c->pel = 1;
                else if (l == 5 && b_strneq_ci(id, "after", 5)) c->pel = 2;
                else c->pseudo |= PS_NEVER;
                any = 1; continue;
            }
            #define IS(nm) (l == sizeof nm - 1 && b_strneq_ci(id, nm, l))
            if (IS("before")) { c->pel = 1; any = 1; continue; }                 /* the one-colon spellings */
            if (IS("after")) { c->pel = 2; any = 1; continue; }
            p->spec += 0x100;
            if (IS("first-child")) c->pseudo |= PS_FIRST_CHILD;
            else if (IS("last-child")) c->pseudo |= PS_LAST_CHILD;
            else if (IS("only-child")) c->pseudo |= PS_ONLY_CHILD;
            else if (IS("first-of-type")) c->pseudo |= PS_FIRST_OF_TYPE;
            else if (IS("last-of-type")) c->pseudo |= PS_LAST_OF_TYPE;
            else if (IS("hover")) c->pseudo |= PS_HOVER;
            else if (IS("link") || IS("any-link")) c->pseudo |= PS_LINK;
            else if (IS("root")) c->pseudo |= PS_ROOT;
            else if (IS("empty")) c->pseudo |= PS_EMPTY;
            else if (IS("checked")) c->pseudo |= PS_CHECKED;
            else if ((IS("nth-child") || IS("nth-of-type") || IS("not") || IS("is") || IS("where") || IS("matches")) && p->i < p->n && p->s[p->i] == '(') {
                int is_not = IS("not"), is_list = is_not || IS("is") || IS("where") || IS("matches"), zero_spec = IS("where");
                p->i++;
                size_t as = p->i;
                int depth = 1;
                while (p->i < p->n && depth) { if (p->s[p->i] == '(') depth++; else if (p->s[p->i] == ')') depth--; p->i++; }
                size_t ae = p->i - 1;
                if (is_list) {
                    static int sel_depth;
                    struct b_alt *al = b_alloc(p->a, sizeof *al);
                    struct b_cmp tmp[8];
                    int na = 0, ok = sel_depth < 3 && al;
                    uint32_t best = 0;
                    size_t as0 = as;
                    sel_depth++;
                    while (ok && as0 <= ae) {                                              /* the arguments, split at the commas outside brackets */
                        size_t e = as0;
                        int d = 0;
                        while (e < ae && !(p->s[e] == ',' && !d)) { if (p->s[e] == '(' || p->s[e] == '[') d++; else if (p->s[e] == ')' || p->s[e] == ']') d--; e++; }
                        struct sp sub = { p->s + as0, 0, e - as0, p->a, 0, 0 };
                        sp_ws(&sub);
                        if (na >= 8 || !parse_compound(&sub, &tmp[na], 0) || sub.bad) { ok = 0; break; }
                        sp_ws(&sub);
                        if (sub.i < sub.n) { ok = 0; break; }                              /* a combinator inside: not supported */
                        if (sub.spec > best) best = sub.spec;
                        na++;
                        as0 = e + 1;
                    }
                    sel_depth--;
                    if (!ok || !na) c->pseudo |= PS_NEVER;
                    else {
                        al->c = b_alloc(p->a, sizeof(struct b_cmp) * (size_t)na);
                        if (!al->c) { p->bad = 1; return 0; }
                        memcpy(al->c, tmp, sizeof(struct b_cmp) * (size_t)na);
                        al->n = na; al->neg = (uint8_t)is_not;
                        al->next = c->alts; c->alts = al;
                        p->spec -= 0x100;                                                    /* the pseudo-class itself counts for nothing: its arguments do */
                        if (!zero_spec) p->spec += best;
                        else p->spec -= 0;
                    }
                } else {
                    const char *q = p->s + as, *qe = p->s + ae;
                    while (q < qe && b_isspace((unsigned char)*q)) q++;
                    while (qe > q && b_isspace((unsigned char)qe[-1])) qe--;
                    size_t ql = (size_t)(qe - q);
                    int a = 0, b = 0;
                    if (ql == 3 && b_strneq_ci(q, "odd", 3)) { a = 2; b = 1; }
                    else if (ql == 4 && b_strneq_ci(q, "even", 4)) { a = 2; b = 0; }
                    else {
                        const char *r = q;
                        long long v1 = 0;
                        int neg = 0, got = 0;
                        if (r < qe && (*r == '+' || *r == '-')) { neg = *r == '-'; r++; }
                        while (r < qe && b_isdigit((unsigned char)*r)) { if (v1 < 100000000) v1 = v1 * 10 + (*r - '0'); r++; got = 1; }
                        if (r < qe && (*r == 'n' || *r == 'N')) {
                            a = got ? (int)v1 : 1; if (neg) a = -a;
                            r++;
                            while (r < qe && b_isspace((unsigned char)*r)) r++;
                            if (r < qe && (*r == '+' || *r == '-')) {
                                int n2 = *r == '-'; r++;
                                while (r < qe && b_isspace((unsigned char)*r)) r++;
                                long long v2 = 0;
                                while (r < qe && b_isdigit((unsigned char)*r)) { if (v2 < 100000000) v2 = v2 * 10 + (*r - '0'); r++; }
                                b = (int)(n2 ? -v2 : v2);
                            }
                        } else if (got) { b = neg ? -(int)v1 : (int)v1; }
                        else { p->bad = 1; return 0; }
                    }
                    c->nth_a = (int8_t)(a > 100 ? 100 : a < -100 ? -100 : a);
                    c->nth_b = (int8_t)(b > 120 ? 120 : b < -120 ? -120 : b);
                    c->has_nth = IS("nth-of-type") ? 2 : 1;
                }
            } else { c->pseudo |= PS_NEVER; if (p->i < p->n && p->s[p->i] == '(') { int d = 0; while (p->i < p->n) { if (p->s[p->i] == '(') d++; else if (p->s[p->i] == ')') { d--; if (!d) { p->i++; break; } } p->i++; } } }
            #undef IS
            any = 1;
        } else break;
    }
    if (!any) { p->bad = 1; return 0; }
    if (ncls) {
        c->classes = b_alloc(p->a, sizeof(char *) * (size_t)ncls);
        if (!c->classes) { p->bad = 1; return 0; }
        memcpy(c->classes, cls, sizeof(char *) * (size_t)ncls);
        c->nclasses = ncls;
    }
    if (nat) {
        c->attrs = b_alloc(p->a, sizeof(struct b_selattr) * (size_t)nat);
        if (!c->attrs) { p->bad = 1; return 0; }
        memcpy(c->attrs, at, sizeof(struct b_selattr) * (size_t)nat);
        c->nattrs = nat;
    }
    (void)allow_not;
    return 1;
}

/* one complex selector, up to ',' or the end */
static int parse_complex(struct sp *p, struct b_sel *out)
{
    struct b_cmp tmp[16];
    int n = 0;
    p->spec = 0;
    sp_ws(p);
    char comb = 0;
    for (;;) {
        if (n >= 16) return 0;
        if (!parse_compound(p, &tmp[n], 1) || p->bad) return 0;
        tmp[n].comb = (uint8_t)comb;
        n++;
        size_t save = p->i;
        sp_ws(p);
        if (p->i >= p->n || p->s[p->i] == ',') break;
        char ch = p->s[p->i];
        if (ch == '>' || ch == '+' || ch == '~') { comb = ch; p->i++; sp_ws(p); }
        else if (p->i > save) comb = ' ';
        else return 0;
    }
    out->c = b_alloc(p->a, sizeof(struct b_cmp) * (size_t)n);
    if (!out->c) return 0;
    memcpy(out->c, tmp, sizeof(struct b_cmp) * (size_t)n);
    for (int i = 0; i < n - 1; i++) if (out->c[i].pel) out->c[i].pseudo |= PS_NEVER;      /* a pseudo-element can only end a selector */
    out->n = n;
    out->spec = p->spec;
    return 1;
}

/* ---- matching ---------------------------------------------------------------------------------------------- */
static const struct b_node *prev_el(const struct b_node *n) { do n = n->prev; while (n && (n->type != B_NODE_ELEMENT || n->synth)); return n; }       /* generated boxes are not siblings */
static const struct b_node *next_el(const struct b_node *n) { do n = n->next; while (n && (n->type != B_NODE_ELEMENT || n->synth)); return n; }
static int has_kids(const struct b_node *n) { for (const struct b_node *k = n->first; k; k = k->next) if (!k->synth) return 1; return 0; }
static const struct b_cmp *pel_ok;                         /* the subject compound that may carry a ::before / ::after in the match in progress */

static int has_class(const char *attr, const char *cls)
{
    size_t cl = strlen(cls);
    const char *p = attr;
    while (*p) {
        while (*p && b_isspace((unsigned char)*p)) p++;
        const char *s = p;
        while (*p && !b_isspace((unsigned char)*p)) p++;
        if ((size_t)(p - s) == cl && !memcmp(s, cls, cl)) return 1;
    }
    return 0;
}

static int attr_match(const struct b_selattr *a, const struct b_node *n)
{
    const char *v = b_attr(n, a->name);
    if (!v) return 0;
    size_t vl = strlen(v), al = strlen(a->value);
    switch (a->op) {
    case A_EXISTS: return 1;
    case A_EQ: return !strcmp(v, a->value);
    case A_INCLUDES: return al && has_class(v, a->value);
    case A_DASH: return !strncmp(v, a->value, al) && (v[al] == 0 || v[al] == '-');
    case A_PREFIX: return al && !strncmp(v, a->value, al);
    case A_SUFFIX: return al && vl >= al && !strcmp(v + vl - al, a->value);
    case A_SUBSTR: return al && strstr(v, a->value) != 0;
    }
    return 0;
}

static int nth_match(const struct b_cmp *c, const struct b_node *n)
{
    int idx = 1;
    for (const struct b_node *s = prev_el(n); s; s = prev_el(s)) if (c->has_nth == 1 || !strcmp(s->name, n->name)) idx++;
    int a = c->nth_a, b = c->nth_b;
    if (a == 0) return idx == b;
    int d = idx - b;
    return d % a == 0 && d / a >= 0;
}

static int cmp_match(const struct b_cmp *c, const struct b_node *n, const struct b_node *hover)
{
    if (n->type != B_NODE_ELEMENT) return 0;
    if (c->pseudo & PS_NEVER) return 0;
    if (c->pel && c != pel_ok) return 0;
    if (c->tag && strcmp(c->tag, n->name)) return 0;
    if (c->id) { const char *i = b_attr(n, "id"); if (!i || strcmp(i, c->id)) return 0; }
    if (c->nclasses) {
        const char *cl = b_attr(n, "class");
        if (!cl) return 0;
        for (int i = 0; i < c->nclasses; i++) if (!has_class(cl, c->classes[i])) return 0;
    }
    for (int i = 0; i < c->nattrs; i++) if (!attr_match(&c->attrs[i], n)) return 0;
    uint16_t ps = c->pseudo;
    if (ps & PS_FIRST_CHILD) { if (prev_el(n)) return 0; }
    if (ps & PS_LAST_CHILD) { if (next_el(n)) return 0; }
    if (ps & PS_ONLY_CHILD) { if (prev_el(n) || next_el(n)) return 0; }
    if (ps & PS_FIRST_OF_TYPE) { for (const struct b_node *s = prev_el(n); s; s = prev_el(s)) if (!strcmp(s->name, n->name)) return 0; }
    if (ps & PS_LAST_OF_TYPE) { for (const struct b_node *s = next_el(n); s; s = next_el(s)) if (!strcmp(s->name, n->name)) return 0; }
    if (ps & PS_HOVER) { int ok = 0; for (const struct b_node *h = hover; h; h = h->parent) if (h == n) { ok = 1; break; } if (!ok) return 0; }
    if (ps & PS_LINK) { if (!(n->tag == B_T_a || n->tag == B_T_area) || !b_attr(n, "href")) return 0; }
    if (ps & PS_ROOT) { if (!n->parent || n->parent->type != B_NODE_DOC) return 0; }
    if (ps & PS_EMPTY) { if (has_kids(n)) return 0; }
    if (ps & PS_CHECKED) { if (!b_attr(n, "checked")) return 0; }
    if (c->has_nth && !nth_match(c, n)) return 0;
    for (const struct b_alt *al = c->alts; al; al = al->next) {
        int any = 0;
        for (int i = 0; i < al->n && !any; i++) any = cmp_match(&al->c[i], n, hover);
        if (any == al->neg) return 0;                                     /* :is needs one to match, :not none */
    }
    return 1;
}

static int match_from(const struct b_sel *s, int idx, const struct b_node *n, const struct b_node *hover)
{
    if (!cmp_match(&s->c[idx], n, hover)) return 0;
    if (idx == 0) return 1;
    switch (s->c[idx].comb) {
    case '>': { const struct b_node *p = n->parent; return p && p->type == B_NODE_ELEMENT && match_from(s, idx - 1, p, hover); }
    case '+': { const struct b_node *p = prev_el(n); return p && match_from(s, idx - 1, p, hover); }
    case '~': for (const struct b_node *p = prev_el(n); p; p = prev_el(p)) if (match_from(s, idx - 1, p, hover)) return 1; return 0;
    default:  for (const struct b_node *p = n->parent; p && p->type == B_NODE_ELEMENT; p = p->parent) if (match_from(s, idx - 1, p, hover)) return 1; return 0;
    }
}

int b_sel_match(const struct b_sel *sel, const struct b_node *n, const struct b_node *hover)
{
    return match_from(sel, sel->n - 1, n, hover);
}

int b_sel_match_pseudo(const struct b_sel *sel, const struct b_node *n, const struct b_node *hover)
{
    pel_ok = &sel->c[sel->n - 1];
    int r = match_from(sel, sel->n - 1, n, hover);
    pel_ok = 0;
    return r;
}

/* ---- rules and at-rules ------------------------------------------------------------------------------------ */
void b_sheet_init(struct b_sheet *s, struct b_arena *a, int viewport_w)
{
    memset(s, 0, sizeof *s);
    s->arena = a;
    s->viewport_w = viewport_w;
}

static void add_rule(struct b_sheet *s, const struct b_sel *sel, struct b_decl *decls, int origin)
{
    if (s->nrules == s->cap) {
        int nc = s->cap ? s->cap * 2 : 128;
        struct b_rule **nr = b_alloc(s->arena, sizeof(*nr) * (size_t)nc);
        if (!nr) return;
        if (s->nrules) memcpy(nr, s->rules, sizeof(*nr) * (size_t)s->nrules);
        s->rules = nr;                                                     /* the old array stays in the arena until it is freed */
        s->cap = nc;
    }
    struct b_rule *r = b_alloc(s->arena, sizeof *r);
    if (!r) return;
    r->sel = *sel;
    r->decls = decls;
    r->order = s->next_order++;
    r->origin = (uint8_t)origin;
    s->rules[s->nrules++] = r;
    s->indexed = 0;
}

static size_t skip_block(const char *s, size_t i, size_t n)                 /* i at '{'; returns index after the matching '}' */
{
    int d = 0;
    while (i < n) {
        char c = s[i];
        if (c == '"' || c == '\'') { i++; while (i < n && s[i] != c) { if (s[i] == '\\') i++; i++; } }
        else if (c == '/' && i + 1 < n && s[i + 1] == '*') { i += 2; while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++; i++; }
        else if (c == '{') d++;
        else if (c == '}') { d--; if (d <= 0) return i + 1; }
        i++;
    }
    return n;
}

/* a length in px (em/rem = 16) at q; *ok = 0 when there is none */
static long long mq_len(const char *q, const char *e, int *ok)
{
    struct tok t;
    struct b_val bv;
    while (q < e && b_isspace((unsigned char)*q)) q++;
    tok_next(&q, e, &t);
    *ok = t.kind == T_NUM && tok_len(&t, &bv, 1);
    return *ok ? (bv.kind == V_EM || bv.kind == V_REM ? bv.n * 16 / V_FP : bv.n / V_FP) : 0;
}

/* viewport width (h = 0) or height (h = 1) <op> v; op bits 1 '<', 2 '=', 4 '>'. Notes where the answer flips so a resize can tell. */
static int mq_dim(struct b_sheet *sh, int h, int op, long long v)
{
    int *bp = h ? sh->bph : sh->bp, *nbp = h ? &sh->nbph : &sh->nbp, d = h ? sh->viewport_h : sh->viewport_w;
    int lo = op == 1 || op == 6 || op == 2, hi = op == 3 || op == 4 || op == 2;      /* flips at v ('<', '>=') and / or v + 1 ('<=', '>') */
    if (lo && *nbp < 16) bp[(*nbp)++] = (int)v;
    if (hi && *nbp < 16) bp[(*nbp)++] = (int)v + 1;
    return ((op & 1) && d < v) || ((op & 2) && d == v) || ((op & 4) && d > v);
}

static int media_feature(struct b_sheet *sh, const char *f, size_t n)
{
    const char *e = f + n;
    while (f < e && b_isspace((unsigned char)*f)) f++;
    while (e > f && b_isspace((unsigned char)e[-1])) e--;
    n = (size_t)(e - f);
    const char *colon = memchr(f, ':', n);
    int ok;
    /* range syntax: (width >= 600px), (400px < width), (400px <= width < 900px) */
    const char *pc[3], *pe[3];
    int ops[2], np = 0, no = 0;
    pc[0] = f;
    for (const char *q = f; q < e && !colon; ) {
        if (*q != '<' && *q != '>' && *q != '=') { q++; continue; }
        const char *q0 = q;
        int op = 0;
        while (q < e && (*q == '<' || *q == '>' || *q == '=')) { op |= *q == '<' ? 1 : *q == '>' ? 4 : 2; q++; }
        if (no == 2) return 0;
        pe[np] = q0; ops[no++] = op; np++; pc[np] = q;
    }
    if (no) {
        pe[np] = e;
        int dimh = -1, res = 1;
        for (int k = 0; k <= np; k++) {
            const char *a = pc[k], *b = pe[k];
            while (a < b && b_isspace((unsigned char)*a)) a++;
            while (b > a && b_isspace((unsigned char)b[-1])) b--;
            if (b - a == 5 && b_strneq_ci(a, "width", 5)) dimh = k * 2 + 0;
            else if (b - a == 6 && b_strneq_ci(a, "height", 6)) dimh = k * 2 + 1;
        }
        if (dimh < 0) return 0;
        int k = dimh / 2, h = dimh & 1;
        if (k > 0) {                                                    /* value op name */
            long long v = mq_len(pc[k - 1], pe[k - 1], &ok);
            int op = ops[k - 1], fl = ((op & 1) ? 4 : 0) | (op & 2) | ((op & 4) ? 1 : 0);
            if (!ok) return 0;
            res = mq_dim(sh, h, fl, v);
        }
        if (k < np) {                                                   /* name op value */
            long long v = mq_len(pc[k + 1], pe[k + 1], &ok);
            if (!ok) return 0;
            res = res && mq_dim(sh, h, ops[k], v);
        }
        return res;
    }
    size_t nl = colon ? (size_t)(colon - f) : n;
    while (nl && b_isspace((unsigned char)f[nl - 1])) nl--;
    long long v = 0;
    int have = 0;
    if (colon) v = mq_len(colon + 1, e, &have);
    if (nl == 9 && b_strneq_ci(f, "max-width", 9)) return mq_dim(sh, 0, 3, v);
    if (nl == 9 && b_strneq_ci(f, "min-width", 9)) return mq_dim(sh, 0, 6, v);
    if (nl == 10 && b_strneq_ci(f, "max-height", 10)) return mq_dim(sh, 1, 3, v);
    if (nl == 10 && b_strneq_ci(f, "min-height", 10)) return mq_dim(sh, 1, 6, v);
    if (nl == 5 && b_strneq_ci(f, "width", 5) && have) return mq_dim(sh, 0, 2, v);
    if (nl == 6 && b_strneq_ci(f, "height", 6) && have) return mq_dim(sh, 1, 2, v);
    if (nl == 5 && b_strneq_ci(f, "hover", 5)) return 1;
    if (nl == 9 && b_strneq_ci(f, "any-hover", 9)) return 1;
    if (nl == 7 && b_strneq_ci(f, "pointer", 7)) return 1;
    if (nl == 11 && b_strneq_ci(f, "orientation", 11)) return colon && strstr(colon, sh->viewport_h > sh->viewport_w ? "portrait" : "landscape") != 0;
    if (nl == 5 && b_strneq_ci(f, "color", 5)) return 1;
    if (nl == 19 && b_strneq_ci(f, "prefers-color-scheme", 19)) return colon && strstr(colon, "light") != 0;
    if (nl == 21 && b_strneq_ci(f, "prefers-reduced-motion", 21)) return colon && strstr(colon, "no-preference") != 0;
    return 0;
}

static int media_matches(struct b_sheet *sh, const char *q, size_t n)
{
    /* comma separated media queries: any may match */
    size_t i = 0;
    while (i <= n) {
        size_t e = i;
        int depth = 0;
        while (e < n && !(q[e] == ',' && depth == 0)) { if (q[e] == '(') depth++; else if (q[e] == ')') depth--; e++; }
        const char *s = q + i;
        size_t l = e - i;
        int neg = 0, ok = 1, saw_type = 0, has_or = 0, any = 0;
        size_t k = 0;
        while (k < l) {
            while (k < l && b_isspace((unsigned char)s[k])) k++;
            if (k >= l) break;
            if (s[k] == '(') {
                size_t st = k + 1;
                int d = 1;
                k++;
                while (k < l && d) { if (s[k] == '(') d++; else if (s[k] == ')') d--; k++; }
                if (media_feature(sh, s + st, d ? k - st : k - 1 - st)) any = 1; else ok = 0;      /* d != 0: no closing parenthesis */
                continue;
            }
            size_t ws = k;
            while (k < l && !b_isspace((unsigned char)s[k]) && s[k] != '(') k++;
            size_t wl = k - ws;
            if (wl == 3 && b_strneq_ci(s + ws, "not", 3)) neg = 1;
            else if (wl == 4 && b_strneq_ci(s + ws, "only", 4)) { }
            else if (wl == 3 && b_strneq_ci(s + ws, "and", 3)) { }
            else if (wl == 2 && b_strneq_ci(s + ws, "or", 2)) has_or = 1;
            else if (wl == 6 && b_strneq_ci(s + ws, "screen", 6)) saw_type = 1;
            else if (wl == 3 && b_strneq_ci(s + ws, "all", 3)) saw_type = 1;
            else if (wl) { ok = 0; saw_type = 1; }                          /* print, speech, tv ... */
        }
        (void)saw_type;
        if (has_or) ok = any;                                              /* (a) or (b): any group will do */
        if (l && (neg ? !ok : ok)) return 1;
        if (!l) return 1;                                                   /* @media {} */
        i = e + 1;
    }
    return 0;
}

static void parse_rules(struct b_sheet *sh, const char *s, size_t i, size_t n, int origin, int depth)
{
    while (i < n) {
        while (i < n && (b_isspace((unsigned char)s[i]))) i++;
        if (i >= n) break;
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') { i += 2; while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++; i += 2; continue; }
        if (s[i] == '<' && i + 3 < n && !memcmp(s + i, "<!--", 4)) { i += 4; continue; }
        if (s[i] == '-' && i + 2 < n && !memcmp(s + i, "-->", 3)) { i += 3; continue; }
        if (s[i] == '}') { i++; continue; }
        if (s[i] == '@') {
            size_t ns = i + 1;
            size_t k = ns;
            while (k < n && (b_isalnum((unsigned char)s[k]) || s[k] == '-')) k++;
            size_t nl = k - ns;
            size_t pe = k;
            while (pe < n && s[pe] != '{' && s[pe] != ';') {
                if (s[pe] == '"' || s[pe] == '\'') { char q = s[pe++]; while (pe < n && s[pe] != q) pe++; }
                pe++;
            }
            if (pe >= n) return;
            if (s[pe] == ';') { i = pe + 1; continue; }                   /* @import, @charset, @namespace: ignored */
            size_t be = skip_block(s, pe, n);
            if (depth < 4 && ((nl == 5 && b_strneq_ci(s + ns, "media", 5)) || (nl == 8 && b_strneq_ci(s + ns, "supports", 8)) || (nl == 5 && b_strneq_ci(s + ns, "layer", 5)))) {
                int ok = 1;
                if (nl == 5 && s[ns + 1] == 'e') ok = media_matches(sh, s + k, pe - k);
                if (nl == 8) ok = !(pe - k > 4 && strstr(s + k, "not ") && (size_t)(strstr(s + k, "not ") - (s + k)) < pe - k);
                if (ok) parse_rules(sh, s, pe + 1, be > 0 ? be - 1 : be, origin, depth + 1);
            }
            i = be;
            continue;
        }
        /* a style rule: selectors up to '{' */
        size_t ss = i;
        while (i < n && s[i] != '{') {
            if (s[i] == '"' || s[i] == '\'') { char q = s[i++]; while (i < n && s[i] != q) i++; }
            else if (s[i] == '[') { while (i < n && s[i] != ']') i++; }
            if (s[i] == ';') break;
            i++;
        }
        if (i >= n) return;
        if (s[i] == ';') { i++; continue; }
        size_t se = i;
        size_t be = skip_block(s, i, n);
        struct sp p = { s + ss, 0, se - ss, sh->arena, 0, 0 };
        struct b_sel sels[128];
        int nsel = 0, bad = 0;
        for (;;) {
            struct b_sel sel;
            p.bad = 0;
            if (!parse_complex(&p, &sel)) { bad = 1; break; }
            if (nsel < 128) sels[nsel++] = sel;
            sp_ws(&p);
            if (p.i >= p.n) break;
            if (p.s[p.i] == ',') { p.i++; continue; }
            bad = 1;
            break;
        }
        if (!bad && nsel) {
            struct dctx c = { sh->arena, 0, 0, 0, sh->base };
            c.tail = &c.head;
            parse_decl_block(&c, s + se + 1, be - se - 2 > 0 && be - se >= 2 ? be - se - 2 : 0, 0);
            for (int k = 0; k < nsel; k++) add_rule(sh, &sels[k], c.head, origin);
        }
        i = be;
    }
}

void b_css_parse(struct b_sheet *s, const char *css, size_t len, int origin)
{
    parse_rules(s, css, 0, len, origin, 0);
}

/* ---- index ------------------------------------------------------------------------------------------------- */
#define NB 128
static uint32_t hash_str(const char *s)
{
    uint32_t h = 5381;
    while (*s) h = h * 33 + (uint32_t)b_lower((unsigned char)*s++);
    return h;
}

void b_sheet_index(struct b_sheet *s)
{
    if (s->indexed) return;
    if (!s->by_id) {
        s->by_id = b_alloc(s->arena, sizeof(struct b_rule *) * NB);
        s->by_class = b_alloc(s->arena, sizeof(struct b_rule *) * NB);
        s->by_tag = b_alloc(s->arena, sizeof(struct b_rule *) * NB);
        s->nbuckets = NB;
    } else {
        memset(s->by_id, 0, sizeof(struct b_rule *) * NB);
        memset(s->by_class, 0, sizeof(struct b_rule *) * NB);
        memset(s->by_tag, 0, sizeof(struct b_rule *) * NB);
    }
    s->universal = 0;
    s->pseudo = 0;
    if (!s->by_id || !s->by_class || !s->by_tag) return;
    for (int i = s->nrules - 1; i >= 0; i--) {                                 /* iterate backwards so buckets keep source order */
        struct b_rule *r = s->rules[i];
        const struct b_cmp *subj = &r->sel.c[r->sel.n - 1];
        struct b_rule **head;
        if (subj->pel) head = &s->pseudo;
        else if (subj->id) head = &s->by_id[hash_str(subj->id) % NB];
        else if (subj->nclasses) head = &s->by_class[hash_str(subj->classes[0]) % NB];
        else if (subj->tag) head = &s->by_tag[hash_str(subj->tag) % NB];
        else head = &s->universal;
        r->bucket_next = *head;
        *head = r;
    }
    s->indexed = 1;
}
