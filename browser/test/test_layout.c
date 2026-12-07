/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <stdarg.h>
#include "btest.h"
#include "../layout.h"

static struct b_doc *doc;
static struct b_styles st;
static struct b_layout lay;
static int have_lay;

static int img_cb(void *user, const struct b_node *n, int *w, int *h)
{
    (void)user;
    const char *src = b_attr(n, "src");
    if (src && !strcmp(src, "big.png")) { *w = 400; *h = 200; return 1; }
    if (src && !strcmp(src, "small.png")) { *w = 20; *h = 10; return 1; }
    return 0;
}
static const struct b_layout_env env = { img_cb, 0 };

/* body is the document body with margin 0 so numbers stay readable */
static struct b_layout *run(const char *body, const char *css, int vw)
{
    if (have_lay) b_layout_free(&lay);
    if (doc) b_doc_free(doc);
    static char buf[65536];
    snprintf(buf, sizeof buf, "<html><head><style>body{margin:0}%s</style></head><body>%s</body></html>", css, body);
    doc = b_html_parse(&bt_mem, (const uint8_t *)buf, strlen(buf), 0, 0);
    b_style_document(&st, doc, vw, 600, 0, 0, 0);
    b_layout_document(&lay, &bt_mem, &st, vw, 600, &env, 0);
    have_lay = 1;
    return &lay;
}

static const struct b_box *find0(const struct b_box *b, const char *id)
{
    if (b->node) { const char *v = b_attr(b->node, "id"); if (v && !strcmp(v, id)) return b; }
    for (const struct b_box *c = b->first; c; c = c->next) { const struct b_box *r = find0(c, id); if (r) return r; }
    return 0;
}
/* never NULL: a missing box reads as an all-zero one so the CHECKs fail instead of crashing */
static const struct b_box nobox;
static const struct b_box *find(const struct b_box *b, const char *id) { const struct b_box *r = find0(b, id); return r ? r : &nobox; }

static const struct b_box *body_box(struct b_layout *L)
{
    for (const struct b_box *c = L->root->first; c; c = c->next) if (c->node && c->node->tag == B_T_body) return c;
    return &nobox;
}

static char dumpbuf[8192];
static const char *dump_of(const struct b_box *b) { b_layout_dump(b, dumpbuf, sizeof dumpbuf); return dumpbuf; }

int bt_verbose;

static int W(const char *t) { return ntos_font_width(ntos_font_get(NTOS_FONT_UI), t, (int)strlen(t)); }
static int WB(const char *t) { return ntos_font_width(ntos_font_get(NTOS_FONT_UI_BOLD), t, (int)strlen(t)); }

static char expbuf[2048];
static const char *fmt(const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    vsnprintf(expbuf, sizeof expbuf, f, ap);
    va_end(ap);
    return expbuf;
}

/* structural invariants every layout must satisfy */
static int sane(const struct b_box *b, int depth)
{
    if (depth > 200) return 0;
    if (b->w < 0 || b->h < 0) return 0;
    for (const struct b_box *c = b->first; c; c = c->next) {
        if (c->parent != b) return 0;
        if (!sane(c, depth + 1)) return 0;
    }
    return 1;
}

#define GOLD(body, css, vw, id, want) do { L = run(body, css, vw); const struct b_box *bx_ = find(L->root, id); \
    CHECK(bx_ != &nobox); CHECK_STR(dump_of(bx_), want); CHECK(sane(L->root, 0)); } while (0)

static unsigned rnd(unsigned *s) { *s = *s * 1103515245u + 12345u; return (*s >> 16) & 0x7fff; }

