/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "html.h"
#include <string.h>

#define MAX_DEPTH 200
#define MAX_NODES 60000

/* ---- tag table --------------------------------------------------------------------------------------------- */
static const char *const tag_names[] = {
    "",
#define X(n) #n,
    B_TAGS(X)
#undef X
};

const char *b_tag_name(int tag) { return tag >= 0 && tag < B_T_COUNT ? tag_names[tag] : ""; }

int b_tag_by_name(const char *name)
{
    int lo = 1, hi = B_T_COUNT - 1;                          /* the X list is sorted */
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = strcmp(name, tag_names[mid]);
        if (!c) return mid;
        if (c < 0) hi = mid - 1; else lo = mid + 1;
    }
    return B_T_OTHER;
}

static int is_void(int t)
{
    switch (t) {
    case B_T_area: case B_T_base: case B_T_br: case B_T_col: case B_T_embed: case B_T_frame: case B_T_hr: case B_T_img:
    case B_T_input: case B_T_link: case B_T_meta: case B_T_param: case B_T_source: case B_T_track: case B_T_wbr:
        return 1;
    }
    return 0;
}

static int closes_p(int t)
{
    switch (t) {
    case B_T_address: case B_T_article: case B_T_aside: case B_T_blockquote: case B_T_center: case B_T_details: case B_T_dialog:
    case B_T_dir: case B_T_div: case B_T_dl: case B_T_fieldset: case B_T_figcaption: case B_T_figure: case B_T_footer:
    case B_T_form: case B_T_h1: case B_T_h2: case B_T_h3: case B_T_h4: case B_T_h5: case B_T_h6: case B_T_header: case B_T_hgroup:
    case B_T_hr: case B_T_main: case B_T_menu: case B_T_nav: case B_T_ol: case B_T_p: case B_T_pre: case B_T_section:
    case B_T_summary: case B_T_table: case B_T_ul: case B_T_li: case B_T_dd: case B_T_dt: case B_T_xmp:
        return 1;
    }
    return 0;
}

static int is_heading(int t) { return t >= B_T_h1 && t <= B_T_h6; }

/* elements that stop the search for an open element of the same family */
static int is_scope_barrier(int t)
{
    switch (t) {
    case B_T_html: case B_T_table: case B_T_td: case B_T_th: case B_T_caption: case B_T_object: case B_T_template: case B_T_button:
        return 1;
    }
    return 0;
}

/* ---- UTF-8 / charsets -------------------------------------------------------------------------------------- */
int b_utf8_encode(uint32_t cp, char *o)
{
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | cp >> 6); o[1] = (char)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) { o[0] = (char)(0xE0 | cp >> 12); o[1] = (char)(0x80 | (cp >> 6 & 63)); o[2] = (char)(0x80 | (cp & 63)); return 3; }
    o[0] = (char)(0xF0 | cp >> 18); o[1] = (char)(0x80 | (cp >> 12 & 63)); o[2] = (char)(0x80 | (cp >> 6 & 63)); o[3] = (char)(0x80 | (cp & 63));
    return 4;
}

int b_utf8_valid(const uint8_t *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        if (c < 0x80) { i++; continue; }
        int len = c >= 0xF0 && c < 0xF5 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 ? 2 : 0;
        if (c >= 0xF5 || !len || i + (size_t)len > n) return 0;
        for (int k = 1; k < len; k++) if ((s[i + k] & 0xC0) != 0x80) return 0;
        if (len == 3 && c == 0xE0 && s[i + 1] < 0xA0) return 0;
        if (len == 3 && c == 0xED && s[i + 1] >= 0xA0) return 0;
        if (len == 4 && c == 0xF0 && s[i + 1] < 0x90) return 0;
        if (len == 4 && c == 0xF4 && s[i + 1] >= 0x90) return 0;
        i += (size_t)len;
    }
    return 1;
}

static const uint16_t cp1252[32] = {                         /* 0x80..0x9F */
    0x20AC, 0x81, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x8D, 0x017D, 0x8F,
    0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x9D, 0x017E, 0x0178 };

static char *latin1_to_utf8(struct b_arena *a, const uint8_t *s, size_t n, size_t *outn)
{
    char *o = b_alloc(a, n * 3 + 1);
    if (!o) return 0;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t cp = s[i];
        if (cp >= 0x80 && cp < 0xA0) cp = cp1252[cp - 0x80];
        k += (size_t)b_utf8_encode(cp, o + k);
    }
    o[k] = 0;
    *outn = k;
    return o;
}

