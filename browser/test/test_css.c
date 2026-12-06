/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../css.h"

static struct b_doc *doc;
static struct b_styles st;

static const struct b_style *setup(const char *html, const char *css, const char *id)
{
    if (doc) b_doc_free(doc);
    char buf[8192];
    snprintf(buf, sizeof buf, "<html><head><style>%s</style></head><body>%s</body></html>", css, html);
    doc = b_html_parse(&bt_mem, (const uint8_t *)buf, strlen(buf), 0, 0);
    b_style_document(&st, doc, 800, 600, 0, 0, 0);
    /* find by id */
    const struct b_node *n = doc->root;
    while (n) {
        if (n->type == B_NODE_ELEMENT) { const char *v = b_attr(n, "id"); if (v && !strcmp(v, id)) return n->style; }
        if (n->first) { n = n->first; continue; }
        while (n && !n->next) n = n->parent;
        if (!n) break;
        n = n->next;
    }
    return 0;
}

static int px(int32_t v) { return v / V_FP; }

void test_css(void)
{
    const struct b_style *s;
    uint32_t c;

    /* colours */
    CHECK(b_parse_color("#f00", 4, &c) && c == 0xFFFF0000u);
    CHECK(b_parse_color("#00ff0080", 9, &c) && c == 0x8000FF00u);
    CHECK(b_parse_color("rgb(1, 2, 3)", 12, &c) && c == 0xFF010203u);
    CHECK(b_parse_color("rgba(255,0,0,0.5)", 17, &c) && (c >> 24) == 127 && (c & 0xFFFFFF) == 0xFF0000);
    CHECK(b_parse_color("rgb(100%, 0%, 0%)", 17, &c) && c == 0xFFFF0000u);
    CHECK(b_parse_color("hsl(120, 100%, 50%)", 19, &c) && c == 0xFF00FF00u);
    CHECK(b_parse_color("hsl(0, 0%, 100%)", 16, &c) && c == 0xFFFFFFFFu);
    CHECK(b_parse_color("RebeccaPurple", 13, &c) && c == 0xFF663399u);
    CHECK(b_parse_color("transparent", 11, &c) && c == 0);
    CHECK(!b_parse_color("#12", 3, &c) && !b_parse_color("nonsense", 8, &c));

    /* basic cascade, specificity, source order */
    s = setup("<p id=a class=x>t</p>", "p{color:red} .x{color:blue} p{color:green}", "a");
    CHECK(s && s->color == 0xFF0000FFu);
    s = setup("<p id=a class=x>t</p>", "#a{color:red} .x{color:blue}", "a");
    CHECK(s && s->color == 0xFFFF0000u);
    s = setup("<p id=a class=x>t</p>", ".x{color:blue !important} #a{color:red}", "a");
    CHECK(s && s->color == 0xFF0000FFu);
    s = setup("<p id=a style='color:#010203'>t</p>", "#a{color:red}", "a");
    CHECK(s && s->color == 0xFF010203u);
    s = setup("<p id=a style='color:#010203'>t</p>", "#a{color:red !important}", "a");
    CHECK(s && s->color == 0xFFFF0000u);

    /* inheritance and em */
    s = setup("<div style='font-size:20px;color:red'><p id=a style='margin-left:2em;padding-top:50%'>t</p></div>", "", "a");
    CHECK(s && px(s->font_px) == 20 && s->color == 0xFFFF0000u);
    CHECK(s && s->margin[3].kind == L_PX && px(s->margin[3].v) == 40);
    CHECK(s && s->padding[0].kind == L_PCT && px(s->padding[0].v) == 50);
    s = setup("<p id=a>t</p>", "body{font-size:12px} p{font-size:150%}", "a");
    CHECK(s && px(s->font_px) == 18);
    s = setup("<p id=a>t</p>", "body{font-size:12px} p{font-size:larger}", "a");
    CHECK(s && px(s->font_px) == 14);
    s = setup("<div style='font-size:10px'><span id=a style='font-size:2em;margin-top:1em'>t</span></div>", "", "a");
    CHECK(s && px(s->font_px) == 20 && px(s->margin[0].v) == 20);

    /* selectors */
    s = setup("<div><p id=a>x</p></div>", "div p{color:red}", "a");
    CHECK(s && s->color == 0xFFFF0000u);
    s = setup("<div><span><p id=a>x</p></span></div>", "div>p{color:red}", "a");
    CHECK(s && s->color == 0xFF000000u);
    s = setup("<h1>a</h1><p id=a>x</p>", "h1+p{color:red}", "a");
    CHECK(s && s->color == 0xFFFF0000u);
    s = setup("<h1>a</h1><b>b</b><p id=a>x</p>", "h1~p{color:red}", "a");
    CHECK(s && s->color == 0xFFFF0000u);
    s = setup("<ul><li>1<li id=a>2<li>3</ul>", "li:first-child{color:red} li:last-child{color:blue} li:nth-child(2){color:green}", "a");
    CHECK(s && s->color == 0xFF008000u);
    s = setup("<ul><li>1<li>2<li id=a>3</ul>", "li:nth-child(odd){color:red} li:nth-child(2n+1){background-color:blue}", "a");
    CHECK(s && s->color == 0xFFFF0000u && s->bg == 0xFF0000FFu);
    s = setup("<ul><li id=a>1<li>2<li>3</ul>", "li:last-child{color:red} li:first-child{color:blue}", "a");
    CHECK(s && s->color == 0xFF0000FFu);
    s = setup("<a id=a href=x>t</a>", "a[href]{color:red} a[href^=x]{background-color:blue} a[href$=y]{color:green}", "a");
    CHECK(s && s->color == 0xFFFF0000u && s->bg == 0xFF0000FFu);
    s = setup("<a id=a href='/x.png'>t</a>", "a[href$='.png']{color:green}", "a");
    CHECK(s && s->color == 0xFF008000u);
    s = setup("<p id=a class='x y'>t</p>", ".x.y{color:red} .x.z{color:blue}", "a");
    CHECK(s && s->color == 0xFFFF0000u);
    s = setup("<p id=a class='x'>t</p><p id=b>u</p>", "p:not(.x){color:red}", "a");
    CHECK(s && s->color == 0xFF000000u);
    s = setup("<p id=a>t</p>", "p::before{color:red} p:unknown-thing{color:red}", "a");
    CHECK(s && s->color == 0xFF000000u);
    s = setup("<p id=a>t</p>", "*{color:red}", "a");
    CHECK(s && s->color == 0xFFFF0000u);
    s = setup("<p id=a>t</p>", "p,,{color:red} p{background-color:blue}", "a");           /* invalid list drops that rule only */
    CHECK(s && s->color == 0xFF000000u && s->bg == 0xFF0000FFu);
    s = setup("<p id=a>t</p>", "P{color:red}", "a");
    CHECK(s && s->color == 0xFFFF0000u);

    /* UA defaults */
    s = setup("<h1 id=a>t</h1>", "", "a");
    CHECK(s && s->display == K_block && s->font_bold && px(s->font_px) == 32 && px(s->margin[0].v) == 21);
    s = setup("<a id=a href=x>t</a>", "", "a");
    CHECK(s && s->color == 0xFF0000EEu && s->text_decoration == K_underline);
    s = setup("<a id=a>t</a>", "", "a");
    CHECK(s && s->color == 0xFF000000u && s->text_decoration == K_none);
    s = setup("<ul><li id=a>t</ul>", "", "a");
    CHECK(s && s->display == K_list_item && s->list_style_type == K_disc);
    s = setup("<pre id=a>t</pre><code id=b>c</code>", "", "a");
    CHECK(s && s->white_space == K_pre && s->font_mono);
    s = setup("<div id=a hidden>t</div><script id=b>x</script>", "", "b");
    CHECK(s && s->display == K_none);

    /* shorthands */
    s = setup("<p id=a>t</p>", "p{margin:1px 2px 3px 4px;padding:5px 6px}", "a");
    CHECK(s && px(s->margin[0].v) == 1 && px(s->margin[1].v) == 2 && px(s->margin[2].v) == 3 && px(s->margin[3].v) == 4);
    CHECK(s && px(s->padding[0].v) == 5 && px(s->padding[1].v) == 6 && px(s->padding[2].v) == 5 && px(s->padding[3].v) == 6);
    s = setup("<p id=a>t</p>", "p{margin:0 auto}", "a");
    CHECK(s && s->margin[1].kind == L_AUTO && s->margin[3].kind == L_AUTO && s->margin[0].kind == L_PX);
    s = setup("<p id=a>t</p>", "p{border:2px dashed #123456}", "a");
    CHECK(s && px(s->border_w[0]) == 2 && s->border_style[2] == K_dashed && s->border_color[3] == 0xFF123456u);
    s = setup("<p id=a>t</p>", "p{border-bottom:1px solid;color:red}", "a");
    CHECK(s && px(s->border_w[2]) == 1 && s->border_w[0] == 0 && s->border_color[2] == 0xFFFF0000u);
    s = setup("<p id=a>t</p>", "p{background:#eee url(x.png) no-repeat}", "a");
    CHECK(s && s->bg == 0xFFEEEEEEu && s->bg_image && !strcmp(s->bg_image, "x.png"));
    s = setup("<p id=a>t</p>", "p{font:italic bold 20px/30px Georgia, serif}", "a");
    CHECK(s && s->font_italic && s->font_bold && px(s->font_px) == 20 && px(s->line_height) == 30);
    s = setup("<p id=a>t</p>", "p{font:12px monospace;line-height:1.5}", "a");
    CHECK(s && s->font_mono && s->line_height_num == 96 && s->line_height == -1);
    s = setup("<ul id=a><li>t</ul>", "ul{list-style:square inside}", "a");
    CHECK(s && s->list_style_type == K_square && s->list_inside);
    s = setup("<div id=a>t</div>", "div{display:flex;flex-flow:column wrap;gap:4px 8px;flex:1}", "a");
    CHECK(s && s->display == K_flex && s->flex_dir == K_column && s->flex_wrap == K_wrap && px(s->row_gap) == 4 && px(s->column_gap) == 8);
    CHECK(s && s->flex_grow == V_FP && s->flex_basis.kind == L_PX && s->flex_basis.v == 0);
    s = setup("<div id=a>t</div>", "div{background:linear-gradient(to right, #336699 0%, #fff 100%)}", "a");
    CHECK(s && s->bg == 0xFF336699u);                                 /* the first stop stands in for the gradient */
    s = setup("<div id=a>t</div>", "div{width:calc(10px + 2em);height:calc(100% - 4px);max-width:50%}", "a");
    CHECK(s && s->width.kind == L_PX && px(s->width.v) == 42 && s->height.kind == L_CALC && px(s->height.add) == -4 && s->height.v == 100 * V_FP && s->max_w.kind == L_PCT);

    /* inherit / initial, bad values, hover, media */
    s = setup("<div style='color:red;margin-top:7px'><p id=a style='color:inherit;margin-top:inherit;background-color:initial'>t</p></div>", "", "a");
    CHECK(s && s->color == 0xFFFF0000u && px(s->margin[0].v) == 7);
    s = setup("<p id=a>t</p>", "p{color:notacolor;margin:1 2 3;width:ten} p{padding:3px}", "a");
    CHECK(s && s->color == 0xFF000000u && px(s->margin[0].v) == 16 && px(s->padding[0].v) == 3);
    s = setup("<p id=a>t</p>", "@media (max-width: 500px){p{color:red}} @media (min-width: 500px){p{background-color:blue}}", "a");
    CHECK(s && s->color == 0xFF000000u && s->bg == 0xFF0000FFu);
    /* range syntax and height queries (the test viewport is 800 x 600) */
    s = setup("<p id=a>t</p>", "@media (width >= 800px){p{color:red}} @media (width > 800px){p{background-color:blue}} @media (width <= 800px){p{margin-top:5px}}", "a");
    CHECK(s && s->color == 0xFFFF0000u && s->bg == 0 && px(s->margin[0].v) == 5);
    s = setup("<p id=a>t</p>", "@media (600px <= width < 900px){p{color:red}} @media (900px < width){p{margin-top:5px}} @media (400px < width <= 700px){p{margin-left:7px}}", "a");
    CHECK(s && s->color == 0xFFFF0000u && px(s->margin[0].v) == 16 && px(s->margin[3].v) == 0);
    s = setup("<p id=a>t</p>", "@media (height >= 600px) and (height < 601px){p{color:red}} @media (min-height: 601px){p{margin-top:5px}} @media (max-height: 600px){p{margin-left:9px}} @media (height < 100px){p{margin-right:9px}}", "a");
    CHECK(s && s->color == 0xFFFF0000u && px(s->margin[0].v) == 16 && px(s->margin[3].v) == 9 && px(s->margin[1].v) == 0);
    s = setup("<p id=a>t</p>", "@media (width < 700px) or (min-height: 500px){p{color:red}} @media (width < 700px) or (height < 500px){p{margin-top:5px}} @media (width: 800px){p{margin-left:3px}} @media (prefers-color-scheme: dark){p{margin-right:4px}}", "a");
    CHECK(s && s->color == 0xFFFF0000u && px(s->margin[0].v) == 16 && px(s->margin[3].v) == 3 && px(s->margin[1].v) == 0);
    s = setup("<p id=a>t</p>", "@media (width >= 800px) and (height >= 600px){p{color:red}}", "a");
    CHECK(s && s->color == 0xFFFF0000u);
    CHECK(st.sheet.nbp >= 1 && st.sheet.nbph >= 1);
    CHECK(b_style_needs_restyle(&st, 799, 600) && !b_style_needs_restyle(&st, 900, 700) && b_style_needs_restyle(&st, 800, 599));       /* the width or height crossing a breakpoint */
    s = setup("<p id=a>t</p>", "@media print{p{color:red}} @media screen and (min-width:1px){p{margin-top:9px}}", "a");
    CHECK(s && s->color == 0xFF000000u && px(s->margin[0].v) == 9);
    s = setup("<p id=a>t</p>", "@font-face{font-family:x;src:url(a)} @keyframes k{from{color:red}to{color:blue}} p{color:green}", "a");
    CHECK(s && s->color == 0xFF008000u);
    s = setup("<p id=a>t</p>", "/* c */ p /* d */ { color : red ; ; background-color:blue }", "a");
    CHECK(s && s->color == 0xFFFF0000u && s->bg == 0xFF0000FFu);
    s = setup("<p id=a>t</p>", "p{color:red", "a");                                       /* unterminated block */
    CHECK(s != 0);
    s = setup("<p id=a>t</p>", "p:hover{color:red}", "a");
    CHECK(s && s->color == 0xFF000000u);
    st.hover = doc->body->first;
    b_style_recompute(&st);
    CHECK(doc->body->first->style && ((struct b_style *)doc->body->first->style)->color == 0xFFFF0000u);

    /* presentational attributes */
    s = setup("<table id=a border=1 cellspacing=4 width=50%><tr><td id=b width=100 bgcolor=#ff0000>x</table>", "", "a");
    CHECK(s && s->width.kind == L_PCT && px(s->width.v) == 50 && px(s->border_w[0]) == 1 && px(s->border_spacing) == 4);
    s = setup("<table><tr><td id=a width=100 bgcolor=#ff0000 align=right>x</table>", "", "a");
    CHECK(s && s->width.kind == L_PX && px(s->width.v) == 100 && s->bg == 0xFFFF0000u && s->text_align == K_right);
    s = setup("<font id=a color=#00ff00 size=5>x</font>", "", "a");
    CHECK(s && s->color == 0xFF00FF00u && px(s->font_px) == 24);
    s = setup("<img id=a width=32 height=16>", "", "a");
    CHECK(s && s->width.kind == L_PX && px(s->width.v) == 32 && px(s->height.v) == 16);
    s = setup("<center id=a>x</center>", "", "a");
    CHECK(s && s->text_align == K_center);

    /* external sheets and links */
    {
        const char *hrefs[4];
        const char *html = "<html><head><link rel=stylesheet href=a.css><link rel='stylesheet' href=b.css media=print><link rel=icon href=i.png>"
                           "<style>p{color:blue}</style></head><body><p id=a>t</p></body></html>";
        b_doc_free(doc);
        doc = b_html_parse(&bt_mem, (const uint8_t *)html, strlen(html), 0, 0);
        CHECK(b_style_links(doc, hrefs, 4) == 1 && !strcmp(hrefs[0], "a.css"));
        const char *ext[1] = { "p{color:red;background-color:green}" };
        size_t el[1] = { strlen(ext[0]) };
        b_style_document(&st, doc, 800, 600, ext, el, 1);
        const struct b_node *p = doc->body->first;
        CHECK(p && ((struct b_style *)p->style)->color == 0xFF0000FFu && ((struct b_style *)p->style)->bg == 0xFF008000u);   /* later <style> wins on color */
    }
    if (doc) { b_doc_free(doc); doc = 0; }
}