void test_layout(void)
{
    struct b_layout *L;
    const struct b_box *a, *b, *c;
    const struct ntos_font *f14 = ntos_font_get(NTOS_FONT_UI);
    int lh = ntos_font_line(f14);

    /* ---- block flow and margin collapsing ---- */
    GOLD("<p id=a>Hello world</p>", "", 800, "a", fmt("(p 0,0 800x%d (line 0,0 800x%d (t 0,0 %dx%d \"Hello world\")))", lh, lh, W("Hello world"), lh));
    L = run("<div id=a>one</div><div id=b>two</div>", "div{margin:10px 0}", 800);
    a = find(L->root, "a"); b = find(L->root, "b");
    CHECK(a && b && b->y - a->y == lh + 10);                        /* sibling margins collapse to 10 */
    CHECK(body_box(L)->y == 10);                                     /* first child's margin escapes through body */
    L = run("<div id=a style='margin-bottom:30px'>a</div><div id=b style='margin-top:10px'>b</div>", "", 800);
    a = find(L->root, "a"); b = find(L->root, "b");
    CHECK(b->y - a->y == lh + 30);
    L = run("<div id=a style='margin:-10px 0 0'>a</div><div id=b style='margin-top:30px'>b</div>", "", 800);
    b = find(L->root, "b");
    CHECK(b->y == lh + 30);
    L = run("<div id=a>a</div><div style='margin:20px 0'></div><div id=b>b</div>", "", 800);   /* empty block collapses through */
    a = find(L->root, "a"); b = find(L->root, "b");
    CHECK(b->y - a->y == lh + 20);
    L = run("<div id=o style='padding:5px'><p id=a style='margin:12px 0'>x</p></div>", "", 800);
    a = find(L->root, "a");
    CHECK(a->y == 12 && find(L->root, "o")->h == lh + 24 + 10);     /* padding stops collapsing */
    L = run("<div id=o style='overflow:hidden'><p id=a style='margin:12px 0'>x</p></div>", "", 800);
    CHECK(find(L->root, "a")->y == 12 && find(L->root, "o")->h == lh + 24);   /* BFC root contains its child's margins */
    L = run("<div id=o><p id=a style='margin:12px 0'>x</p></div>", "", 800);
    CHECK(body_box(L)->y == 12 && find(L->root, "o")->y == 0 && find(L->root, "o")->h == lh);

    /* ---- widths, auto margins, box-sizing, min/max ---- */
    L = run("<div id=a style='width:100px;margin:0 auto;padding:5px;border:2px solid'>x</div>", "", 400);
    a = find(L->root, "a");
    CHECK(a->w == 114 && a->x == 143);
    L = run("<div id=a style='width:100px;padding:5px;box-sizing:border-box'>x</div>", "", 400);
    CHECK(find(L->root, "a")->w == 100);
    L = run("<div id=a style='max-width:300px;margin:0 auto'>x</div>", "", 800);
    a = find(L->root, "a");
    CHECK(a->w == 300 && a->x == 250);
    L = run("<div id=a style='min-width:500px'>x</div>", "", 300);
    CHECK(find(L->root, "a")->w == 500 && L->width >= 500);
    L = run("<div id=o style='width:200px'><div id=a style='width:50%'>x</div></div>", "", 800);
    CHECK(find(L->root, "a")->w == 100);
    L = run("<div id=a style='height:50px'>x</div><div id=b>y</div>", "", 800);
    CHECK(find(L->root, "a")->h == 50 && find(L->root, "b")->y == 50);
    L = run("<div id=a style='min-height:80px'>x</div>", "", 800);
    CHECK(find(L->root, "a")->h == 80);
    L = run("<div id=a style='height:50%'>x</div>", "", 800);
    CHECK(find(L->root, "a")->h == lh);                              /* percentage of auto height: ignored */
    L = run("<div id=a style='height:100px;margin-left:30px;margin-right:30px;width:auto'>x</div>", "", 800);
    CHECK(find(L->root, "a")->w == 740);

    /* ---- inline formatting ---- */
    L = run("<p id=a>aaa bbb ccc ddd eee fff ggg hhh iii jjj kkk lll</p>", "", 100);
    a = find(L->root, "a");
    CHECK(a->h == 4 * lh);
    for (const struct b_box *ln = a->first; ln; ln = ln->next) { for (const struct b_box *t = ln->first; t; t = t->next) CHECK(t->x + t->w <= 100); }
    L = run("<p id=a style='text-align:center'>mid</p><p id=b style='text-align:right'>end</p>", "", 200);
    CHECK(find(L->root, "a")->first->first->x == (200 - W("mid")) / 2);
    CHECK(find(L->root, "b")->first->first->x == 200 - W("end"));
    GOLD("<p id=a>text <b>bold</b> <a href=x>link</a>.</p>", "", 300, "a",
         fmt("(p 0,0 300x%d (line 0,0 300x%d (t 0,0 %dx%d \"text\") (t %d,0 %dx%d \"bold\") (t %d,0 %dx%d \"link\") (t %d,0 %dx%d \".\")))",
             lh, lh, W("text"), lh, W("text ") , WB("bold"), lh, W("text ") + WB("bold") + W(" "), W("link"), lh,
             W("text ") + WB("bold") + W(" ") + W("link"), W("."), lh));
    L = run("<p id=a>x <span style='font-size:12px'>y</span></p>", "", 300);     /* 12px maps to the small face */
    a = find(L->root, "a");
    CHECK(a->first->first->next && a->first->first->next->font == ntos_font_get(NTOS_FONT_UI_SMALL));
    L = run("<p id=a>verylongwordwithoutanybreakopportunity</p>", "", 60);
    a = find(L->root, "a");
    CHECK(a->h > lh);                                                                   /* an overlong word is split, not overflowed */
    for (const struct b_box *ln = a->first; ln; ln = ln->next) CHECK(ln->first && ln->first->x + ln->first->w <= 60);
    L = run("<p id=a style='white-space:nowrap'>aaa bbb ccc ddd eee fff ggg hhh iii jjj kkk lll</p>", "", 100);
    CHECK(find(L->root, "a")->h == lh && L->width > 100);
    L = run("<p id=a>first<br>second<br><br>fourth</p>", "", 300);
    CHECK(find(L->root, "a")->h == 4 * lh);
    L = run("<pre id=a>a\n  b\n</pre>", "", 300);
    a = find(L->root, "a");
    if (bt_verbose) printf("%s\n", dump_of(L->root));
    CHECK(a->first->next && a->first->next->first->x == 0 && a->first->next->first->w == ntos_font_width(ntos_font_get(NTOS_FONT_MONO), "  b", 3));
    L = run("<p id=a style='text-indent:20px'>aa bb</p>", "", 300);
    CHECK(find(L->root, "a")->first->first->x == 20);
    L = run("<p id=a style='line-height:30px'>aa</p>", "", 300);
    CHECK(find(L->root, "a")->h == 30);
    L = run("<p id=a style='line-height:2'>aa</p>", "", 300);
    CHECK(find(L->root, "a")->h == 32);                                                 /* 2 x 16px */
    L = run("<p id=a>x<sup>2</sup>y</p>", "", 300);
    a = find(L->root, "a");
    CHECK(a->first->first->next->raise > 0);
    L = run("<p id=a>  lead   and   trail  </p>", "", 300);
    a = find(L->root, "a");
    CHECK(a->first->first->x == 0 && (int)a->first->first->len == 14);                  /* "lead and trail" */
    L = run("<p id=a style='text-transform:uppercase'>abc</p>", "", 300);
    CHECK(!strncmp(find(L->root, "a")->first->first->text, "ABC", 3));
    L = run("<p id=a>a <span style='display:none'>hidden</span>b</p>", "", 300);
    CHECK(find(L->root, "a")->first->first->next->x == W("a "));
    L = run("<p><a id=a href=u>click</a></p>", "", 300);
    {
        const struct b_box *ln = find(L->root, "a");
        (void)ln;
        const struct b_box *p = body_box(L)->first;
        CHECK(p && p->first && p->first->first && p->first->first->link && !strcmp(p->first->first->link->name, "a"));
        CHECK(p->first->first->deco == K_underline);
    }

    /* ---- floats ---- */
    GOLD("<div style='float:left;width:50px;height:50px'></div><p id=a style='margin:0'>wrapping text around a float box okay fine</p>", "", 200, "a",
         fmt("(p 0,0 200x%d (line 50,0 150x%d (t 0,0 %dx%d \"wrapping text around\")) (line 50,%d 150x%d (t 0,0 %dx%d \"a float box okay fine\")))",
             2 * lh, lh, W("wrapping text around"), lh, lh, lh, W("a float box okay fine"), lh));
    L = run("<div id=f style='float:right;width:40px;height:30px'></div><p id=a style='margin:0'>text</p>", "", 200);
    CHECK(find(L->root, "f")->x == 160 && find(L->root, "a")->first->w == 160);
    L = run("<div id=f style='float:left;width:40px;height:100px'></div><p id=a style='clear:left;margin:0'>text</p>", "", 200);
    CHECK(find(L->root, "a")->y == 100);
    L = run("<div style='float:left;width:40px;height:100px'></div><div style='clear:both'></div><p id=a style='margin:0'>text</p>", "", 200);
    CHECK(find(L->root, "a")->y == 100);                                                /* an empty clearing block still clears */
    /* ---- position: relative moves the box, not the flow ---- */
    L = run("<p id=a style='margin:0;position:relative;left:10px;top:5px'>x</p><p id=b style='margin:0'>y</p>", "", 200);
    CHECK(find(L->root, "a")->x == 10 && find(L->root, "a")->y == 5 && find(L->root, "b")->x == 0 && find(L->root, "b")->y == lh);
    L = run("<p id=a style='margin:0;position:relative;right:7px;bottom:3px'>x</p>", "", 200);
    CHECK(find(L->root, "a")->x == -7 && find(L->root, "a")->y == -3);
    L = run("<p id=a style='margin:0;position:relative;left:10%;top:auto'>x</p>", "", 200);
    CHECK(find(L->root, "a")->x == 20 && find(L->root, "a")->y == 0);
    /* inline: the text moves, the line box and the siblings do not */
    L = run("<p id=a style='margin:0'>ab<span id=s style='position:relative;left:12px;top:-3px'>cd<b id=n>ef</b></span>gh</p><p id=z style='margin:0'>q</p>", "", 300);
    {
        const struct b_box *ln = find(L->root, "a")->first, *t0 = ln->first;          /* "ab" */
        CHECK(ln->kind == BK_LINE && t0->x == 0 && t0->y == 0);
        const struct b_box *t1 = t0->next, *t2 = t1->next, *t3 = t2->next;
        CHECK(t1 && t2 && t3);
        if (t1 && t2 && t3) {
            CHECK(t1->x == t0->w + 12 && t1->y == -3);                                  /* "cd" shifted */
            CHECK(t2->x == t1->x + t1->w);                                             /* nested <b> shifted too */
            CHECK(t2->y == -3);
            CHECK(t3->x == t0->w + t1->w + t2->w && t3->y == 0);                        /* "gh" is not */
        }
        CHECK(find(L->root, "z")->y == find(L->root, "a")->h);                           /* the flow is untouched */
    }
    L = run("<p id=a style='margin:0;left:10px;top:5px'>x</p>", "", 200);
    CHECK(find(L->root, "a")->x == 0 && find(L->root, "a")->y == 0);                    /* static: offsets ignored */
    L = run("<div id=f style='float:left;width:40px;height:30px'>ab</div><div id=g style='float:left;width:40px;height:30px'></div>", "", 200);
    CHECK(find(L->root, "g")->x == 40 && find(L->root, "g")->y == 0);
    L = run("<div id=f style='float:left;width:150px;height:30px'></div><div id=g style='float:left;width:150px;height:30px'></div>", "", 200);
    CHECK(find(L->root, "g")->x == 0 && find(L->root, "g")->y == 30);                  /* does not fit beside: drops below */
    L = run("<div id=o style='overflow:hidden'><div style='float:left;height:70px;width:10px'></div></div>", "", 200);
    CHECK(find(L->root, "o")->h == 70);                                                 /* BFC root contains floats */
    L = run("<div id=o><div style='float:left;height:70px;width:10px'></div></div>", "", 200);
    CHECK(find(L->root, "o")->h == 0);
    L = run("<div id=f style='float:left'>shrink wrapped</div>", "", 400);
    CHECK(find(L->root, "f")->w == W("shrink wrapped"));

    /* ---- inline-block and images ---- */
    L = run("<span id=a style='display:inline-block;width:30px;height:30px'></span> x", "", 300);
    a = find(L->root, "a");
    CHECK(a->w == 30 && a->h == 30);
    L = run("<img id=a src=big.png>", "", 300);
    CHECK(find(L->root, "a")->w == 400 && find(L->root, "a")->h == 200);
    L = run("<img id=a src=big.png style='max-width:100%'>", "", 300);
    CHECK(find(L->root, "a")->w == 300 && find(L->root, "a")->h == 150);              /* aspect ratio kept */
    L = run("<img id=a src=big.png width=100>", "", 300);
    CHECK(find(L->root, "a")->w == 100 && find(L->root, "a")->h == 50);
    L = run("<img id=a src=small.png width=40 height=40>", "", 300);
    CHECK(find(L->root, "a")->w == 40 && find(L->root, "a")->h == 40);
    L = run("<img id=a src=missing.png alt='the alt'>", "", 300);
    CHECK(!find0(L->root, "a") && body_box(L)->first && body_box(L)->first->first && body_box(L)->first->first->kind == BK_TEXT);   /* alt text instead */
    L = run("<img id=a src=missing.png width=30 height=20>", "", 300);
    CHECK(find(L->root, "a")->w == 30 && find(L->root, "a")->h == 20);
    L = run("<img id=a src=small.png style='display:block;margin:0 auto'>", "", 100);
    CHECK(find(L->root, "a")->x == 40);
    L = run("x<img id=a src=small.png style='vertical-align:middle'>y", "", 300);
    CHECK(sane(L->root, 0));

    /* ---- lists ---- */
    L = run("<ul id=u><li>one<li>two</ul><ol id=o start=3><li>x<li>y</ol>", "", 300);
    a = find(L->root, "u");
    CHECK(a->first->kind == BK_BLOCK && a->first->first->kind == BK_MARKER && a->first->first->marker == MK_DISC);
    CHECK(a->pad[3] == 40 && a->first->w == 260);                                       /* 40px list indent */
    b = find(L->root, "o");
    CHECK(b->first->first->kind == BK_MARKER && !strcmp(b->first->first->text, "3.") && !strcmp(b->first->next->first->text, "4."));
    L = run("<ol id=o type=a><li>x</ol>", "ol{list-style-type:upper-roman}", 300);
    CHECK(!strcmp(find(L->root, "o")->first->first->text, "I."));
    L = run("<ul id=u><li>x<ul><li id=n>y</ul></ul>", "", 300);
    CHECK(find(L->root, "n")->first->marker == MK_CIRCLE);
    L = run("<ul id=u style='list-style-position:inside'><li id=i>x</ul>", "", 300);
    CHECK(find(L->root, "i")->first->kind == BK_LINE);                                  /* inside: marker is inline text */

    /* ---- tables ---- */
    L = run("<table id=t><tr><td id=a>a<td id=b>bb<tr><td id=c colspan=2>wide</table>", "", 300);
    a = find(L->root, "a"); b = find(L->root, "b"); c = find(L->root, "c");
    CHECK(a && b && c && c->w == a->w + b->w + 2);                                      /* spans cover the spacing between columns */
    CHECK(a->x == 2 && b->x == a->x + a->w + 2);
    CHECK(find(L->root, "t")->h == 2 * (lh + 2) + 3 * 2);
    L = run("<table id=t style='width:100%'><tr><td id=a>a<td id=b>b</table>", "", 400);
    CHECK(find(L->root, "t")->w == 400 && find(L->root, "a")->w + find(L->root, "b")->w + 6 == 400);
    L = run("<table id=t style='width:400px'><tr><td id=a style='width:25%'>a<td id=b>b</table>", "", 800);
    CHECK(find(L->root, "a")->w == 98);                                                 /* (400-6)*25% */
    L = run("<table id=t><tr><td id=a>aaa bbb ccc ddd eee fff ggg hhh<td id=b>x</table>", "", 150);
    CHECK(find(L->root, "t")->w <= 150 && find(L->root, "a")->h > lh);                  /* wide table shrinks, cell wraps */
    L = run("<table id=t><tr><td id=a rowspan=2>r<td>b<tr><td>c</table>", "td{height:30px}", 300);
    a = find(L->root, "a");
    CHECK(a->h == 2 * 32 + 2 && sane(L->root, 0));              /* two 30px+padding rows and the spacing between */
    L = run("<table id=t style='border-collapse:collapse'><tr><td id=a style='border:1px solid'>a<td id=b style='border:1px solid'>b</table>", "", 300);
    CHECK(find(L->root, "b")->bor[3] == 0 && find(L->root, "a")->bor[3] == 1);
    L = run("<table id=t><caption id=c>cap</caption><tr><td id=a>x</table>", "", 300);
    CHECK(find(L->root, "c")->y < find(L->root, "a")->parent->y);
    L = run("<table><tr><td id=a style='vertical-align:bottom;height:60px'>x<td>y</table>", "", 300);
    CHECK(find(L->root, "a")->first->y > 0);
    L = run("<table><tr><td><table><tr><td id=a>deep</table></table>", "", 300);
    CHECK(find(L->root, "a") && sane(L->root, 0));
    L = run("<table id=t><thead><tr><td id=h>h</thead><tfoot><tr><td id=f>f</tfoot><tbody><tr><td id=b>b</tbody></table>", "", 300);
    CHECK(find(L->root, "h")->parent->y < find(L->root, "b")->parent->y && find(L->root, "b")->parent->y < find(L->root, "f")->parent->y);

    /* ---- flex ---- */
    L = run("<div id=c style='display:flex;gap:10px'><div id=a style='flex:1'>a</div><div id=b style='width:50px'>b</div></div>", "", 300);
    CHECK(find(L->root, "a")->w == 240 && find(L->root, "b")->x == 250 && find(L->root, "c")->h == lh);
    L = run("<div id=c style='display:flex;justify-content:space-between'><div id=a style='width:20px'>a</div><div id=b style='width:20px'>b</div></div>", "", 300);
    CHECK(find(L->root, "b")->x == 280);
    L = run("<div id=c style='display:flex;justify-content:center'><div id=a style='width:20px'>a</div></div>", "", 300);
    CHECK(find(L->root, "a")->x == 140);
    L = run("<div id=c style='display:flex;justify-content:flex-end'><div id=a style='width:20px'>a</div></div>", "", 300);
    CHECK(find(L->root, "a")->x == 280);
    L = run("<div id=c style='display:flex'><div id=a style='flex:1'>a</div><div id=b style='flex:2'>b</div></div>", "", 300);
    CHECK(find(L->root, "a")->w == 100 && find(L->root, "b")->w == 200 && find(L->root, "b")->x == 100);
    L = run("<div id=c style='display:flex;align-items:center;height:100px'><div id=a>a</div></div>", "", 300);
    CHECK(find(L->root, "a")->y == (100 - lh) / 2);
    L = run("<div id=c style='display:flex;height:100px'><div id=a>a</div></div>", "", 300);
    CHECK(find(L->root, "a")->h == 100);                                                /* stretch */
    L = run("<div id=c style='display:flex;flex-wrap:wrap'><div id=a style='width:200px'>a</div><div id=b style='width:200px'>b</div></div>", "", 300);
    CHECK(find(L->root, "b")->x == 0 && find(L->root, "b")->y == lh);
    L = run("<div id=c style='display:flex;flex-direction:column'><div id=a>a</div><div id=b>b</div></div>", "", 300);
    CHECK(find(L->root, "b")->y == lh && find(L->root, "a")->w == 300 && find(L->root, "c")->h == 2 * lh);
    L = run("<div id=c style='display:flex;flex-direction:row-reverse'><div id=a style='width:20px'>a</div><div id=b style='width:20px'>b</div></div>", "", 300);
    CHECK(find(L->root, "a")->x == 280 && find(L->root, "b")->x == 260);
    L = run("<div id=c style='display:flex'><div id=a style='width:20px'>a</div><div id=b style='margin-left:auto;width:20px'>b</div></div>", "", 300);
    CHECK(find(L->root, "b")->x == 280);
    L = run("<div id=c style='display:flex'><div id=a style='width:400px'>a</div><div id=b style='width:400px'>b</div></div>", "", 300);
    CHECK(find(L->root, "a")->w == 150 && find(L->root, "b")->w == 150);               /* shrink */
    L = run("<div id=c style='display:flex'><div id=b style='order:2;width:20px'>b</div><div id=a style='order:1;width:20px'>a</div></div>", "", 300);
    CHECK(find(L->root, "a")->x == 0 && find(L->root, "b")->x == 20);

    /* ---- form controls ---- */
    L = run("<input id=a type=text value=hi><input id=b type=checkbox><button id=c>Go</button>", "", 600);
    CHECK(find(L->root, "a") && find(L->root, "a")->w > 100);
    CHECK(find(L->root, "b") && find(L->root, "b")->w >= 13);
    CHECK(find(L->root, "c") && find(L->root, "c")->w >= W("Go"));
    L = run("<textarea id=a cols=10 rows=3>x</textarea><select id=s><option>one<option>two</select>", "", 600);
    CHECK(find(L->root, "a")->h >= 3 * lh && find(L->root, "s") && sane(L->root, 0));

    /* ---- misc ---- */
    L = run("<div id=a style='display:none'>x</div><div id=b>y</div>", "", 300);
    CHECK(!find0(L->root, "a") && find(L->root, "b")->y == 0);
    L = run("", "", 300);
    CHECK(L->root != 0 && L->height >= 0);
    L = run("<p>t</p>", "", 800);
    CHECK(L->width == 800 && L->height == 16 + lh + 16);
    L = run("<div style='position:absolute;width:10px;height:10px'></div>", "", 300);
    CHECK(sane(L->root, 0));
    L = run("<span>a<div id=a>block in inline</div>b</span>", "", 300);
    CHECK(find(L->root, "a") && sane(L->root, 0));
    L = run("<a href=x><div id=a>link block</div></a>", "", 300);
    CHECK(sane(L->root, 0));
    L = run("<h1 id=a>Title</h1><p id=b>x</p>", "", 300);
    CHECK(find(L->root, "a")->first->first->font == ntos_font_get(NTOS_FONT_UI_LARGE));
    L = run("<code id=a>mono</code>", "", 300);
        CHECK(body_box(L)->first->first->font == ntos_font_get(NTOS_FONT_MONO));
    b_layout_free(&lay); have_lay = 0;

    /* ---- robustness: nesting and random soup ---- */
    {
        static char deep[200000];
        size_t k = 0;
        for (int i = 0; i < 3000; i++) k += (size_t)snprintf(deep + k, sizeof deep - k, "<div style='padding:1px'>");
        k += (size_t)snprintf(deep + k, sizeof deep - k, "x");
        L = run(deep, "", 800);
        CHECK(L->root != 0);
        k = 0;
        for (int i = 0; i < 300; i++) k += (size_t)snprintf(deep + k, sizeof deep - k, "<table><tr><td>");
        k += (size_t)snprintf(deep + k, sizeof deep - k, "x");
        L = run(deep, "", 800);
        CHECK(L->root != 0);
        k = 0;
        for (int i = 0; i < 60; i++) k += (size_t)snprintf(deep + k, sizeof deep - k, "<div style='display:flex'><div>");
        k += (size_t)snprintf(deep + k, sizeof deep - k, "x some text here");
        L = run(deep, "", 800);
        CHECK(L->root != 0);
    }
    {
        static const char *tags[] = { "div", "p", "span", "table", "tr", "td", "ul", "li", "b", "a", "img", "br", "h1", "pre", "input", "button", "form", "section" };
        static const char *props[] = { "float:left", "float:right", "display:flex", "display:inline-block", "width:30px", "width:50%", "margin:0 auto",
            "margin:-5px", "padding:7px", "clear:both", "height:20px", "display:table-cell", "flex-wrap:wrap", "flex:1", "overflow:hidden",
            "border:3px solid", "max-width:40px", "min-width:90px", "text-align:center", "white-space:nowrap", "display:table", "display:none",
            "display:grid", "grid-template-columns:1fr 2fr", "grid-template-columns:repeat(auto-fill,minmax(40px,1fr))", "grid-column:span 2", "gap:5px", "position:absolute", "position:relative", "position:fixed", "left:5px", "top:3px", "right:0", "bottom:10%", "z-index:-1", "flex-direction:column", "justify-content:space-around", "vertical-align:middle", "line-height:3", "font-size:30px" };
        unsigned seed = 12345;
#define RND() rnd(&seed)
        for (int iter = 0; iter < 300; iter++) {
            static char soup[12000];
            size_t k = 0;
            int n = 5 + (int)(RND() % 60);
            for (int i = 0; i < n && k < sizeof soup - 300; i++) {
                int r = (int)(RND() % 10);
                if (r < 6) {
                    const char *t = tags[RND() % (sizeof tags / sizeof *tags)];
                    const char *p1 = props[RND() % (sizeof props / sizeof *props)];
                    const char *p2 = props[RND() % (sizeof props / sizeof *props)];
                    int cs = (int)(RND() % 4), rs = (int)(RND() % 3);
                    k += (size_t)snprintf(soup + k, sizeof soup - k, "<%s style='%s;%s' src=small.png colspan=%d rowspan=%d>", t, p1, p2, cs, rs);
                } else if (r < 8) k += (size_t)snprintf(soup + k, sizeof soup - k, "word%d another words here ", i);
                else k += (size_t)snprintf(soup + k, sizeof soup - k, "</%s>", tags[RND() % (sizeof tags / sizeof *tags)]);
            }
            L = run(soup, "", 40 + (int)(RND() % 500));
            CHECK(L->root && sane(L->root, 0));
        }
    }
    /* ---- aspect-ratio ---- */
    L = run("<div id=a style='width:160px;aspect-ratio:16/9'></div><div id=b style='width:100px;aspect-ratio:2'></div>"
            "<div id=c style='height:50px;aspect-ratio:1.5'></div><div id=d style='width:100px;padding:10px;box-sizing:border-box;aspect-ratio:1/1'></div>"
            "<div id=e style='width:100px;aspect-ratio:1/1;height:20px'></div>", "", 800);
    CHECK(find(L->root, "a")->h == 90 && find(L->root, "b")->h == 50 && find(L->root, "c")->w == 75 && find(L->root, "d")->h == 100 && find(L->root, "e")->h == 20);
    L = run("<img id=a src=x width=100 style='aspect-ratio:2'><br><img id=b src=x style='height:30px;aspect-ratio:3'><br><svg id=c width=50 style='aspect-ratio:1'></svg>", "", 800);
    CHECK(find(L->root, "a")->w == 100 && find(L->root, "a")->h == 50 && find(L->root, "b")->w == 90 && find(L->root, "b")->h == 30 && find(L->root, "c")->h == 50);
    /* ---- grid: columns from grid-template-columns, gap, spans ---- */
    L = run("<div style='display:grid;grid-template-columns:100px 1fr 1fr;gap:10px;width:430px'><div id=a>1</div><div id=b>2</div><div id=c>3</div><div id=d>4</div></div>", "", 800);
    a = find(L->root, "a"); b = find(L->root, "b");
    CHECK(a->x == 0 && a->w == 100 && b->x == 110 && b->w == 155);
    CHECK(find(L->root, "c")->x == 275 && find(L->root, "d")->x == 0 && find(L->root, "d")->y > a->y);        /* the fourth wraps to row 2 */
    L = run("<div style='display:grid;grid-template-columns:repeat(3,1fr);width:300px'><div id=a style='grid-column:span 2'>1</div><div id=b>2</div></div>", "", 800);
    CHECK(find(L->root, "a")->w == 200 && find(L->root, "b")->x == 200 && find(L->root, "b")->y == find(L->root, "a")->y);
    L = run("<div style='display:grid;grid-template-columns:repeat(auto-fit,minmax(100px,1fr));gap:0;width:350px'><div id=a>1</div><div id=b>2</div><div id=c>3</div><div id=d>4</div></div>", "", 800);
    CHECK(find(L->root, "a")->w == 116 && find(L->root, "d")->y > find(L->root, "a")->y);                     /* 3 columns of 350/3 */
    CHECK(sane(L->root, 0));
    /* ---- floats: text wraps around them over several lines, clear: left / right / both ---- */
    L = run("<div style='width:300px'><div style='float:left;width:100px;height:60px'></div><div style='float:right;width:50px;height:30px'></div><p id=p style='margin:0'>one two three four five six seven eight nine ten eleven twelve thirteen fourteen fifteen sixteen seventeen eighteen nineteen twenty</p></div>", "", 800);
    {
        b = find(L->root, "p");
        int squeezed = 0, full = 0, ok = b != 0;
        for (struct b_box *ln = b ? b->first : 0; ln; ln = ln->next) {
            if (ln->kind != BK_LINE || !ln->first) continue;
            int x0 = ln->x + ln->first->x, x1 = ln->x + ln->last->x + ln->last->w;
            if (ln->y < 30) { squeezed++; ok = ok && x0 >= 100 && x1 <= 250; }                 /* beside both floats */
            else if (ln->y < 60) { squeezed++; ok = ok && x0 >= 100 && x1 <= 300; }              /* beside the left one only */
            else { full++; ok = ok && x0 == 0; }                                                  /* below them: the whole width again */
        }
        CHECK(ok && squeezed >= 3 && full >= 1);
    }
    L = run("<div><div style='float:left;width:50px;height:50px'></div><div style='float:right;width:50px;height:80px'></div><div id=a style='clear:left;height:10px'></div><div id=b style='clear:right;height:10px'></div><div id=c style='clear:both;height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "a")->y == 50 && find(L->root, "b")->y == 80 && find(L->root, "c")->y == 90);   /* each clears its side; a later one clears the floats already past */
    L = run("<div><div style='float:left;width:50px;height:50px'></div><div id=a style='clear:right;height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "a")->y == 0);                                                                   /* clear: right ignores a left float */
    L = run("<div><div style='float:left;width:60px;height:60px'></div><div id=a style='clear:both;margin-top:20px;height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "a")->y == 60);                                                                  /* the margin is absorbed by the clearance */
    /* ---- grid: rows, explicit placement, areas, alignment ---- */
    L = run("<div style='display:grid;grid-template-columns:100px 1fr;grid-template-rows:50px auto;gap:10px 20px;width:320px'><div id=a>1</div><div id=b>2</div><div id=c style='height:30px'>3</div><div id=d>4</div></div>", "", 800);
    a = find(L->root, "a"); b = find(L->root, "b");
    CHECK(a->x == 0 && a->y == 0 && a->w == 100 && a->h == 50);                                    /* a fixed row stretches its item */
    CHECK(b->x == 120 && b->w == 200 && b->h == 50);                                              /* column gap 20 */
    CHECK(find(L->root, "c")->y == 60 && find(L->root, "c")->h == 30 && find(L->root, "d")->y == 60 && find(L->root, "d")->x == 120);   /* row gap 10, the auto row takes its tallest item */
    L = run("<div style='display:grid;grid-template-columns:repeat(3,100px);width:300px'><div id=a style='grid-column:2 / 4;height:20px'></div><div id=b style='height:20px'></div><div id=c style='grid-column:1 / span 2;height:20px'></div></div>", "", 800);
    CHECK(find(L->root, "a")->x == 100 && find(L->root, "a")->w == 200 && find(L->root, "a")->y == 0);
    CHECK(find(L->root, "b")->x == 0 && find(L->root, "b")->y == 20);                             /* sparse auto placement: the cursor is past a, so b starts the next row */
    CHECK(find(L->root, "c")->x == 0 && find(L->root, "c")->w == 200 && find(L->root, "c")->y == 40);
    L = run("<div style='display:grid;grid-template-columns:100px 100px;width:200px'><div id=a style='grid-row:1 / span 2;height:40px'></div><div id=b style='height:10px'></div><div id=c style='height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "a")->h == 40 && find(L->root, "b")->x == 100 && find(L->root, "b")->y == 0 && find(L->root, "c")->x == 100 && find(L->root, "c")->y == 10);   /* the spanning item needs 40: the last row it covers grows */
    L = run("<div style='display:grid;grid-template-columns:50px 1fr 50px;grid-template-areas:\"h h h\" \"s m m\";width:300px'><div id=a style='grid-area:m;height:30px'></div><div id=b style='grid-area:h;height:20px'></div><div id=c style='grid-area:s;height:30px'></div></div>", "", 800);
    CHECK(find(L->root, "b")->x == 0 && find(L->root, "b")->w == 300 && find(L->root, "b")->y == 0);
    CHECK(find(L->root, "c")->x == 0 && find(L->root, "c")->w == 50 && find(L->root, "c")->y == 20);
    CHECK(find(L->root, "a")->x == 50 && find(L->root, "a")->w == 250 && find(L->root, "a")->y == 20);
    L = run("<div style='display:grid;grid-template-columns:200px 200px;grid-template-rows:100px;justify-items:center;align-items:end;width:400px'><div id=a style='width:60px;height:20px'></div><div id=b style='width:80px;height:40px;justify-self:start;align-self:center'></div></div>", "", 800);
    CHECK(find(L->root, "a")->x == 70 && find(L->root, "a")->y == 80);
    CHECK(find(L->root, "b")->x == 200 && find(L->root, "b")->y == 30);
    L = run("<div style='display:grid;grid-template-columns:auto 1fr;width:300px'><div id=a style='width:80px;height:10px'></div><div id=b style='height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "a")->w == 80 && find(L->root, "b")->x == 80 && find(L->root, "b")->w == 220);          /* an auto column is as wide as its item */
    L = run("<div style='display:grid;grid-template-columns:repeat(2,1fr);grid-auto-rows:25px;width:200px'><div id=a></div><div id=b></div><div id=c></div></div>", "", 800);
    CHECK(find(L->root, "c")->y == 25 && find(L->root, "c")->h == 25);
    L = run("<div style='display:grid;grid-template-columns:1fr 1fr 1fr;width:300px'><div id=a style='grid-column:-2 / -1;height:10px'></div><div id=b style='grid-column:2;grid-row:2;height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "a")->x == 200 && find(L->root, "a")->w == 100 && find(L->root, "b")->x == 100 && find(L->root, "b")->y == 10);
    L = run("<div style='display:grid;grid-template-columns:50px 50px;width:100px;height:100px;grid-template-rows:1fr 3fr'><div id=a></div><div id=b></div><div id=c></div></div>", "", 800);
    CHECK(find(L->root, "a")->h == 25 && find(L->root, "c")->y == 25 && find(L->root, "c")->h == 75);        /* fr rows share a definite height */
    L = run("<div><span id=s style='display:inline-grid;grid-template-columns:30px 30px'><span id=a style='display:block;height:5px'></span><span id=b style='display:block;height:5px'></span></span>text</div>", "", 800);
    CHECK(find(L->root, "b")->x == 30 && sane(L->root, 0));
    /* ---- a float met mid-line goes to the line's top; list markers sit beside floats ---- */
    L = run("<p style='margin:0;font:16px/20px monospace'>abc<span id=f style='float:left;width:30px;height:10px;display:block'></span> def</p>", "", 300);
    CHECK(find(L->root, "f")->y == 0 && find(L->root, "f")->x == 0);                       /* the float is at the top of the line it was met in, not below it */
    L = run("<p style='margin:0;font:16px/20px monospace'>abc<span id=f style='float:right;width:30px;height:10px;display:block'></span> def</p>", "", 300);
    CHECK(find(L->root, "f")->y == 0 && find(L->root, "f")->x == 270);
    L = run("<p style='margin:0;font:16px/20px monospace;width:100px'>abcde fghij<span id=f style='float:left;width:60px;height:10px;display:block'></span> kl</p>", "", 300);
    CHECK(find(L->root, "f")->y >= 20 && sane(L->root, 0));                                /* too wide for the rest of the line: below it, as before */
    L = run("<p style='margin:0;font:16px/20px monospace'>abc<span id=f style='float:left;clear:left;width:30px;height:10px;display:block'></span></p>", "", 300);
    CHECK(sane(L->root, 0));
    L = run("<div style='float:left;width:50px;height:50px'></div><ul style='margin:0;padding:0 0 0 40px'><li id=i>item</li></ul>", "", 300);
    {
        const struct b_box *li = find(L->root, "i"), *mk = li->first;
        CHECK(mk->kind == BK_MARKER && 40 + li->x + b_box_content_x(li) + mk->x + mk->w == 50 - 6);       /* the marker sits 6 px before the text, which starts after the float (not at the ul's own edge) */
    }
    L = run("<ul style='margin:0;padding:0 0 0 40px'><li id=i>item</li></ul>", "", 300);
    CHECK(find(L->root, "i")->first->x < 0 && find(L->root, "i")->first->x > -20);          /* without a float: just left of the text */
    /* ---- grid shorthands, grid-auto-columns, grid-auto-flow ---- */
    L = run("<div style='display:grid;grid-template:40px auto / 100px 1fr;width:300px'><div id=a></div><div id=b></div><div id=c style='height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "a")->h == 40 && find(L->root, "a")->w == 100 && find(L->root, "b")->x == 100 && find(L->root, "b")->w == 200 && find(L->root, "c")->y == 40);     /* rows / columns */
    L = run("<div style='display:grid;grid-template:\"h h\" 30px \"s m\" 1fr / 60px 1fr;width:200px;height:100px'><div id=a style='grid-area:m'></div><div id=b style='grid-area:h'></div><div id=c style='grid-area:s'></div></div>", "", 800);
    CHECK(find(L->root, "b")->w == 200 && find(L->root, "b")->h == 30 && find(L->root, "a")->x == 60 && find(L->root, "a")->y == 30 && find(L->root, "a")->h == 70 && find(L->root, "c")->w == 60);   /* areas with row sizes */
    L = run("<div style='display:grid;grid:auto-flow 20px / 50px 50px;width:100px'><div id=a></div><div id=b></div><div id=c></div></div>", "", 800);
    CHECK(find(L->root, "c")->y == 20 && find(L->root, "c")->h == 20 && find(L->root, "b")->x == 50);              /* grid: auto-flow <rows> / <columns> */
    L = run("<div style='display:grid;grid:50px 50px / auto-flow 30px;width:200px'><div id=a></div><div id=b></div><div id=c></div></div>", "", 800);
    CHECK(find(L->root, "c")->x == 30 && find(L->root, "c")->w == 30 && find(L->root, "b")->y == 50 && find(L->root, "b")->x == 0);     /* grid: <rows> / auto-flow <columns>: fills down, then a new column */
    L = run("<div style='display:grid;grid-template-rows:20px 20px;grid-auto-flow:column;grid-auto-columns:40px;grid-template-columns:10px;width:200px'><div id=a></div><div id=b></div><div id=c></div><div id=d></div><div id=e></div></div>", "", 800);
    CHECK(find(L->root, "a")->x == 0 && find(L->root, "b")->y == 20 && find(L->root, "c")->x == 10 && find(L->root, "c")->w == 40 && find(L->root, "e")->x == 50 && find(L->root, "e")->y == 0);   /* implicit columns */
    L = run("<div style='display:grid;grid-template-columns:50px 50px;grid-auto-flow:row dense;width:100px'><div id=a style='grid-column:span 2;height:10px'></div><div id=b style='grid-column:span 2;height:10px'></div><div id=c style='height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "c")->y == 20);                                          /* dense is accepted; the span-2 items fill their rows */
    L = run("<div style='display:grid;grid-template-columns:50px;grid-auto-flow:column dense;grid-auto-columns:1fr;width:150px'><div id=a style='height:10px'></div><div id=b style='height:10px'></div><div id=c style='height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "b")->x == 50 && find(L->root, "b")->w == 50 && find(L->root, "c")->x == 100 && sane(L->root, 0));                  /* fr implicit columns share the rest */
    L = run("<div style='display:grid;grid-template:none;grid:none;width:100px'><div id=a style='height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "a")->w == 100 && sane(L->root, 0));
    L = run("<div style='display:grid;grid-auto-flow:column;width:100px'><div id=a style='grid-row:3;height:10px'></div><div id=b style='height:10px'></div><div id=c style='height:10px'></div></div>", "", 800);
    CHECK(sane(L->root, 0));                                                     /* definite rows in column flow */
    {
        static char big[80000];
        size_t k = (size_t)snprintf(big, sizeof big, "<div style='display:grid;grid-auto-flow:column;grid-auto-columns:1px;width:300px'>");
        for (int i = 0; i < 1500; i++) k += (size_t)snprintf(big + k, sizeof big - k, "<div style='grid-column:span 3'></div>");
        L = run(big, "", 800);
        CHECK(sane(L->root, 0));                                                 /* more columns than the limit */
    }
    /* ---- :is() / :where() / :not() with lists ---- */
    L = run("<h1 id=a>x</h1><h2 id=b>x</h2><h3 id=c>x</h3><p id=d>x</p>", ":is(h1, h3){width:60px}", 800);
    CHECK(find(L->root, "a")->w == 60 && find(L->root, "c")->w == 60 && find(L->root, "b")->w != 60 && find(L->root, "d")->w != 60);
    L = run("<div class=k><p id=a class=x>x</p><p id=b class=y>x</p><p id=c class=z>x</p></div>", ".k > :not(.x, .y){width:50px}", 800);
    CHECK(find(L->root, "c")->w == 50 && find(L->root, "a")->w != 50 && find(L->root, "b")->w != 50);                        /* :not with a list */
    L = run("<p id=a class='x y'>x</p><p id=b class=x>x</p>", "p:not(.y):not(.q){width:40px}", 800);
    CHECK(find(L->root, "b")->w == 40 && find(L->root, "a")->w != 40);                                                        /* two :not in one compound both count */
    L = run("<p id=a class=x>x</p>", "p:where(.x){width:30px}p.x{width:20px}", 800);
    CHECK(find(L->root, "a")->w == 20);                                                                                       /* :where has no specificity */
    L = run("<p id=a class=x>x</p>", "p.x{width:20px}p:is(.x, #a){width:30px}", 800);
    CHECK(find(L->root, "a")->w == 30);                                                                                       /* :is takes the most specific argument (#a) */
    L = run("<p id=a class=x>x</p>", "p:is(.x .y){width:30px}p:is(){width:31px}p:is(,){width:32px}p:not(){width:33px}", 800);
    CHECK(find(L->root, "a")->w != 30 && find(L->root, "a")->w != 31 && find(L->root, "a")->w != 32 && find(L->root, "a")->w != 33);   /* unsupported / empty lists never match */
    L = run("<p id=a>x</p>", ":is(:is(:is(:is(:is(p)))))  {width:30px}:not(:not(:not(:not(p)))){width:31px}", 800);
    CHECK(sane(L->root, 0));                                                                                                  /* nesting is capped */
    L = run("<ul><li id=a>x<li id=b>x</ul>", "li:is(:first-child, :last-child):not([hidden]){width:25px}", 800);
    CHECK(find(L->root, "a")->w == 25 && find(L->root, "b")->w == 25);
    /* ---- ::before / ::after and counters ---- */
    {
        L = run("<p id=a style='margin:0'>text</p>", "", 800);
        int h0 = find(L->root, "a")->h;
        L = run("<p id=a style='margin:0'>text</p>", "#a::before{content:'';display:block;height:7px}#a::after{content:\"\";display:block;height:5px}", 800);
        CHECK(find(L->root, "a")->h == h0 + 12);                                                       /* both boxes exist and stack around the text */
        L = run("<p id=a style='margin:0'>text</p>", "#a:before{content:'';display:block;height:7px}", 800);
        CHECK(find(L->root, "a")->h == h0 + 7);                                                        /* the one-colon spelling */
        L = run("<p id=a style='margin:0'>text</p>", "#a::before{content:none;display:block;height:7px}#a::after{display:block;height:5px}", 800);
        CHECK(find(L->root, "a")->h == h0);                                                            /* no content: no box */
        L = run("<span id=a style='display:inline-block' data-n=''></span><span id=b style='display:inline-block' data-n='WWWW'></span>", "span::before{content:attr(data-n)}", 800);
        CHECK(find(L->root, "b")->w > find(L->root, "a")->w + 4);                                      /* attr() */
        L = run("<span id=a style='display:inline-block'></span>", "span::before{content:'\2022 \41'}", 800);
        CHECK(find(L->root, "a")->w > 0);                                                              /* escapes: a bullet and "A" */
        L = run("<p id=a style='margin:0;display:inline-block'>x</p><p id=b style='margin:0;display:inline-block'>x</p>", "p{counter-increment:c}#a{counter-reset:c 8}p::before{content:counter(c)}", 800);
        CHECK(find(L->root, "b")->w > find(L->root, "a")->w);                                          /* counters: 9, then 10 */
        L = run("<div id=d><p id=a style='margin:0'>x</p></div>", "#d::before{content:'';display:block;height:3px}#d>p:first-child{height:20px}", 800);
        CHECK(find(L->root, "a")->h == 20 && find(L->root, "a")->y == 3);                              /* the generated box is not a sibling for :first-child */
        L = run("<div id=d></div>", "#d:empty::after{content:'';display:block;height:4px}#d{margin:0}", 800);
        CHECK(find(L->root, "d")->h == 4);                                                             /* ... nor a child for :empty */
        L = run("<div id=d style='margin:0'>x<b>y</b></div>", "*::before{content:'-';color:red}*::after{content:'+'}b::before::after{content:'q'}::before::after{content:'z'}", 800);
        CHECK(sane(L->root, 0));                                                                       /* on everything; invalid combinations are ignored */
        L = run("<div id=d style='margin:0'>x</div>", "#d::before{content:'a'}#d::before{content:'bb'}#d:hover::before{content:'cc'}", 800);
        CHECK(sane(L->root, 0));
        L = run("<ul><li>a<li>b<li>c</ul>", "li{counter-increment:n}li::before{content:counter(n, upper-alpha) '.' counter(n, decimal-leading-zero) counters(n, '.') open-quote close-quote attr(zz)}", 800);
        CHECK(sane(L->root, 0));
        L = run("<div>t</div>", "div::before{content:counter(a) counter(b) counter(c) counter(d)}div{counter-reset:a b c d e f g h i j k l m n o p q r s t u v w x y z 1 2 3 4 5}", 800);
        CHECK(sane(L->root, 0));                                                                       /* more counters than are kept */
    }
    /* ---- custom properties and var() ---- */
    L = run("<div id=a>x</div>", ":root{--w:120px;--h:30px}#a{width:var(--w);height:var(--h)}", 800);
    CHECK(find(L->root, "a")->w == 120 && find(L->root, "a")->h == 30);                                   /* :root definitions, used anywhere below */
    L = run("<div id=o style='--w:50px'><div id=a>x</div></div>", "#a{width:var(--w)}", 800);
    CHECK(find(L->root, "a")->w == 50);                                                                    /* inherited from the parent's style attribute */
    L = run("<div id=o><div id=a>x</div></div><div id=p><div id=b>x</div></div>", "#o{--w:50px}#p{--w:70px}#a,#b{width:var(--w)}", 800);
    CHECK(find(L->root, "a")->w == 50 && find(L->root, "b")->w == 70);                                     /* each subtree its own value */
    L = run("<div id=a>x</div>", "#a{width:var(--nope, 33px)}", 800);
    CHECK(find(L->root, "a")->w == 33);                                                                    /* fallback */
    L = run("<div id=a>x</div>", "#a{width:60px;width:var(--nope)}", 800);
    CHECK(find(L->root, "a")->w == 60);                                                                    /* invalid at computed time: the declaration is dropped (the browser would reset to the inherited value; we keep the earlier one) */
    L = run("<div id=a>x</div>", ":root{--a:var(--b);--b:40px}#a{width:var(--a)}", 800);
    CHECK(find(L->root, "a")->w == 40);                                                                    /* a custom property built from another */
    L = run("<div id=a>x</div>", ":root{--a:var(--a)}#a{width:var(--a,25px);height:5px}", 800);
    CHECK(find(L->root, "a")->h == 5 && sane(L->root, 0));                                                 /* a cycle does not hang */
    L = run("<div id=a style='margin:var(--m)'>x</div>", ":root{--m:3px 7px}", 800);
    CHECK(find(L->root, "a")->x == 7);                                                                     /* a shorthand takes the whole value */
    L = run("<div id=a>x</div>", ":root{--c:rgb(255,0,0)}#a{background:var(--c);width:calc(var(--n,10px) * 2 + 4px)}", 800);
    CHECK(find(L->root, "a")->w == 24);                                                                    /* inside calc() and colours */
    L = run("<div id=a>x</div>", "#a{width:var(--x var(--y)}", 800);
    CHECK(sane(L->root, 0));                                                                               /* unbalanced */
    L = run("<div id=a>x</div>", "#a{--:5px;---y:1;width:var(--x,var(--y,var(--z,17px)))}", 800);
    CHECK(find(L->root, "a")->w == 17);                                                                    /* nested fallbacks */
    /* ---- grid named lines ---- */
    L = run("<div style='display:grid;grid-template-columns:[a] 50px [b] 100px [c] 50px [d];width:200px'><div id=x style='grid-column:b / d;height:10px'></div><div id=y style='grid-column:a / c;height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "x")->x == 50 && find(L->root, "x")->w == 150 && find(L->root, "y")->x == 0 && find(L->root, "y")->w == 150);                      /* names on both lines */
    L = run("<div style='display:grid;grid-template-columns:[main-start] 60px [side] 40px [main-end];width:100px'><div id=x style='grid-column:main;height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "x")->x == 0 && find(L->root, "x")->w == 100);                                    /* "main" = main-start / main-end */
    L = run("<div style='display:grid;grid-template-columns:repeat(3,[col] 40px);width:120px'><div id=x style='grid-column:col 2 / span 1;height:10px'></div><div id=y style='grid-column:col 3 / col 4;height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "x")->x == 40 && find(L->root, "x")->w == 40 && find(L->root, "y")->x == 80);          /* repeat() repeats the names; "col 2" is the second */
    L = run("<div style='display:grid;grid-template-columns:50px 50px;grid-template-rows:[top] 20px [mid] 30px [bot];width:100px'><div id=x style='grid-row:mid / bot;height:10px'></div><div id=y style='grid-row:top;height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "x")->y == 20 && find(L->root, "y")->y == 0);          /* rows */
    L = run("<div style='display:grid;grid-template-columns:50px 50px;grid-template-rows:10px 10px;grid-template-areas:\"h h\" \"s m\";width:100px'><div id=x style='grid-column:h-start / h-end;grid-row:s-start;height:10px'></div><div id=y style='grid-column:m-start;grid-row:1 / m-end;height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "x")->x == 0 && find(L->root, "x")->y == 10 && find(L->root, "y")->x == 50);          /* the -start / -end lines of areas */
    L = run("<div style='display:grid;grid-template-columns:[a] 50px [a] 50px;width:100px'><div id=x style='grid-column:a 2;height:10px'></div><div id=y style='grid-column:nope;height:10px'></div></div>", "", 800);
    CHECK(find(L->root, "x")->x == 50 && sane(L->root, 0));                                               /* a repeated name; an unknown name is auto */
    L = run("<div style='display:grid;grid-template-columns:[a b c d e f g h i j k l m n o p q r s t u v w x y z a1 b1 c1 d1 e1 f1 g1 h1 i1 j1 k1 l1 m1 n1 o1 p1 q1 r1 s1 t1 u1 v1 w1 x1 y1 z1 a2 b2 c2] 1fr [averyveryveryveryverylongnamethatdoesnotfit];width:100px'><div style='grid-column:z2;height:10px'></div></div>", "", 800);
    CHECK(sane(L->root, 0));                                                                              /* more names than are kept, a name too long to keep */
    /* ---- grid limits: many rows and items, hostile counts, place-items ---- */
    {
        static char big[40000];
        size_t k = (size_t)snprintf(big, sizeof big, "<div style='display:grid;grid-template-columns:repeat(3,50px);width:150px'>");
        for (int i = 0; i < 120; i++) k += (size_t)snprintf(big + k, sizeof big - k, "<div %s style='height:10px'></div>", i == 119 ? "id=z" : "");
        snprintf(big + k, sizeof big - k, "</div>");
        L = run(big, "", 800);
        CHECK(find(L->root, "z")->y == 390 && find(L->root, "z")->x == 100);                             /* 120 items in 3 columns: row 40 (was capped at 32 rows) */
        k = (size_t)snprintf(big, sizeof big, "<div style='display:grid;grid-template-columns:1fr 1fr;width:100px'>");
        for (int i = 0; i < 700; i++) k += (size_t)snprintf(big + k, sizeof big - k, "<i %s style='display:block;height:2px'></i>", i == 699 ? "id=z" : "");
        snprintf(big + k, sizeof big - k, "</div>");
        L = run(big, "", 800);
        CHECK(find(L->root, "z")->y == 698 && find(L->root, "z")->x == 50);                              /* all 700 items are placed (the old limit was 256) */
        L = run("<div id=g style='display:grid;grid-template-columns:repeat(100000,1px);grid-template-rows:repeat(100000,1px);width:300px'><div id=a></div><div id=b></div><div id=c></div></div>", "", 800);
        CHECK(find(L->root, "b")->x == 1 && find(L->root, "c")->x == 2 && find(L->root, "g")->h >= 1 && sane(L->root, 0));           /* tracks are capped, not expanded */
        L = run("<div style='display:grid;grid-template-columns:50px 50px;width:100px'><div id=a style='grid-column:1 / span 99999;grid-row:span 99999;height:5px'></div><div id=b style='grid-column:99999;grid-row:-99999'></div><div id=c></div></div>", "", 800);
        CHECK(sane(L->root, 0));                                                                         /* spans and lines far beyond the grid */
        L = run("<div style='display:grid;grid-template-columns:200px;grid-template-rows:60px;place-items:center end;width:200px'><div id=a style='width:40px;height:10px'></div></div>", "", 800);
        CHECK(find(L->root, "a")->x == 160 && find(L->root, "a")->y == 25);                               /* place-items: align = center, justify = end */
        L = run("<div style='display:grid;grid-template-columns:200px;grid-template-rows:60px;place-items:center;width:200px'><div id=a style='width:40px;height:10px'></div><div style='place-self:start end'></div></div>", "", 800);
        CHECK(find(L->root, "a")->x == 80 && find(L->root, "a")->y == 25);
    }
    L = run("<div id=a style='width:calc(100% - 40px);height:10px'></div>", "", 500);
    CHECK(find(L->root, "a")->w == 460);                             /* calc() with a percentage */
    /* ---- colspan: the spanning cell gets the width of the columns it spans, its text does not wrap ---- */
    L = run("<table><tr><td>a</td><td>b</td></tr><tr><td id=w colspan=2>wide text here</td></tr></table>", "", 800);
    b = find(L->root, "w");
    CHECK(b && b->h <= lh + 2);
    CHECK(sane(L->root, 0));
    /* ---- inline horizontal margin / padding ---- */
    L = run("<div id=d><span style='margin-left:10px;padding-left:5px'>a</span></div>", "", 800);
    b = find(L->root, "d");
    CHECK(b->first && b->first->first && b->first->last->kind == BK_TEXT && b->first->last->x == 15);
    CHECK(sane(L->root, 0));
    /* ---- position: absolute / fixed ---- */
    L = run("<div id=p style='position:relative;width:200px;height:100px;padding:10px'><div id=a style='position:absolute;left:5px;top:7px;width:40px;height:20px'></div></div>", "", 800);
    a = find(L->root, "a"); b = find(L->root, "p");
    CHECK(a->parent == b && a->pos == BP_ABS);                       /* a child of its containing block ... */
    CHECK(a->x == 5 - 10 && a->y == 7 - 10 && a->w == 40 && a->h == 20);   /* ... measured from the padding box */
    CHECK(b->h == 120 && sane(L->root, 0));                          /* and taken out of the flow */
    L = run("<div id=p style='position:relative'><div id=a style='position:absolute;top:0;left:0;width:50px;height:50px'></div><div id=b>text</div></div>", "", 800);
    CHECK(find(L->root, "b")->y == 0 && find(L->root, "p")->h == lh);
    L = run("<div id=p style='position:relative;width:200px;height:100px'><div id=a style='position:absolute;right:10px;bottom:5px;width:40px;height:20px'></div></div>", "", 800);
    a = find(L->root, "a");
    CHECK(a->x == 150 && a->y == 75);
    L = run("<div id=p style='position:relative;width:200px;height:100px'><div id=a style='position:absolute;left:10px;right:20px;top:0;bottom:0'></div></div>", "", 800);
    a = find(L->root, "a");
    CHECK(a->x == 10 && a->w == 170 && a->h == 100);                 /* both offsets: stretches (overlays) */
    L = run("<div id=p style='position:relative'><div style='height:30px'></div><div id=a style='position:absolute;width:10px;height:10px'></div></div>", "", 800);
    a = find(L->root, "a");
    CHECK(a->x == 0 && a->y == 30);                                  /* no offsets: static position */
    L = run("<div id=p style='position:relative;width:300px'><span id=a style='position:absolute;left:0;top:0'>Hello</span></div>", "", 800);
    a = find(L->root, "a");
    CHECK(a->w == W("Hello") && a->parent == find(L->root, "p"));    /* shrink to fit */
    L = run("<div style='height:50px'></div><div><div id=a style='position:absolute;top:5px;left:6px;width:10px;height:10px'></div></div>", "", 800);
    a = find(L->root, "a");
    CHECK(a->parent == L->root && a->x == 6 && a->y == 5);           /* no positioned ancestor: the root */
    L = run("<div id=a style='position:fixed;bottom:0;right:0;width:100px;height:40px'></div>", "", 800);
    a = find(L->root, "a");
    CHECK(a->pos == BP_FIXED && a->x == 700 && a->y == 560);         /* viewport 800x600 */
    b_layout_scroll(L, 0, 250);
    CHECK(a->y == 810 && a->x == 700);                               /* page coordinates follow the scroll: stays put on screen */
    b_layout_scroll(L, 0, 0);
    CHECK(a->y == 560);
    L = run("<div id=p style='position:relative'>in flow<div id=n style='position:absolute;z-index:-1;width:5px;height:5px'></div><div id=h style='position:absolute;z-index:5;width:5px;height:5px'></div><div id=m style='position:absolute;z-index:2;width:5px;height:5px'></div></div>", "", 800);
    b = find(L->root, "p");
    CHECK(b->first == find(L->root, "n"));                           /* negative z-index: behind the content */
    CHECK(b->last == find(L->root, "h") && find(L->root, "m")->next == find(L->root, "h"));   /* positive: in z order, last on top */
    L = run("<div style='display:flex'><div id=a style='position:absolute;left:3px;top:4px;width:9px;height:9px'></div><div id=b style='flex:1'>x</div></div>", "", 800);
    CHECK(find(L->root, "b")->x == 0 && find(L->root, "a")->pos == BP_ABS);   /* not a flex item */
    L = run("<div id=o style='position:relative;overflow:hidden;width:100px;height:50px'><div style='position:relative'><div id=a style='position:absolute;left:80px;top:0;width:100px;height:10px'></div></div></div>", "", 800);
    CHECK(sane(L->root, 0) && find(L->root, "a")->w == 100);         /* nested containing blocks */
    L = run("<div style='height:50px'></div><div id=w><div id=s style='position:sticky;top:10px;height:20px'></div><div style='height:300px'></div></div><div style='height:800px'></div>", "", 800);
    {   /* position:sticky: follows the viewport top, stops at the bottom of its parent */
        struct b_box *sb = (struct b_box *)find(L->root, "s");
        int y0 = sb->y;
        b_layout_scroll(L, 0, 20);
        CHECK(sb->y == y0);                                              /* not yet at its threshold */
        b_layout_scroll(L, 0, 150);
        int y150 = sb->y;
        b_layout_scroll(L, 0, 160);
        CHECK(y150 > y0 && sb->y == y150 + 10);                          /* now it follows the scroll one to one */
        b_layout_scroll(L, 0, 2000);
        CHECK(sb->y + sb->h == 320);                                     /* clamped inside the parent (20 + 300) */
        b_layout_scroll(L, 0, 0);
        CHECK(sb->y == y0);
    }
    /* position:sticky with bottom: held at the bottom of the viewport until its natural place comes into view; never above its container */
    L = run("<div id=w><div style='height:1000px'></div><div id=s style='position:sticky;bottom:10px;height:20px'></div></div><div style='height:800px'></div>", "", 800);
    {
        struct b_box *sb = (struct b_box *)find(L->root, "s");
        CHECK(sb->y == 1000 - (1000 - (600 - 10 - 20)));                  /* at scroll 0 it sits at the viewport bottom: 600 - 10 - 20 */
        b_layout_scroll(L, 0, 200);
        CHECK(sb->y == 200 + 570);
        b_layout_scroll(L, 0, 600);
        CHECK(sb->y == 1000);                                            /* its own place is in view: it stays there */
        b_layout_scroll(L, 0, 0);
        CHECK(sb->y == 570);
    }
    /* left and right: follow the horizontal scroll inside the container */
    L = run("<div id=w style='width:2000px'><div id=s style='position:sticky;left:5px;width:50px;height:10px'></div></div>", "", 800);
    {
        struct b_box *sb = (struct b_box *)find(L->root, "s");
        b_layout_scroll(L, 100, 0);
        CHECK(sb->x == 105);
        b_layout_scroll(L, 5000, 0);
        CHECK(sb->x == 1950);                                            /* stops at the right end of its container */
        b_layout_scroll(L, 0, 0);
        CHECK(sb->x == 5);                                               /* left:5px holds it 5 px from the window edge even unscrolled */
    }
    L = run("<div id=w style='width:2000px'><div id=s style='position:sticky;right:5px;width:50px;height:10px;margin-left:1000px'></div></div>", "", 800);
    {
        struct b_box *sb = (struct b_box *)find(L->root, "s");
        CHECK(sb->x == 800 - 5 - 50);                                    /* natural place 1000 is right of the window: held at its right edge */
        b_layout_scroll(L, 400, 0);
        CHECK(sb->x == 1000 + 0);                                        /* 1000 is now at window x 600: it lies in view, so it stays */
    }
    /* inside an overflow:auto box: sticks to that box's top while its content scrolls; a nested one stops at its container's end */
    L = run("<div id=o style='height:100px;overflow:auto'><div style='height:20px'></div><div id=s style='position:sticky;top:0;height:10px'></div><div style='height:400px'></div></div>", "", 800);
    {
        struct b_box *sb = (struct b_box *)find(L->root, "s");
        struct b_scroller *sc = L->scrollers;
        CHECK(sc && sb->y == 20);
        b_scroller_set(sc, 10);
        CHECK(sb->y == 10);                                              /* still moving with the content */
        b_scroller_set(sc, 60);
        CHECK(sb->y == 0);                                               /* held at the top of the box */
        b_scroller_set(sc, 330);
        CHECK(sb->y == 0);
        b_scroller_set(sc, 0);
        CHECK(sb->y == 20);
    }
    L = run("<div id=o style='height:100px;overflow:auto'><div style='height:20px'></div><div id=w><div id=s style='position:sticky;top:0;height:10px'></div><div style='height:100px'></div></div><div style='height:300px'></div></div>", "", 800);
    {
        struct b_box *sb = (struct b_box *)find(L->root, "s");
        struct b_scroller *sc = L->scrollers;
        b_scroller_set(sc, 60);
        CHECK(sb->y == 40);                                              /* 60 - 20 down inside its container */
        b_scroller_set(sc, 200);
        CHECK(sb->y == 100);                                             /* the container (110 high) ends: it stops at its bottom */
        b_scroller_set(sc, 0);
        CHECK(sb->y == 0);
    }

    b_layout_free(&lay); have_lay = 0;
    if (doc) { b_doc_free(doc); doc = 0; }
    (void)bt_verbose;
}