/* ---- entities ---------------------------------------------------------------------------------------------- */
static const char *const latin1_names[96] = {            /* U+00A0 .. U+00FF */
    "nbsp", "iexcl", "cent", "pound", "curren", "yen", "brvbar", "sect", "uml", "copy", "ordf", "laquo", "not", "shy", "reg", "macr",
    "deg", "plusmn", "sup2", "sup3", "acute", "micro", "para", "middot", "cedil", "sup1", "ordm", "raquo", "frac14", "frac12", "frac34", "iquest",
    "Agrave", "Aacute", "Acirc", "Atilde", "Auml", "Aring", "AElig", "Ccedil", "Egrave", "Eacute", "Ecirc", "Euml", "Igrave", "Iacute", "Icirc", "Iuml",
    "ETH", "Ntilde", "Ograve", "Oacute", "Ocirc", "Otilde", "Ouml", "times", "Oslash", "Ugrave", "Uacute", "Ucirc", "Uuml", "Yacute", "THORN", "szlig",
    "agrave", "aacute", "acirc", "atilde", "auml", "aring", "aelig", "ccedil", "egrave", "eacute", "ecirc", "euml", "igrave", "iacute", "icirc", "iuml",
    "eth", "ntilde", "ograve", "oacute", "ocirc", "otilde", "ouml", "divide", "oslash", "ugrave", "uacute", "ucirc", "uuml", "yacute", "thorn", "yuml" };

static const struct { const char *n; uint16_t cp; } ent_extra[] = {
    { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' },
    { "ndash", 0x2013 }, { "mdash", 0x2014 }, { "lsquo", 0x2018 }, { "rsquo", 0x2019 }, { "sbquo", 0x201A }, { "ldquo", 0x201C },
    { "rdquo", 0x201D }, { "bdquo", 0x201E }, { "dagger", 0x2020 }, { "Dagger", 0x2021 }, { "bull", 0x2022 }, { "hellip", 0x2026 },
    { "permil", 0x2030 }, { "prime", 0x2032 }, { "Prime", 0x2033 }, { "lsaquo", 0x2039 }, { "rsaquo", 0x203A }, { "euro", 0x20AC },
    { "trade", 0x2122 }, { "larr", 0x2190 }, { "uarr", 0x2191 }, { "rarr", 0x2192 }, { "darr", 0x2193 }, { "harr", 0x2194 },
    { "lArr", 0x21D0 }, { "uArr", 0x21D1 }, { "rArr", 0x21D2 }, { "dArr", 0x21D3 }, { "hArr", 0x21D4 },
    { "forall", 0x2200 }, { "part", 0x2202 }, { "exist", 0x2203 }, { "empty", 0x2205 }, { "nabla", 0x2207 }, { "isin", 0x2208 },
    { "notin", 0x2209 }, { "ni", 0x220B }, { "prod", 0x220F }, { "sum", 0x2211 }, { "minus", 0x2212 }, { "lowast", 0x2217 },
    { "radic", 0x221A }, { "prop", 0x221D }, { "infin", 0x221E }, { "ang", 0x2220 }, { "and", 0x2227 }, { "or", 0x2228 },
    { "cap", 0x2229 }, { "cup", 0x222A }, { "int", 0x222B }, { "there4", 0x2234 }, { "sim", 0x223C }, { "cong", 0x2245 },
    { "asymp", 0x2248 }, { "ne", 0x2260 }, { "equiv", 0x2261 }, { "le", 0x2264 }, { "ge", 0x2265 }, { "sub", 0x2282 },
    { "sup", 0x2283 }, { "nsub", 0x2284 }, { "sube", 0x2286 }, { "supe", 0x2287 }, { "oplus", 0x2295 }, { "otimes", 0x2297 },
    { "perp", 0x22A5 }, { "sdot", 0x22C5 }, { "lceil", 0x2308 }, { "rceil", 0x2309 }, { "lfloor", 0x230A }, { "rfloor", 0x230B },
    { "loz", 0x25CA }, { "spades", 0x2660 }, { "clubs", 0x2663 }, { "hearts", 0x2665 }, { "diams", 0x2666 },
    { "ensp", 0x2002 }, { "emsp", 0x2003 }, { "thinsp", 0x2009 }, { "zwnj", 0x200C }, { "zwj", 0x200D }, { "lrm", 0x200E }, { "rlm", 0x200F },
    { "OElig", 0x152 }, { "oelig", 0x153 }, { "Scaron", 0x160 }, { "scaron", 0x161 }, { "Yuml", 0x178 }, { "fnof", 0x192 },
    { "circ", 0x2C6 }, { "tilde", 0x2DC },
    { "Alpha", 0x391 }, { "Beta", 0x392 }, { "Gamma", 0x393 }, { "Delta", 0x394 }, { "Epsilon", 0x395 }, { "Zeta", 0x396 },
    { "Eta", 0x397 }, { "Theta", 0x398 }, { "Iota", 0x399 }, { "Kappa", 0x39A }, { "Lambda", 0x39B }, { "Mu", 0x39C },
    { "Nu", 0x39D }, { "Xi", 0x39E }, { "Omicron", 0x39F }, { "Pi", 0x3A0 }, { "Rho", 0x3A1 }, { "Sigma", 0x3A3 },
    { "Tau", 0x3A4 }, { "Upsilon", 0x3A5 }, { "Phi", 0x3A6 }, { "Chi", 0x3A7 }, { "Psi", 0x3A8 }, { "Omega", 0x3A9 },
    { "alpha", 0x3B1 }, { "beta", 0x3B2 }, { "gamma", 0x3B3 }, { "delta", 0x3B4 }, { "epsilon", 0x3B5 }, { "zeta", 0x3B6 },
    { "eta", 0x3B7 }, { "theta", 0x3B8 }, { "iota", 0x3B9 }, { "kappa", 0x3BA }, { "lambda", 0x3BB }, { "mu", 0x3BC },
    { "nu", 0x3BD }, { "xi", 0x3BE }, { "omicron", 0x3BF }, { "pi", 0x3C0 }, { "rho", 0x3C1 }, { "sigmaf", 0x3C2 },
    { "sigma", 0x3C3 }, { "tau", 0x3C4 }, { "upsilon", 0x3C5 }, { "phi", 0x3C6 }, { "chi", 0x3C7 }, { "psi", 0x3C8 }, { "omega", 0x3C9 },
    { "check", 0x2713 }, { "star", 0x2606 }, { "starf", 0x2605 }, { "phone", 0x260E }, { "hearts", 0x2665 },
};

static int ent_lookup(const char *name, size_t n, uint32_t *cp)
{
    if (n == 0 || n > 10) return 0;
    for (int i = 0; i < 96; i++)
        if (strlen(latin1_names[i]) == n && !memcmp(latin1_names[i], name, n)) { *cp = 0xA0 + (uint32_t)i; return 1; }
    for (size_t i = 0; i < sizeof ent_extra / sizeof ent_extra[0]; i++)
        if (strlen(ent_extra[i].n) == n && !memcmp(ent_extra[i].n, name, n)) { *cp = ent_extra[i].cp; return 1; }
    return 0;
}

/* names that also work without the closing semicolon in text */
static int legacy_entity(const char *name, size_t n)
{
    static const char *const l[] = { "amp", "lt", "gt", "quot", "nbsp", "copy", "reg" };
    for (size_t i = 0; i < sizeof l / sizeof l[0]; i++) if (strlen(l[i]) == n && !memcmp(l[i], name, n)) return 1;
    return 0;
}

size_t b_decode_entities(const char *s, size_t n, char *out, int in_attr)
{
    size_t o = 0;
    for (size_t i = 0; i < n;) {
        if (s[i] != '&' || i + 1 >= n) { out[o++] = s[i++]; continue; }
        size_t j = i + 1;
        uint32_t cp = 0;
        if (s[j] == '#') {
            j++;
            int hex = j < n && (s[j] == 'x' || s[j] == 'X');
            if (hex) j++;
            size_t d0 = j;
            uint32_t v = 0;
            while (j < n && (hex ? (b_isdigit(s[j]) || (b_lower(s[j]) >= 'a' && b_lower(s[j]) <= 'f')) : b_isdigit(s[j]))) {
                int dv = b_isdigit(s[j]) ? s[j] - '0' : b_lower(s[j]) - 'a' + 10;
                if (v < 0x110000) v = v * (hex ? 16u : 10u) + (uint32_t)dv;
                j++;
            }
            if (j == d0) { out[o++] = s[i++]; continue; }
            if (j < n && s[j] == ';') j++;
            if (v == 0 || v > 0x10FFFF) v = 0xFFFD;
            if (v >= 0x80 && v < 0xA0) v = cp1252[v - 0x80];
            o += (size_t)b_utf8_encode(v, out + o);
            i = j;
            continue;
        }
        size_t k = j;
        while (k < n && b_isalnum((unsigned char)s[k]) && k - j < 10) k++;
        int semi = k < n && s[k] == ';';
        int ok = ent_lookup(s + j, k - j, &cp);
        if (ok && !semi) {
            if (!legacy_entity(s + j, k - j) || (in_attr && k < n && (s[k] == '=' || b_isalnum((unsigned char)s[k])))) ok = 0;
        }
        if (!ok && !in_attr && !semi) {                                    /* legacy names also match as a prefix: &ampx -> &x */
            for (size_t l = (k - j < 6 ? k - j : 6); l >= 2; l--)
                if (legacy_entity(s + j, l) && ent_lookup(s + j, l, &cp)) { ok = 1; k = j + l; break; }
        }
        if (!ok) { out[o++] = s[i++]; continue; }
        o += (size_t)b_utf8_encode(cp, out + o);
        i = k + (semi ? 1 : 0);
    }
    out[o] = 0;
    return o;
}

/* ---- DOM helpers ------------------------------------------------------------------------------------------- */
const char *b_attr(const struct b_node *n, const char *name)
{
    for (const struct b_attr *a = n->attrs; a; a = a->next) if (!strcmp(a->name, name)) return a->value;
    return 0;
}

size_t b_text_content(const struct b_node *n, char *buf, size_t cap)
{
    size_t len = 0;
    const struct b_node *c = n;
    if (cap) buf[0] = 0;
    if (n->type == B_NODE_TEXT) {
        for (uint32_t i = 0; i < n->len && len + 1 < cap; i++) buf[len++] = n->text[i];
        if (cap) buf[len] = 0;
        return len;
    }
    for (c = n->first; c && len + 1 < cap;) {
        if (c->type == B_NODE_TEXT) for (uint32_t i = 0; i < c->len && len + 1 < cap; i++) buf[len++] = c->text[i];
        if (c->type == B_NODE_ELEMENT && c->first) { c = c->first; continue; }
        while (c && c != n && !c->next) c = c->parent;
        if (!c || c == n) break;
        c = c->next;
    }
    if (cap) buf[len] = 0;
    return len;
}

/* ---- parser ------------------------------------------------------------------------------------------------ */
struct parser {
    struct b_doc *d;
    struct b_arena *a;
    const char *s;
    size_t n, pos;
    struct b_node *stk[MAX_DEPTH];
    int sp;
    int head_done;
};

static struct b_node *top(struct parser *p) { return p->sp ? p->stk[p->sp - 1] : p->d->root; }

static void append(struct b_node *parent, struct b_node *c)
{
    c->parent = parent;
    c->prev = parent->last;
    if (parent->last) parent->last->next = c; else parent->first = c;
    parent->last = c;
}

static struct b_node *new_node(struct parser *p, int type)
{
    if (p->d->nnodes >= MAX_NODES) { p->d->truncated = 1; return 0; }
    struct b_node *n = b_alloc(p->a, sizeof *n);
    if (!n) { p->d->truncated = 1; return 0; }
    n->type = (uint8_t)type;
    n->id = ++p->d->nnodes;
    return n;
}

static struct b_node *push_element(struct parser *p, const char *name, int tag, struct b_attr *attrs, int do_push)
{
    struct b_node *n = new_node(p, B_NODE_ELEMENT);
    if (!n) return 0;
    n->tag = (uint8_t)tag;
    n->name = tag != B_T_OTHER ? tag_names[tag] : name;
    n->attrs = attrs;
    append(top(p), n);
    if (do_push && p->sp < MAX_DEPTH) p->stk[p->sp++] = n;
    return n;
}

static void add_text(struct parser *p, const char *s, size_t n, int decode)
{
    if (!n) return;
    struct b_node *par = top(p);
    if (par->last && par->last->type == B_NODE_TEXT && decode) {          /* merge adjacent text */
        struct b_node *t = par->last;
        char *m = b_alloc(p->a, t->len + n + 1);
        if (!m) { p->d->truncated = 1; return; }
        memcpy(m, t->text, t->len);
        size_t k = decode ? b_decode_entities(s, n, m + t->len, 0) : (memcpy(m + t->len, s, n), n);
        t->text = m;
        t->len += (uint32_t)k;
        m[t->len] = 0;
        return;
    }
    struct b_node *t = new_node(p, B_NODE_TEXT);
    if (!t) return;
    char *m = b_alloc(p->a, n + 1);
    if (!m) { p->d->truncated = 1; return; }
    t->len = (uint32_t)(decode ? b_decode_entities(s, n, m, 0) : (memcpy(m, s, n), n));
    t->text = m;
    append(par, t);
}

static int in_stack(struct parser *p, int tag)
{
    for (int i = p->sp - 1; i >= 0; i--) {
        if (p->stk[i]->tag == tag) return 1;
        if (is_scope_barrier(p->stk[i]->tag) && p->stk[i]->tag != tag) return 0;
    }
    return 0;
}

static void pop_to(struct parser *p, int tag)                           /* pops through the nearest open `tag` (inclusive) */
{
    for (int i = p->sp - 1; i >= 0; i--)
        if (p->stk[i]->tag == tag) { p->sp = i; return; }
}

static void ensure_body(struct parser *p)
{
    struct b_doc *d = p->d;
    if (d->body) return;
    if (!d->html) { d->html = push_element(p, "html", B_T_html, 0, 1); }
    /* leave the head */
    while (p->sp > 0 && p->stk[p->sp - 1]->tag != B_T_html) p->sp--;
    d->body = push_element(p, "body", B_T_body, 0, 1);
    p->head_done = 1;
}

static void ensure_html(struct parser *p)
{
    if (!p->d->html) p->d->html = push_element(p, "html", B_T_html, 0, 1);
}

static int head_tag(int t)
{
    switch (t) {
    case B_T_title: case B_T_meta: case B_T_link: case B_T_style: case B_T_script: case B_T_base: case B_T_noframes: case B_T_template:
        return 1;
    }
    return 0;
}

static void ensure_head(struct parser *p)
{
    ensure_html(p);
    if (!p->d->head && !p->d->body) {
        p->d->head = push_element(p, "head", B_T_head, 0, 1);
    }
}

/* implied end tags for a start tag */
static void implied_ends(struct parser *p, int tag)
{
    if (closes_p(tag) && in_stack(p, B_T_p)) pop_to(p, B_T_p);
    switch (tag) {
    case B_T_li:
        for (int i = p->sp - 1; i >= 0; i--) {
            int t = p->stk[i]->tag;
            if (t == B_T_li) { p->sp = i; break; }
            if (t == B_T_ul || t == B_T_ol || t == B_T_menu || t == B_T_dir || is_scope_barrier(t) || t == B_T_body) break;
        }
        break;
    case B_T_dd: case B_T_dt:
        for (int i = p->sp - 1; i >= 0; i--) {
            int t = p->stk[i]->tag;
            if (t == B_T_dd || t == B_T_dt) { p->sp = i; break; }
            if (t == B_T_dl || is_scope_barrier(t) || t == B_T_body) break;
        }
        break;
    case B_T_tr:
        for (int i = p->sp - 1; i >= 0; i--) {
            int t = p->stk[i]->tag;
            if (t == B_T_tr) { p->sp = i; break; }
            if (t == B_T_table || t == B_T_tbody || t == B_T_thead || t == B_T_tfoot) break;
        }
        break;
    case B_T_td: case B_T_th:
        for (int i = p->sp - 1; i >= 0; i--) {
            int t = p->stk[i]->tag;
            if (t == B_T_td || t == B_T_th) { p->sp = i; break; }
            if (t == B_T_tr || t == B_T_table) break;
        }
        break;
    case B_T_tbody: case B_T_thead: case B_T_tfoot: case B_T_caption: case B_T_colgroup:
        for (int i = p->sp - 1; i >= 0; i--) {
            int t = p->stk[i]->tag;
            if (t == B_T_tbody || t == B_T_thead || t == B_T_tfoot || t == B_T_caption || t == B_T_colgroup || t == B_T_tr || t == B_T_td || t == B_T_th) { p->sp = i; continue; }
            break;
        }
        break;
    case B_T_option:
        if (p->sp && p->stk[p->sp - 1]->tag == B_T_option) p->sp--;
        break;
    case B_T_optgroup:
        if (p->sp && p->stk[p->sp - 1]->tag == B_T_option) p->sp--;
        if (p->sp && p->stk[p->sp - 1]->tag == B_T_optgroup) p->sp--;
        break;
    case B_T_a:
        if (in_stack(p, B_T_a)) pop_to(p, B_T_a);
        break;
    case B_T_button:
        if (in_stack(p, B_T_button)) pop_to(p, B_T_button);
        break;
    default:
        break;
    }
    if (is_heading(tag) && p->sp && is_heading(p->stk[p->sp - 1]->tag)) p->sp--;
}

static void start_tag(struct parser *p, const char *name, struct b_attr *attrs, int selfclose)
{
    int tag = b_tag_by_name(name);
    struct b_doc *d = p->d;
    if (tag == B_T_html) {
        if (!d->html) d->html = push_element(p, name, tag, attrs, 1);
        return;
    }
    if (tag == B_T_head) { if (!d->head && !d->body) { ensure_html(p); d->head = push_element(p, name, tag, attrs, 1); } return; }
    if (tag == B_T_body) {
        if (!d->body) {
            ensure_html(p);
            while (p->sp > 0 && p->stk[p->sp - 1]->tag != B_T_html) p->sp--;
            d->body = push_element(p, name, tag, attrs, 1);
        }
        return;
    }
    if (!d->body) {
        if (head_tag(tag)) ensure_head(p);
        else if (tag == B_T_frameset) ensure_html(p);
        else ensure_body(p);
    }
    implied_ends(p, tag);
    struct b_node *cur = top(p);
    /* implied table structure */
    if (tag == B_T_tr && cur->tag == B_T_table) { push_element(p, "tbody", B_T_tbody, 0, 1); cur = top(p); }
    if ((tag == B_T_td || tag == B_T_th) && (cur->tag == B_T_table || cur->tag == B_T_tbody || cur->tag == B_T_thead || cur->tag == B_T_tfoot)) {
        if (cur->tag == B_T_table) push_element(p, "tbody", B_T_tbody, 0, 1);
        push_element(p, "tr", B_T_tr, 0, 1);
    }
    int push = !is_void(tag) && !(selfclose && tag == B_T_OTHER);        /* HTML ignores the slash on known non-void elements */
    struct b_node *n = push_element(p, name, tag, attrs, push);
    if (n && selfclose && tag == B_T_OTHER) n->selfclosed = 1;
}

static void end_tag(struct parser *p, const char *name)
{
    int tag = b_tag_by_name(name);
    if (tag == B_T_body || tag == B_T_html) return;                       /* content after </body> still goes into the body */
    if (tag == B_T_br) { start_tag(p, "br", 0, 0); return; }
    if (tag == B_T_p && !in_stack(p, B_T_p)) {
        if (!p->d->body) ensure_body(p);
        push_element(p, "p", B_T_p, 0, 0);
        return;
    }
    if (tag == B_T_head) {
        if (p->sp && p->stk[p->sp - 1]->tag == B_T_head) p->sp--;
        return;
    }
    for (int i = p->sp - 1; i >= 0; i--) {
        struct b_node *n = p->stk[i];
        int match = tag != B_T_OTHER ? n->tag == tag : (n->tag == B_T_OTHER && !strcmp(n->name, name));
        if (match) { p->sp = i; return; }
        if (is_scope_barrier(n->tag)) return;
        if (tag == B_T_li && (n->tag == B_T_ul || n->tag == B_T_ol)) return;
    }
}

static int raw_text_tag(int tag) { return tag == B_T_script || tag == B_T_style || tag == B_T_textarea || tag == B_T_title || tag == B_T_xmp || tag == B_T_noframes; }

static void parse_attrs(struct parser *p, size_t *pos, struct b_attr **out, int *selfclose)
{
    const char *s = p->s;
    size_t i = *pos, n = p->n;
    struct b_attr **tail = out;
    *selfclose = 0;
    while (i < n) {
        while (i < n && (b_isspace((unsigned char)s[i]))) i++;
        if (i >= n) break;
        if (s[i] == '>') { i++; break; }
        if (s[i] == '/') { i++; if (i < n && s[i] == '>') { *selfclose = 1; i++; break; } continue; }
        size_t ns = i;
        while (i < n && !b_isspace((unsigned char)s[i]) && s[i] != '=' && s[i] != '>' && !(s[i] == '/' && i + 1 < n && s[i + 1] == '>')) i++;
        size_t nl = i - ns;
        if (nl == 0) { i++; continue; }                                      /* stray '=' */
        const char *vs = "";
        size_t vl = 0;
        while (i < n && b_isspace((unsigned char)s[i])) i++;
        if (i < n && s[i] == '=') {
            i++;
            while (i < n && b_isspace((unsigned char)s[i])) i++;
            if (i < n && (s[i] == '"' || s[i] == '\'')) {
                char q = s[i++];
                vs = s + i;
                while (i < n && s[i] != q) i++;
                vl = (size_t)(s + i - vs);
                if (i < n) i++;
            } else {
                vs = s + i;
                while (i < n && !b_isspace((unsigned char)s[i]) && s[i] != '>') i++;
                vl = (size_t)(s + i - vs);
            }
        }
        struct b_attr *a = b_alloc(p->a, sizeof *a);
        char *name = b_alloc(p->a, nl + 1), *val = b_alloc(p->a, vl + 1);
        if (!a || !name || !val) { p->d->truncated = 1; break; }
        for (size_t k = 0; k < nl; k++) name[k] = (char)b_lower((unsigned char)s[ns + k]);
        b_decode_entities(vs, vl, val, 1);
        int dup = 0;
        for (struct b_attr *e = *out; e; e = e->next) if (!strcmp(e->name, name)) dup = 1;     /* the first one wins */
        if (!dup) { a->name = name; a->value = val; *tail = a; tail = &a->next; }
    }
    *pos = i;
}

static size_t find_close(const char *s, size_t n, size_t from, const char *name)
{
    size_t nl = strlen(name);
    for (size_t i = from; i + 2 + nl <= n; i++) {
        if (s[i] == '<' && s[i + 1] == '/' && b_strneq_ci(s + i + 2, name, nl) &&
            (i + 2 + nl == n || b_isspace((unsigned char)s[i + 2 + nl]) || s[i + 2 + nl] == '>' || s[i + 2 + nl] == '/')) return i;
    }
    return n;
}

static void parse(struct parser *p)
{
    const char *s = p->s;
    size_t n = p->n;
    while (p->pos < n && !p->d->truncated) {
        size_t i = p->pos;
        if (s[i] == '<' && i + 1 < n) {
            char c = s[i + 1];
            if (b_isalpha((unsigned char)c)) {
                size_t j = i + 1;
                while (j < n && !b_isspace((unsigned char)s[j]) && s[j] != '>' && !(s[j] == '/' && j + 1 < n && s[j + 1] == '>')) j++;
                char name[40];
                size_t nl = j - (i + 1);
                if (nl >= sizeof name) nl = sizeof name - 1;
                for (size_t k = 0; k < nl; k++) name[k] = (char)b_lower((unsigned char)s[i + 1 + k]);
                name[nl] = 0;
                struct b_attr *attrs = 0;
                int sc = 0;
                parse_attrs(p, &j, &attrs, &sc);
                p->pos = j;
                char *nm = name;
                if (b_tag_by_name(name) == B_T_OTHER) nm = b_strdup(p->a, name);
                start_tag(p, nm, attrs, sc);
                int tag = b_tag_by_name(name);
                if (raw_text_tag(tag) && !sc && p->sp && p->stk[p->sp - 1]->tag == tag) {
                    size_t e = find_close(s, n, p->pos, name);
                    if (tag == B_T_script) {
                        if (e - p->pos <= (256u << 10)) add_text(p, s + p->pos, e - p->pos, 0);          /* kept for the JavaScript add-on; huge ones are not */
                    } else {
                        if (tag == B_T_style || tag == B_T_xmp) add_text(p, s + p->pos, e - p->pos, 0);
                        else add_text(p, s + p->pos, e - p->pos, 1);
                    }
                    p->pos = e;
                }
                continue;
            }
            if (c == '/' && i + 2 < n && b_isalpha((unsigned char)s[i + 2])) {
                size_t j = i + 2;
                while (j < n && !b_isspace((unsigned char)s[j]) && s[j] != '>' && s[j] != '/') j++;
                char name[40];
                size_t nl = j - (i + 2);
                if (nl >= sizeof name) nl = sizeof name - 1;
                for (size_t k = 0; k < nl; k++) name[k] = (char)b_lower((unsigned char)s[i + 2 + k]);
                name[nl] = 0;
                while (j < n && s[j] != '>') j++;
                p->pos = j < n ? j + 1 : n;
                if (!p->d->body && !p->d->head && !p->d->html) { /* stray end tag before anything */ }
                else end_tag(p, name);
                continue;
            }
            if (c == '!' && i + 3 < n && s[i + 2] == '-' && s[i + 3] == '-') {
                size_t j = i + 4;
                while (j + 2 < n && !(s[j] == '-' && s[j + 1] == '-' && s[j + 2] == '>')) j++;
                p->pos = j + 2 < n ? j + 3 : n;
                continue;
            }
            if (c == '!' || c == '?' || c == '/') {                          /* doctype, processing instruction, bogus comment */
                size_t j = i + 2;
                while (j < n && s[j] != '>') j++;
                p->pos = j < n ? j + 1 : n;
                continue;
            }
        }
        /* text up to the next '<' that begins markup */
        size_t j = i + 1;
        while (j < n) {
            if (s[j] == '<' && j + 1 < n && (b_isalpha((unsigned char)s[j + 1]) || s[j + 1] == '/' || s[j + 1] == '!' || s[j + 1] == '?')) break;
            j++;
        }
        size_t tl = j - i;
        int ws = 1;
        for (size_t k = i; k < j; k++) if (!b_isspace((unsigned char)s[k])) { ws = 0; break; }
        if (!p->d->body) {
            if (ws) { p->pos = j; continue; }                                 /* whitespace before <body> is dropped */
            struct b_node *cur = top(p);
            if (!(cur->tag == B_T_title)) ensure_body(p);
        }
        add_text(p, s + i, tl, 1);
        p->pos = j;
    }
}

static void find_meta(struct b_doc *d, struct b_node *n)
{
    for (struct b_node *c = n->first; c; c = c->next) {
        if (c->type != B_NODE_ELEMENT) continue;
        if (c->tag == B_T_title && !d->title[0]) {
            char buf[256];
            b_text_content(c, buf, sizeof buf);
            char *p = buf;
            while (b_isspace((unsigned char)*p)) p++;
            size_t l = strlen(p);
            while (l && b_isspace((unsigned char)p[l - 1])) l--;
            char *t = b_strndup(&d->arena, p, l);
            if (t) d->title = t;
        } else if (c->tag == B_T_base && !d->base_href) d->base_href = b_attr(c, "href");
        else if (c->tag == B_T_head || c->tag == B_T_html) find_meta(d, c);
    }
}

static const char *sniff_charset(const uint8_t *data, size_t len, char *buf, size_t cap)
{
    size_t n = len < 2048 ? len : 2048;
    for (size_t i = 0; i + 8 < n; i++) {
        if (data[i] == '<' && b_strneq_ci((const char *)data + i + 1, "meta", 4)) {
            for (size_t j = i; j + 8 < n && data[j] != '>'; j++) {
                if (b_strneq_ci((const char *)data + j, "charset=", 8)) {
                    size_t k = j + 8, o = 0;
                    if (k < n && (data[k] == '"' || data[k] == '\'')) k++;
                    while (k < n && o + 1 < cap && (b_isalnum(data[k]) || data[k] == '-' || data[k] == '_')) buf[o++] = (char)b_lower(data[k++]);
                    buf[o] = 0;
                    return buf;
                }
            }
        }
    }
    return 0;
}

struct b_doc *b_html_parse(const struct b_mem *mem, const uint8_t *data, size_t len, const char *charset_hint, size_t mem_limit)
{
    struct b_arena tmp;
    b_arena_init(&tmp, mem, mem_limit);
    struct b_doc *d = b_alloc(&tmp, sizeof *d);
    if (!d) { b_arena_free(&tmp); return 0; }
    d->arena = tmp;                                                          /* the arena owns d; its chunk list now lives inside d */
    struct b_arena *a = &d->arena;
    d->title = "";
    d->root = b_alloc(a, sizeof *d->root);
    if (!d->root) { struct b_arena dead = *a; b_arena_free(&dead); return 0; }
    d->root->type = B_NODE_DOC;
    d->root->name = "#document";
    /* charset: BOM, header hint, meta sniff, then validity */
    const uint8_t *src = data;
    size_t n = len;
    if (n >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) { src += 3; n -= 3; }
    char cs[32] = "";
    const char *label = charset_hint && *charset_hint ? charset_hint : 0;
    if (!label) label = sniff_charset(src, n, cs, sizeof cs);
    int valid = b_utf8_valid(src, n);
    const char *text;
    size_t tn;
    int latin = label && (strstr(label, "8859") || strstr(label, "latin") || strstr(label, "1252") || b_streq_ci(label, "l1") || b_streq_ci(label, "ascii"));
    if (valid && !latin) {
        char *m = b_alloc(a, n + 1);
        if (!m) { struct b_arena dead = *a; b_arena_free(&dead); return 0; }
        memcpy(m, src, n);
        text = m; tn = n; d->utf8_input = 1;
    } else {
        text = latin1_to_utf8(a, src, n, &tn);
    }
    if (!text) { struct b_arena dead = *a; b_arena_free(&dead); return 0; }
    struct parser *p = b_alloc(a, sizeof *p);
    if (!p) { struct b_arena dead = *a; b_arena_free(&dead); return 0; }
    p->d = d; p->a = a; p->s = text; p->n = tn;
    parse(p);
    if (!d->html) ensure_html(p);
    if (!d->body && !d->truncated) {
        /* a frameset or empty document still gets a body so layout has somewhere to start */
        p->sp = 0;
        p->stk[p->sp++] = d->html;
        ensure_body(p);
    }
    find_meta(d, d->root);
    if (a->oom) d->truncated = 1;
    return d;
}

void b_doc_free(struct b_doc *d)
{
    if (!d) return;
    struct b_arena a = d->arena;                                              /* d lives inside its own arena */
    b_arena_free(&a);
}
