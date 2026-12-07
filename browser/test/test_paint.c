/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include <time.h>
#include "../paint.h"
#include "../form.h"

#define SW 240
#define SH 160
static uint32_t pix[SW * SH];
static struct ntos_surface surf = { pix, SW, SH, SW, 0 };

static struct b_doc *doc;
static struct b_styles st;
static struct b_layout lay;
static int have;
static uint32_t img_px[4 * 4];

static int img_cb(void *u, const struct b_node *n, int *w, int *h) { (void)u; (void)n; *w = 4; *h = 4; return 1; }
static const struct b_layout_env lenv = { img_cb, 0 };
static int pix_cb(void *u, const struct b_node *n, const uint32_t **px, int *w, int *h, int *stride)
{
    (void)u;
    const char *src = b_attr(n, "src");
    if (!src || strcmp(src, "a.png")) return 0;
    *px = img_px; *w = 4; *h = 4; *stride = 4;
    return 1;
}
static struct b_doc *sdoc;
static int svg_cb(void *u, const struct b_node *n, const struct b_node **sv)
{
    (void)u;
    const char *src = b_attr(n, "src");
    const struct b_style *st = b_node_style(n);
    if (!src && st) src = st->bg_image;
    if (!src || strcmp(src, "a.svg")) return 0;
    if (!sdoc) {
        static const char t[] = "<svg viewBox='0 0 10 10' width='10' height='10'><rect width='10' height='10' fill='#f00'/></svg>";
        sdoc = b_html_parse(&bt_mem, (const uint8_t *)t, sizeof t - 1, 0, 0);
    }
    for (const struct b_node *c = sdoc->root->first; c; c = c->first) { if (c->tag == B_T_svg) { *sv = c; return 1; } if (!c->first) break; }
    return 0;
}
static const struct b_paint_env penv = { pix_cb, 0, svg_cb, 0 };

static struct b_layout *run(const char *body, const char *css)
{
    if (have) b_layout_free(&lay);
    if (doc) b_doc_free(doc);
    static char buf[600000];
    snprintf(buf, sizeof buf, "<html><head><style>body{margin:0}%s</style></head><body>%s</body></html>", css, body);
    doc = b_html_parse(&bt_mem, (const uint8_t *)buf, strlen(buf), 0, 0);
    b_style_document(&st, doc, SW, SH, 0, 0, 0);
    b_layout_document(&lay, &bt_mem, &st, SW, SH, &lenv, 0);
    have = 1;
    return &lay;
}

static struct b_view view(void)
{
    struct b_view v;
    memset(&v, 0, sizeof v);
    v.theme = &ntos_theme_light;
    return v;
}

static void render(struct b_layout *L, const struct b_view *v)
{
    struct ntos_gc gc;
    ntos_gc_init(&gc, &surf);
    b_paint(&gc, L, v, &penv);
}

static int count_not(int x, int y, int w, int h, uint32_t c)
{
    int n = 0;
    for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++) if (pix[j * SW + i] != c) n++;
    return n;
}

/* worst-case nesting under a bounded stack: see the Windows thread in test_stack() */
#ifdef _WIN32
#include <windows.h>
static struct b_layout stack_lay;
static int stack_ok;
static DWORD WINAPI stack_thread(LPVOID arg)
{
    (void)arg;
    static char deep[400000];
    size_t k = 0;
    for (int i = 0; i < 400; i++) k += (size_t)snprintf(deep + k, sizeof deep - k, "<div style='padding:1px;border:1px solid;overflow:hidden'><ul><li><table><tr><td><div style='display:flex'><div style='float:left'><span>");
    k += (size_t)snprintf(deep + k, sizeof deep - k, "text <b>x</b>");
    struct b_doc *d = b_html_parse(&bt_mem, (const uint8_t *)deep, k, 0, 0);
    struct b_styles s2;
    b_style_document(&s2, d, SW, SH, 0, 0, 0);
    b_layout_document(&stack_lay, &bt_mem, &s2, SW, SH, 0, 0);
    struct b_view v = view();
    render(&stack_lay, &v);
    struct b_hit h;
    b_hit_test(&stack_lay, 5, 5, &h);
    struct b_pos pa, pb;
    char out[64];
    if (b_nearest_pos(&stack_lay, 0, 0, &pa) && b_nearest_pos(&stack_lay, 9999, 9999, &pb)) b_extract_text(&stack_lay, pa, pb, out, sizeof out);
    b_find_count(&stack_lay, "x");
    b_layout_free(&stack_lay);
    b_doc_free(d);
    stack_ok = 1;
    return 0;
}
static void test_stack(void)
{
    /* the same parse/layout/paint pipeline on a 256 KiB thread stack (the size the app gives its worker). Under
     * ASan frames are several times larger than in the -Os build, so passing here leaves headroom. */
    const char *e = getenv("BT_STACK_KB");
    HANDLE t = CreateThread(0, (SIZE_T)(e ? atoi(e) : 256) * 1024, stack_thread, 0, STACK_SIZE_PARAM_IS_A_RESERVATION, 0);
    CHECK(t != 0);
    if (t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
    CHECK(stack_ok);
}
#else
static void test_stack(void) {}
#endif

static void test_radius(void)
{
    struct b_view v = view();
    struct b_layout *L;
    const uint32_t RED = 0xFFFF0000u, BLUE = 0xFF0000FFu;
#define NRED(c) ((c) >> 16 & 255) > 235 && ((c) >> 8 & 255) < 20 && ((c) & 255) < 20
#define NBLUE(c) ((c) & 255) > 235 && ((c) >> 8 & 255) < 20 && ((c) >> 16 & 255) < 20
    L = run("<div style='width:60px;height:40px;background:rgb(255,0,0);border-radius:10px'></div>", "");
    render(L, &v);
    CHECK(pix[0] != RED && pix[0] != (uint32_t)0 && pix[20 * SW + 30] == RED && pix[0 * SW + 30] == RED && pix[20 * SW + 0] == RED);       /* the corner pixel is not red, the sides and the middle are */
    CHECK(pix[39 * SW + 59] != RED && pix[39 * SW + 30] == RED && NRED(pix[5 * SW + 57]));                                                   /* bottom-right corner too */
    L = run("<div style='width:40px;height:40px;background:rgb(255,0,0);border-radius:50%'></div>", "");
    render(L, &v);
    CHECK(pix[0] != RED && pix[39 * SW + 39] != RED && pix[20 * SW + 20] == RED && NRED(pix[20 * SW + 0]) && pix[0 * SW + 20] == RED && pix[5 * SW + 5] != RED);   /* a circle */
    L = run("<div style='width:60px;height:40px;background:rgb(255,0,0);border:4px solid rgb(0,0,255);border-radius:12px;box-sizing:border-box'></div>", "");
    render(L, &v);
    CHECK(pix[0] != BLUE && pix[0] != RED && pix[0 * SW + 30] == BLUE && NBLUE(pix[20 * SW + 0]) && pix[39 * SW + 30] == BLUE && NBLUE(pix[20 * SW + 59]) && pix[20 * SW + 30] == RED);   /* a rounded border ring */
    L = run("<div style='width:40px;height:20px;background:rgb(255,0,0);border-radius:1000px'></div>", "");
    render(L, &v);
    CHECK(pix[0] != RED && pix[10 * SW + 20] == RED && pix[10 * SW + 0] != 0 && pix[0 * SW + 20] == RED);                                      /* clamped to a pill */
    L = run("<div style='width:60px;height:40px;background:rgb(255,0,0);border-top-left-radius:20px'></div>", "");
    render(L, &v);
    CHECK(pix[0] != RED && pix[39 * SW + 0] == RED && NRED(pix[0 * SW + 57]) && NRED(pix[39 * SW + 57]));                                     /* one corner only */
    L = run("<div style='width:60px;height:40px;background:rgb(255,0,0);border-radius:0 20px'></div>", "");
    render(L, &v);
    CHECK(pix[0] == RED && pix[0 * SW + 59] != RED && pix[39 * SW + 0] != RED && NRED(pix[39 * SW + 57]));                                    /* two values: top-left/bottom-right, top-right/bottom-left */
    L = run("<div id=a style='width:60px;height:40px;background:rgb(255,0,0);border-radius:5px / 50%'><div style='border-radius:inherit;height:5px;background:rgb(0,0,255)'></div></div>", "");
    render(L, &v);
    CHECK(pix[0] != RED && pix[20 * SW + 30] == RED);                                                                                          /* the slash part is ignored; inherit */
    L = run("<div style='width:60px;height:40px;background:rgba(255,0,0,0.5);border-radius:15px'></div>", "");
    render(L, &v);
    CHECK(pix[20 * SW + 30] != RED && pix[20 * SW + 30] != pix[0]);                                                                              /* translucent colour is blended once, not doubled in the overlap */
    for (int i = 0; i < 16; i++) img_px[i] = RED;
    L = run("<img src=a.png width=40 height=40 style='border-radius:50%'><img src=a.png width=40 height=40 style='border-radius:8px;margin-left:5px'>", "");
    render(L, &v);
    CHECK(pix[20 * SW + 20] == RED && pix[0] != RED && pix[39 * SW + 39] != RED && NRED(pix[0 * SW + 20]) && NRED(pix[20 * SW + 0]));          /* an image with round corners */
    CHECK(pix[0 * SW + 45] != RED && NRED(pix[20 * SW + 65]) && NRED(pix[0 * SW + 75]));
    L = run("<div style='width:3px;height:3px;background:rgb(255,0,0);border:2px solid rgb(0,0,255);border-radius:99px'></div><div style='width:0;height:0;border-radius:5px'></div><div style='height:1px;border-radius:7px;border:3px solid'></div>", "");
    render(L, &v);                                                                                                                              /* tiny and empty boxes */
    CHECK(1);
}

static void test_shadow(void)
{
    struct b_view v = view();
    struct b_layout *L;
    const uint32_t RED = 0xFFFF0000u;
    L = run("<div style='margin:20px;width:40px;height:30px;background:rgb(0,0,255);box-shadow:10px 10px 8px rgb(0,0,0)'></div>", "");
    render(L, &v);
    uint32_t canvas = pix[150 * SW + 200], sh = pix[56 * SW + 66], inside = pix[30 * SW + 30], tl = pix[14 * SW + 14];
    CHECK((sh >> 16 & 255) < 150 && (sh >> 16 & 255) == (sh >> 8 & 255) && sh != canvas);                  /* grey under the lower right */
    CHECK(inside == 0xFF0000FFu && tl == canvas);                                                         /* the box itself and the far corner are untouched */
    L = run("<div style='margin:20px;width:40px;height:30px;box-shadow:0 0 0 5px rgb(255,0,0)'></div>", "");
    render(L, &v);
    CHECK(pix[35 * SW + 17] == RED && pix[35 * SW + 62] == RED && pix[35 * SW + 30] == pix[150 * SW + 200] && pix[35 * SW + 12] == pix[150 * SW + 200]);   /* spread: a 5 px ring, no fill under a transparent box */
    L = run("<div style='margin:20px;width:40px;height:30px;box-shadow:inset 0 0 5px red, 0 0 0 3px rgb(255,0,0), 0 0 0 6px rgb(0,0,255)'></div>", "");
    render(L, &v);
    CHECK(pix[35 * SW + 19] == RED && (pix[35 * SW + 15] & 255) > 235 && (pix[35 * SW + 15] >> 16 & 255) < 60);                                   /* layers: the first on top; inset is skipped */
    L = run("<div style='margin:20px;width:40px;height:30px;box-shadow:0 0 0 5px red;box-shadow:none'></div>", "");
    render(L, &v);
    CHECK(pix[35 * SW + 17] == pix[150 * SW + 200]);
    L = run("<div style='margin:20px;width:40px;height:30px;box-shadow:0 0 0 5px red;box-shadow:garbage 1px'></div>", "");
    render(L, &v);
    CHECK(pix[35 * SW + 17] == RED);                                                                       /* an invalid value is dropped */
    L = run("<div style='margin:20px;width:10px;height:10px;box-shadow:0 0 0 -9px red,0 0 99999px 99999px red;box-shadow:1px 1px 1px 1px 1px 1px'></div><div style='width:9999px;height:9999px;box-shadow:0 0 30px black'></div>", "");
    render(L, &v);
    CHECK(1);
}

static void test_gradient(void)
{
    struct b_view v = view();
    struct b_layout *L;
    /* to right: red -> blue */
    L = run("<div style='width:100px;height:20px;background:linear-gradient(to right, rgb(255,0,0), rgb(0,0,255))'></div>", "");
    render(L, &v);
    uint32_t l = pix[10 * SW + 1], m = pix[10 * SW + 50], r = pix[10 * SW + 98];
    CHECK((l >> 16 & 255) > 240 && (l & 255) < 15);
    CHECK((m >> 16 & 255) > 110 && (m >> 16 & 255) < 145 && (m & 255) > 110 && (m & 255) < 145);
    CHECK((r >> 16 & 255) < 15 && (r & 255) > 240);
    CHECK(pix[1 * SW + 50] == pix[18 * SW + 50]);
    /* 180deg default: top to bottom; stop positions */
    L = run("<div style='width:20px;height:100px;background:linear-gradient(rgb(255,0,0) 50%, rgb(0,255,0) 50%)'></div>", "");
    render(L, &v);
    CHECK((pix[10 * SW + 5] >> 16 & 255) > 240 && (pix[90 * SW + 5] >> 8 & 255) > 240);
    /* 45deg: bottom-left darkest stop colour, top-right the last */
    L = run("<div style='width:100px;height:100px;background:linear-gradient(45deg, rgb(0,0,0), rgb(255,255,255))'></div>", "");
    render(L, &v);
    CHECK((pix[97 * SW + 2] & 255) < 20 && (pix[2 * SW + 97] & 255) > 235);
    /* radial: centre is the first stop, the corner the last */
    L = run("<div style='width:100px;height:100px;background:radial-gradient(circle, rgb(255,255,255), rgb(0,0,0))'></div>", "");
    render(L, &v);
    CHECK((pix[50 * SW + 50] & 255) > 240 && (pix[1 * SW + 1] & 255) < 15);
    /* repeating: 20px red / 20px blue stripes */
    L = run("<div style='width:100px;height:20px;background:repeating-linear-gradient(to right, rgb(255,0,0) 0, rgb(255,0,0) 10px, rgb(0,0,255) 10px, rgb(0,0,255) 20px)'></div>", "");
    render(L, &v);
    CHECK(pix[10 * SW + 5] == 0xffff0000u && pix[10 * SW + 15] == 0xff0000ffu && pix[10 * SW + 25] == 0xffff0000u && pix[10 * SW + 35] == 0xff0000ffu && pix[10 * SW + 85] == 0xffff0000u);
    /* conic: hard quarters, clockwise from the top (red, green, blue, yellow) */
    L = run("<div style='width:100px;height:100px;background:conic-gradient(rgb(255,0,0) 0 25%, rgb(0,255,0) 0 50%, rgb(0,0,255) 0 75%, rgb(255,255,0) 0)'></div>", "");
    render(L, &v);
    CHECK(pix[25 * SW + 75] == 0xffff0000u && pix[75 * SW + 75] == 0xff00ff00u && pix[75 * SW + 25] == 0xff0000ffu && pix[25 * SW + 25] == 0xffffff00u);
    L = run("<div style='width:100px;height:100px;background:conic-gradient(from 90deg, rgb(255,0,0) 0 25%, rgb(0,255,0) 0)'></div>", "");
    render(L, &v);
    CHECK(pix[75 * SW + 75] == 0xffff0000u && pix[25 * SW + 75] == 0xff00ff00u);
    /* shorthand and a nonsense gradient fall back to the flat colour */
    L = run("<div style='width:40px;height:40px;background:linear-gradient(to bottom, rgb(0,0,255), rgb(0,255,0))'></div>", "");
    render(L, &v);
    CHECK((pix[1 * SW + 5] & 255) > 240);
}

/* a hostile SVG draws what its budget allows and returns: huge element counts, <use> chains that fan out, screen-sized gradient rects */
/* the work budget belongs to the paint pass, not to one SVG: many heavy SVGs together stop at the limit, and the next pass starts fresh */
static void test_svg_frame_budget(void)
{
    struct b_view v = view();
    static char big[300000];
    size_t k = 0;
    for (int s = 0; s < 4; s++) {
        k += (size_t)snprintf(big + k, sizeof big - k, "<svg width='10' height='5' style='display:block'>");
        for (int i = 0; i < 2000; i++) k += (size_t)snprintf(big + k, sizeof big - k, "<rect width='1' height='1'/>");
        k += (size_t)snprintf(big + k, sizeof big - k, "</svg>");
    }
    snprintf(big + k, sizeof big - k, "<svg width='20' height='10' style='display:block'><rect width='20' height='10' fill='#f00'/></svg>");
    struct b_layout *L = run(big, "");
    render(L, &v);
    CHECK(pix[22 * SW + 5] == 0xffffffffu);                                   /* the last one found the budget spent */
    render(L, &v);
    CHECK(pix[22 * SW + 5] == 0xffffffffu);                                   /* same every pass: deterministic, nothing carried over */
    L = run("<svg width='20' height='10' style='display:block'><rect width='20' height='10' fill='#f00'/></svg>", "");
    render(L, &v);
    CHECK(pix[5 * SW + 5] == 0xffff0000u);
}

static void test_svg_grad2(void)
{
    struct b_view v = view();
    struct b_layout *L;
    const uint32_t white = 0xffffffffu;
    #define RED(p) ((int)((p) >> 16 & 255))
    #define BLU(p) ((int)((p) & 255))
    /* spreadMethod: the gradient spans the left half only (x2 = 0.5); pad holds blue, repeat starts over, reflect runs back */
    const char *tmpl = "<svg width='100' height='10'><defs><linearGradient id='g' x2='0.5' spreadMethod='%s'><stop offset='0' stop-color='#f00'/><stop offset='1' stop-color='#00f'/></linearGradient></defs>"
                       "<rect width='100' height='10' fill='url(#g)'/></svg>";
    char doc[600];
    snprintf(doc, sizeof doc, tmpl, "pad");
    L = run(doc, ""); render(L, &v);
    CHECK(RED(pix[5 * SW + 2]) > 220 && BLU(pix[5 * SW + 70]) > 240 && RED(pix[5 * SW + 70]) < 15 && BLU(pix[5 * SW + 98]) > 240);
    snprintf(doc, sizeof doc, tmpl, "repeat");
    L = run(doc, ""); render(L, &v);
    CHECK(BLU(pix[5 * SW + 46]) > 200 && RED(pix[5 * SW + 53]) > 200 && BLU(pix[5 * SW + 96]) > 200);          /* blue at the end of the period, red again just after */
    snprintf(doc, sizeof doc, tmpl, "reflect");
    L = run(doc, ""); render(L, &v);
    CHECK(BLU(pix[5 * SW + 46]) > 200 && BLU(pix[5 * SW + 53]) > 200 && RED(pix[5 * SW + 97]) > 200);          /* blue on both sides of the fold, red at the far end */
    /* gradientTransform: shifted half a box to the right (bbox units), then rotated a quarter turn so the ramp runs downward */
    L = run("<svg width='100' height='10'><defs><linearGradient id='g' gradientTransform='translate(0.5 0)'><stop offset='0' stop-color='#f00'/><stop offset='1' stop-color='#00f'/></linearGradient></defs>"
            "<rect width='100' height='10' fill='url(#g)'/></svg>", "");
    render(L, &v);
    CHECK(RED(pix[5 * SW + 40]) > 240 && BLU(pix[5 * SW + 40]) < 15 && BLU(pix[5 * SW + 95]) > 90 && BLU(pix[5 * SW + 95]) < 140);
    L = run("<svg width='40' height='40'><defs><linearGradient id='g' gradientTransform='rotate(90)'><stop offset='0' stop-color='#f00'/><stop offset='1' stop-color='#00f'/></linearGradient></defs>"
            "<rect width='40' height='40' fill='url(#g)'/></svg>", "");
    render(L, &v);
    CHECK(RED(pix[2 * SW + 20]) > 200 && BLU(pix[37 * SW + 20]) > 200 && abs(RED(pix[20 * SW + 2]) - RED(pix[20 * SW + 37])) < 12);
    /* a gradient on the stroke */
    L = run("<svg width='100' height='20'><defs><linearGradient id='g'><stop offset='0' stop-color='#f00'/><stop offset='1' stop-color='#00f'/></linearGradient></defs>"
            "<line x1='0' y1='10' x2='100' y2='10' stroke='url(#g)' stroke-width='8'/></svg>", "");
    render(L, &v);
    CHECK(RED(pix[10 * SW + 3]) > 220 && BLU(pix[10 * SW + 96]) > 220 && pix[2 * SW + 50] == white && pix[18 * SW + 50] == white);
    /* clipPath: a rect, a circle, and a group clipped as a whole */
    L = run("<svg width='60' height='60'><defs><clipPath id='c'><rect x='10' y='10' width='20' height='20'/></clipPath></defs>"
            "<rect width='60' height='60' fill='#f00' clip-path='url(#c)'/></svg>", "");
    render(L, &v);
    CHECK(pix[20 * SW + 20] == 0xffff0000u && pix[5 * SW + 5] == white && pix[40 * SW + 40] == white && pix[20 * SW + 35] == white);
    L = run("<svg width='60' height='60'><defs><clipPath id='c'><circle cx='30' cy='30' r='20'/></clipPath></defs>"
            "<g clip-path='url(#c)'><rect width='60' height='30' fill='#f00'/><rect y='30' width='60' height='30' fill='#00f'/></g></svg>", "");
    render(L, &v);
    CHECK(pix[25 * SW + 30] == 0xffff0000u && pix[35 * SW + 30] == 0xff0000ffu && pix[2 * SW + 2] == white && pix[58 * SW + 58] == white && pix[30 * SW + 5] == white);
    /* the clip is in the clipped element's own coordinates (its transform moves it too); two shapes in a clipPath add up */
    L = run("<svg width='80' height='40'><defs><clipPath id='c'><rect width='10' height='10'/><rect x='20' width='10' height='10'/></clipPath></defs>"
            "<rect transform='translate(30 0)' width='40' height='40' fill='#f00' clip-path='url(#c)'/></svg>", "");
    render(L, &v);
    CHECK(pix[5 * SW + 35] == 0xffff0000u && pix[5 * SW + 55] == 0xffff0000u && pix[5 * SW + 45] == white && pix[5 * SW + 5] == white && pix[20 * SW + 35] == white);
    /* a clip-path naming nothing leaves the element unclipped... */
    L = run("<svg width='20' height='20'><rect width='20' height='20' fill='#f00' clip-path='url(#nope)'/></svg>", "");
    render(L, &v);
    CHECK(pix[10 * SW + 10] == 0xffff0000u);
    /* huge boxes: the scratch surfaces are two fixed 256 KB buffers worked in row chunks, bounded by the visible clip,
     * so a 1900x1900 clipped group with a gradient and nested clips costs time, never memory */
    clock_t t0 = clock();
    L = run("<svg width='1900' height='1900' style='display:block'><defs><clipPath id='c'><rect width='1900' height='1900'/></clipPath>"
            "<linearGradient id='g'><stop offset='0' stop-color='#f00'/><stop offset='1' stop-color='#00f'/></linearGradient></defs>"
            "<g clip-path='url(#c)'><g clip-path='url(#c)'><rect width='1900' height='1900' fill='url(#g)' clip-path='url(#c)'/></g></g></svg>", "");
    render(L, &v);
    CHECK(pix[5 * SW + 5] != 0xffffffffu);                                    /* drawn at the visible corner */
    L = run("<svg width='10000' height='10000' style='display:block'><defs><clipPath id='c'><rect width='10000' height='10000'/></clipPath></defs>"
            "<rect width='10000' height='10000' fill='#f00' clip-path='url(#c)'/></svg>", "");
    render(L, &v);                                                            /* over the 2000 px limit: not drawn at all */
    CHECK(pix[5 * SW + 5] == 0xffffffffu);
    CHECK(clock() - t0 < 5 * CLOCKS_PER_SEC);
    #undef RED
    #undef BLU
}

static void test_svg_hostile(void)
{
    struct b_view v = view();
    static char big[500000];
    size_t k = (size_t)snprintf(big, sizeof big, "<svg width='200' height='100'><defs><linearGradient id='g'><stop offset='0' stop-color='#f00'/><stop offset='1' stop-color='#00f'/></linearGradient>"
                                "<g id='a'><rect width='1' height='1'/><rect width='1' height='1'/><rect width='1' height='1'/><rect width='1' height='1'/></g>"
                                "<g id='b'><use href='#a'/><use href='#a'/><use href='#a'/><use href='#a'/></g><g id='c'><use href='#b'/><use href='#b'/><use href='#b'/><use href='#b'/></g>"
                                "<g id='d'><use href='#c'/><use href='#c'/><use href='#c'/><use href='#c'/></g></defs>");
    for (int i = 0; i < 4000 && k + 200 < sizeof big; i++) k += (size_t)snprintf(big + k, sizeof big - k, "<rect width='200' height='100' fill='url(#g)'/><use href='#d'/><path d='M0 0 L200 100 L0 100 Z M10 10 L190 90 L10 90 Z' stroke='red' stroke-width='3'/>");
    snprintf(big + k, sizeof big - k, "</svg>");
    clock_t t0 = clock();
    struct b_layout *L = run(big, "");
    render(L, &v);
    double secs = (double)(clock() - t0) / CLOCKS_PER_SEC;
    CHECK(secs < 5.0);                                                        /* under the sanitizer builds this is the loose bound; plain builds take well under a second */
    /* a use that refers to itself or to its ancestor terminates */
    L = run("<svg width='40' height='40'><g id='x'><use href='#x'/><rect width='10' height='10' fill='red'/></g><use href='#x'/></svg>", "");
    render(L, &v);
    CHECK(pix[5 * SW + 5] == 0xffff0000u);
}

static void test_bg_image(void)
{
    struct b_view v = view();
    struct b_layout *L;
    const uint32_t red = 0xffff0000u;
    /* an SVG <img> is drawn at the size the box has (the file says 10x10, the box 40x20): scaled up to 20x20 and centred (meet) */
    L = run("<img src='a.svg' width='40' height='20'>", "");
    render(L, &v);
    CHECK(pix[2 * SW + 12] == red && pix[18 * SW + 28] == red && pix[10 * SW + 5] == 0xffffffffu && pix[10 * SW + 60] == 0xffffffffu);
    /* a CSS background: repeats at its intrinsic size by default */
    L = run("<div style='width:50px;height:30px;background:url(a.svg)'></div>", "");
    render(L, &v);
    CHECK(pix[5 * SW + 5] == red && pix[25 * SW + 45] == red && pix[5 * SW + 60] == 0xffffffffu);
    /* no-repeat, positioned at the right edge */
    L = run("<div style='width:50px;height:30px;background:url(a.svg) no-repeat right top'></div>", "");
    render(L, &v);
    CHECK(pix[5 * SW + 45] == red && pix[5 * SW + 5] == 0xffffffffu && pix[25 * SW + 45] == 0xffffffffu);
    /* background-size: 100% 100% gives the SVG the whole box; its viewBox is fitted inside (30x30, centred) */
    L = run("<div style='width:50px;height:30px;background-image:url(a.svg);background-repeat:no-repeat;background-size:100% 100%'></div>", "");
    render(L, &v);
    CHECK(pix[2 * SW + 12] == red && pix[28 * SW + 38] == red && pix[15 * SW + 3] == 0xffffffffu);
    L = run("<div style='width:50px;height:30px;background:url(a.svg) no-repeat center / contain'></div>", "");
    render(L, &v);
    CHECK(pix[15 * SW + 25] == red && pix[15 * SW + 5] == 0xffffffffu && pix[2 * SW + 25] == red);
    /* repeat-x: one row only */
    L = run("<div style='width:50px;height:30px;background:url(a.svg) repeat-x'></div>", "");
    render(L, &v);
    CHECK(pix[5 * SW + 45] == red && pix[20 * SW + 5] == 0xffffffffu);
}

static void test_svg_grad(void)
{
    struct b_view v = view();
    struct b_layout *L;
    /* linear, objectBoundingBox default: red at the left edge to blue at the right edge of a 100x20 rect */
    L = run("<svg width='100' height='20'><defs><linearGradient id='g'><stop offset='0' stop-color='#f00'/><stop offset='1' stop-color='#00f'/></linearGradient></defs>"
            "<rect width='100' height='20' fill='url(#g)'/></svg>", "");
    render(L, &v);
    uint32_t l = pix[10 * SW + 2], m = pix[10 * SW + 50], r = pix[10 * SW + 97];
    CHECK((l >> 16 & 255) > 230 && (l & 255) < 25);
    CHECK((r & 255) > 230 && (r >> 16 & 255) < 25);
    CHECK((m >> 16 & 255) > 100 && (m >> 16 & 255) < 155 && (m & 255) > 100 && (m & 255) < 155);
    /* the gradient is clipped to the shape: the corners of a circle's box stay white */
    L = run("<svg width='40' height='40'><defs><linearGradient id='g' x1='0' y1='0' x2='0' y2='1'><stop offset='0' stop-color='#000'/><stop offset='1' stop-color='#fff'/></linearGradient></defs>"
            "<circle cx='20' cy='20' r='20' fill='url(#g)'/></svg>", "");
    render(L, &v);
    CHECK(pix[1 * SW + 1] == 0xffffffffu && pix[38 * SW + 38] == 0xffffffffu);
    CHECK((pix[5 * SW + 20] & 255) < 80 && (pix[34 * SW + 20] & 255) > 175);                 /* top dark, bottom light */
    /* radial: the centre takes the first stop, near the edge the last */
    L = run("<svg width='60' height='60'><defs><radialGradient id='r'><stop offset='0' stop-color='#fff'/><stop offset='1' stop-color='#000'/></radialGradient></defs>"
            "<rect width='60' height='60' fill='url(#r)'/></svg>", "");
    render(L, &v);
    CHECK((pix[30 * SW + 30] & 255) > 235 && (pix[30 * SW + 2] & 255) < 40 && (pix[2 * SW + 30] & 255) < 40);
    /* stops inherited through href, userSpaceOnUse coordinates, stop-opacity over the white page */
    L = run("<svg width='80' height='10'><defs><linearGradient id='a'><stop offset='0' stop-color='#00f'/><stop offset='1' stop-color='#00f' stop-opacity='0'/></linearGradient>"
            "<linearGradient id='b' href='#a' gradientUnits='userSpaceOnUse' x1='0' y1='0' x2='80' y2='0'/></defs><rect width='80' height='10' fill='url(#b)'/></svg>", "");
    render(L, &v);
    CHECK((pix[5 * SW + 2] & 255) == 255 && (pix[5 * SW + 2] >> 16 & 255) < 20);               /* opaque blue */
    CHECK((pix[5 * SW + 77] >> 16 & 255) > 225);                                                /* nearly transparent: white page shows */
    /* a missing id paints nothing */
    L = run("<svg width='20' height='20'><rect width='20' height='20' fill='url(#nope)'/></svg>", "");
    render(L, &v);
    CHECK(pix[10 * SW + 10] == 0xffffffffu);
}

static void test_svg(void)
{
    struct b_view v = view();
    struct b_layout *L;
    const uint32_t red = 0xffff0000u, blue = 0xff0000ffu;
    /* rect + circle with viewBox scaling (2x) */
    L = run("<svg width='100' height='50' viewBox='0 0 50 25'><rect x='0' y='0' width='10' height='10' fill='#f00'/>"
            "<circle cx='40' cy='12' r='8' fill='blue'/></svg>", "");
    render(L, &v);
    CHECK(pix[10 * SW + 10] == red && pix[25 * SW + 80] == blue);
    CHECK(pix[10 * SW + 30] == 0xffffffffu && pix[45 * SW + 10] == 0xffffffffu);
    /* box size: attributes; default fill is black; stroke only */
    L = run("<svg width='40' height='40'><rect width='40' height='20'/><line x1='0' y1='30' x2='40' y2='30' stroke='red' stroke-width='4'/></svg>", "");
    render(L, &v);
    CHECK(pix[10 * SW + 20] == 0xff000000u && pix[30 * SW + 20] == red && pix[25 * SW + 20] == 0xffffffffu && pix[10 * SW + 50] == 0xffffffffu);
    /* path: relative commands, close, curves; <g> transform, inherited fill, opacity */
    L = run("<svg width='60' height='60'><g fill='red' transform='translate(10,10) scale(2)'><path d='M0 0 h10 v10 h-10 z'/></g></svg>", "");
    render(L, &v);
    CHECK(pix[20 * SW + 20] == red && pix[35 * SW + 35] == 0xffffffffu && pix[5 * SW + 5] == 0xffffffffu);
    L = run("<svg width='40' height='40'><path d='M0 0 C 0 40, 40 40, 40 0 Z' fill='blue'/><polygon points='0,0 10,0 10,10' fill='red' opacity='0.5'/></svg>", "");
    render(L, &v);
    CHECK(pix[20 * SW + 20] == blue && pix[38 * SW + 2] == 0xffffffffu);
    CHECK((pix[3 * SW + 8] >> 16 & 255) > 100 && (pix[3 * SW + 8] >> 16 & 255) < 160 && (pix[3 * SW + 8] & 255) > 100);
    /* style attribute, currentColor, rounded rect, no size -> 300x150 */
    L = run("<div style='color:rgb(255,0,0)'><svg viewBox='0 0 20 20' width='20' height='20'><rect width='20' height='20' rx='10' style='fill:currentColor'/></svg></div>", "");
    render(L, &v);
    CHECK(pix[10 * SW + 10] == red && pix[0 * SW + 0] == 0xffffffffu);
    /* arcs: a circle from two half arcs; relative arc; S/T smooth curves */
    L = run("<svg width='60' height='60'><path d='M10 30 A20 20 0 0 1 50 30 A20 20 0 0 1 10 30 Z' fill='blue'/></svg>", "");
    render(L, &v);
    CHECK(pix[30 * SW + 30] == blue && pix[30 * SW + 12] == blue && pix[30 * SW + 48] == blue && pix[12 * SW + 30] == blue && pix[8 * SW + 8] == 0xffffffffu && pix[52 * SW + 52] == 0xffffffffu);
    L = run("<svg width='60' height='40'><path d='M10 30 a20 20 0 0 1 40 0 z' fill='red'/></svg>", "");
    render(L, &v);
    CHECK(pix[20 * SW + 30] == red && pix[35 * SW + 30] == 0xffffffffu);                    /* the upper half only */
    L = run("<svg width='60' height='60'><path d='M0 30 C 10 0 20 0 30 30 S 50 60 60 30 L 60 60 L 0 60 Z' fill='blue'/></svg>", "");
    render(L, &v);
    CHECK(pix[55 * SW + 30] == blue && pix[2 * SW + 30] == 0xffffffffu);
    /* rotate(90) about the origin, then translate: a 20x10 rect becomes 10 wide and 20 tall */
    L = run("<svg width='60' height='60'><g transform='translate(30 10) rotate(90)'><rect width='20' height='10' fill='red'/></g></svg>", "");
    render(L, &v);
    CHECK(pix[20 * SW + 25] == red && pix[20 * SW + 35] == 0xffffffffu && pix[35 * SW + 25] == 0xffffffffu);
    /* use: symbol and shape references with x/y, inherited fill */
    L = run("<svg width='60' height='30'><defs><rect id='q' width='10' height='10'/></defs><use href='#q' x='5' y='5' fill='red'/><use href='#q' x='30' y='5' fill='blue'/></svg>", "");
    render(L, &v);
    CHECK(pix[10 * SW + 10] == red && pix[10 * SW + 35] == blue && pix[10 * SW + 20] == 0xffffffffu);
    /* text puts ink where the string is, anchored at the baseline */
    L = run("<svg width='80' height='30'><text x='4' y='20' fill='red'>HHHH</text></svg>", "");
    render(L, &v);
    {
        int ink = 0;
        for (int yy = 0; yy < 30; yy++) for (int xx = 0; xx < 80; xx++) if (pix[yy * SW + xx] != 0xffffffffu) ink++;
        CHECK(ink > 40);
    }
    L = run("<p>a</p><svg><rect width='10' height='10'/></svg><p id='z'>b</p>", "");
    CHECK(L->height >= 150);
}

void test_paint(void)
{
    /* form controls: document order, border and content rectangles in page coordinates */
    {
        struct b_layout *L = run("<p style='margin:0;height:30px'>x</p><form><input id=a size=8 style='margin:0;border:2px solid #000;padding:3px'>"
                                 "<input type=checkbox id=c style='margin:0'><textarea id=t rows=3 cols=10 style='margin:0'></textarea>"
                                 "<select id=s style='margin:0'><option>One</select><button id=b style='margin:0'>Go</button><input type=hidden id=h></form>", "");
        struct b_ctlbox cb[16];
        int n = b_layout_controls(L, cb, 16);
        CHECK(n == 5);                                                      /* hidden inputs have no box */
        if (n == 5) {
            CHECK(cb[0].node->tag == B_T_input && cb[1].node->tag == B_T_input && cb[2].node->tag == B_T_textarea && cb[3].node->tag == B_T_select && cb[4].node->tag == B_T_button);
            CHECK(cb[0].y >= 30 && cb[0].w > 40 && cb[0].cx == cb[0].x + 5 && cb[0].cy == cb[0].y + 5 && cb[0].cw == cb[0].w - 10 && cb[0].ch == cb[0].h - 10);
            CHECK(cb[1].x >= cb[0].x + cb[0].w && cb[2].x >= cb[1].x + cb[1].w && cb[2].h >= 3 * 10);
        }
        CHECK(b_layout_controls(L, cb, 2) == 2 && b_layout_controls(0, cb, 2) == 0);
    }
    /* the first <summary> of a <details> is a tab stop (control box); a second summary and a stray summary are not */
    {
        struct b_layout *L = run("<details><summary id=a>A</summary><summary id=b>B</summary>x</details><summary id=c>C</summary>", "");
        struct b_ctlbox cb[8];
        int n = b_layout_controls(L, cb, 8), got = 0;
        for (int i = 0; i < n; i++) if (b_ctl_kind(cb[i].node) == B_CK_SUMMARY) got++;
        CHECK(got == 1);
    }

    struct b_layout *L;
    struct b_view v = view();
    const uint32_t red = NTOS_ARGB(255, 255, 0, 0), white = NTOS_ARGB(255, 255, 255, 255), blue = NTOS_ARGB(255, 0, 0, 255);
    for (int i = 0; i < 16; i++) img_px[i] = (i & 1) ? blue : red;

    /* backgrounds, canvas, borders */
    L = run("<div style='width:50px;height:30px;background:rgb(255,0,0)'></div>", "");
    render(L, &v);
    CHECK(pix[10 * SW + 10] == red && pix[10 * SW + 60] == white && pix[40 * SW + 10] == white);
    L = run("<div style='height:10px'></div>", "html{background:rgb(255,0,0)}");
    render(L, &v);
    CHECK(pix[100 * SW + 100] == red);                                       /* canvas takes the root background */
    L = run("<div style='width:40px;height:20px;border:3px solid rgb(0,0,255)'></div>", "");
    render(L, &v);
    CHECK(pix[1 * SW + 10] == blue && pix[10 * SW + 1] == blue && pix[10 * SW + 20] == white && pix[24 * SW + 20] == blue);
    L = run("<div style='width:40px;height:20px;border:2px dashed rgb(0,0,255)'></div>", "");
    render(L, &v);
    CHECK(count_not(0, 0, 44, 2, white) > 0 && count_not(0, 0, 44, 2, white) < 88);   /* dashes leave gaps */
    L = run("<div style='position:relative;width:20px;height:20px;overflow:hidden'><div style='width:100px;height:100px;background:rgb(255,0,0)'></div></div>", "");
    render(L, &v);
    CHECK(pix[10 * SW + 10] == red && pix[10 * SW + 30] == white && pix[30 * SW + 10] == white);   /* clipped */
    L = run("<div style='width:30px;height:30px;background:rgb(255,0,0);visibility:hidden'></div>", "");
    render(L, &v);
    CHECK(pix[10 * SW + 10] == white);
    {   /* positioned boxes are painted after the in-flow content of the stacking context, by z-index, across blocks */
        L = run("<div style='position:relative;height:20px'>Menu<div id=dd style='position:absolute;top:20px;left:0;width:40px;height:30px;background:rgb(255,0,0)'></div></div><div style='height:60px;background:rgb(0,0,255)'></div>", "");
        render(L, &v);
        CHECK(pix[30 * SW + 10] == red && pix[30 * SW + 60] == blue && pix[60 * SW + 10] == blue);   /* the dropdown covers the later sibling */
        struct b_hit h;
        CHECK(b_hit_test(L, 10, 30, &h) && h.box->node && !strcmp(b_attr(h.box->node, "id") ? b_attr(h.box->node, "id") : "", "dd"));
        CHECK(b_hit_test(L, 60, 30, &h) && !(h.box->node && b_attr(h.box->node, "id")));
        /* z-index orders positioned boxes that sit in different blocks; a child cannot leave its parent's stacking level */
        L = run("<div style='position:relative'><div style='position:absolute;z-index:2;left:0;top:0;width:30px;height:30px;background:rgb(255,0,0)'></div></div>"
                "<div style='position:relative'><div style='position:absolute;z-index:1;left:0;top:0;width:30px;height:30px;background:rgb(0,0,255)'></div></div>", "");
        render(L, &v);
        CHECK(pix[10 * SW + 10] == red);                                                           /* z-index 2 beats the later z-index 1 */
        L = run("<div style='position:absolute;z-index:1;left:0;top:0;width:30px;height:30px;background:rgb(0,0,255)'><div style='position:absolute;z-index:99;left:0;top:0;width:30px;height:30px;background:rgb(0,255,0)'></div></div>"
                "<div style='position:absolute;z-index:2;left:0;top:0;width:30px;height:30px;background:rgb(255,0,0)'></div>", "");
        render(L, &v);
        CHECK(pix[10 * SW + 10] == red);                                                           /* z-index 99 stays inside its parent's level */
        CHECK(b_hit_test(L, 10, 10, &h) && h.box->style && h.box->style->bg == red);
        /* z-index:auto makes no context: a dropdown inside a plain position:relative wrapper beats a later sibling with a smaller z-index */
        L = run("<div style='position:relative;height:20px'><div style='position:absolute;z-index:100;top:20px;left:0;width:30px;height:30px;background:rgb(255,0,0)'></div></div>"
                "<div style='position:relative;z-index:1;height:60px;background:rgb(0,0,255)'></div>", "");
        render(L, &v);
        CHECK(pix[30 * SW + 10] == red && pix[30 * SW + 60] == blue && pix[70 * SW + 10] == blue);
        CHECK(b_hit_test(L, 10, 30, &h) && h.box->style && h.box->style->bg == red);
        CHECK(b_hit_test(L, 60, 30, &h) && h.box->style && h.box->style->bg == blue);
        /* ... but with an integer z-index the wrapper is a context of its own and the dropdown stays inside it */
        L = run("<div style='position:relative;z-index:0;height:20px'><div style='position:absolute;z-index:100;top:20px;left:0;width:30px;height:30px;background:rgb(255,0,0)'></div></div>"
                "<div style='position:relative;z-index:1;height:60px;background:rgb(0,0,255)'></div>", "");
        render(L, &v);
        CHECK(pix[30 * SW + 10] == blue);
        CHECK(b_hit_test(L, 10, 30, &h) && h.box->style && h.box->style->bg == blue);
        /* opacity < 1 makes a stacking context: the dropdown inside stays under a later z-index:1 sibling */
        L = run("<div style='position:relative;opacity:0.9;height:20px'><div style='position:absolute;z-index:100;top:20px;left:0;width:30px;height:30px;background:rgb(255,0,0)'></div></div>"
                "<div style='position:relative;z-index:1;height:60px;background:rgb(0,0,255)'></div>", "");
        render(L, &v);
        CHECK(pix[30 * SW + 10] == blue);
        CHECK(b_hit_test(L, 10, 30, &h) && h.box->style && h.box->style->bg == blue);
        /* opacity:1 and transform:none make none: the dropdown wins */
        L = run("<div style='position:relative;opacity:1;transform:none;height:20px'><div style='position:absolute;z-index:100;top:20px;left:0;width:30px;height:30px;background:rgb(255,0,0)'></div></div>"
                "<div style='position:relative;z-index:1;height:60px;background:rgb(0,0,255)'></div>", "");
        render(L, &v);
        CHECK(pix[30 * SW + 10] == red);
        /* a transform makes one too, and the context is above later in-flow content */
        L = run("<div style='transform:translateX(0);height:40px;width:30px;background:rgb(255,0,0);margin-bottom:-20px'></div><div style='height:40px;background:rgb(0,0,255)'></div>", "");
        render(L, &v);
        CHECK(pix[30 * SW + 10] == red && pix[50 * SW + 10] == blue);
        CHECK(b_hit_test(L, 10, 30, &h) && h.box->style && h.box->style->bg == red);
        /* z-index:auto after an integer resets it, so no context */
        L = run("<style>.w{z-index:0}.x{z-index:auto}</style><div class='w x' style='position:relative;height:20px'><div style='position:absolute;z-index:100;top:20px;left:0;width:30px;height:30px;background:rgb(255,0,0)'></div></div>"
                "<div style='position:relative;z-index:1;height:60px;background:rgb(0,0,255)'></div>", "");
        render(L, &v);
        CHECK(pix[30 * SW + 10] == red);
        /* a relative box is painted above the later in-flow content (it is positioned) */
        L = run("<div style='position:relative;height:40px;width:30px;background:rgb(255,0,0);margin-bottom:-20px'></div><div style='height:40px;background:rgb(0,0,255)'></div>", "");
        render(L, &v);
        CHECK(pix[30 * SW + 10] == red && pix[50 * SW + 10] == blue);
        CHECK(b_hit_test(L, 10, 30, &h) && h.box->style && h.box->style->bg == red);
        /* equal z-index: tree order, also when one box sits below an auto wrapper */
        L = run("<div style='position:relative'><div style='position:absolute;z-index:5;left:0;top:0;width:30px;height:30px;background:rgb(0,255,0)'></div></div>"
                "<div style='position:absolute;z-index:5;left:0;top:0;width:30px;height:30px;background:rgb(255,0,0)'></div>", "");
        render(L, &v);
        CHECK(pix[10 * SW + 10] == red);
        L = run("<div style='position:absolute;z-index:5;left:0;top:0;width:30px;height:30px;background:rgb(255,0,0)'></div>"
                "<div style='position:relative'><div style='position:absolute;z-index:5;left:0;top:0;width:30px;height:30px;background:rgb(0,255,0)'></div></div>", "");
        render(L, &v);
        CHECK(pix[10 * SW + 10] == NTOS_ARGB(255, 0, 255, 0));
        /* nested autos: the innermost box with the highest z-index is on top of everything */
        L = run("<div style='position:relative'><div style='position:relative'><div style='position:absolute;z-index:9;left:0;top:0;width:30px;height:30px;background:rgb(255,0,0)'></div></div></div>"
                "<div style='position:absolute;z-index:3;left:0;top:0;width:30px;height:30px;background:rgb(0,0,255)'></div>", "");
        render(L, &v);
        CHECK(pix[10 * SW + 10] == red);
    }
    {   /* overflow:auto box with taller content: a bar is drawn, the wheel and the thumb scroll the content */
        L = run("<div style='width:100px;height:50px;overflow:auto'><div style='height:30px;background:rgb(255,0,0)'></div><div style='height:170px;background:rgb(0,0,255)'></div></div>", "");
        render(L, &v);
        CHECK(L->scrollers && pix[10 * SW + 10] == red && pix[40 * SW + 10] == blue);
        CHECK(pix[3 * SW + 95] != red && pix[3 * SW + 95] != blue && pix[3 * SW + 95] != white);     /* the bar sits at the right edge */
        CHECK(b_scroll_wheel(L, 10, 10, 0, 40) == 1);
        render(L, &v);
        CHECK(pix[10 * SW + 10] == blue && pix[0 * SW + 10] == blue);
        CHECK(b_scroll_wheel(L, 200, 10, 0, 40) == 0 && b_scroll_wheel(L, 10, 10, 0, -400) == 1);          /* outside: not consumed; back to the top */
        render(L, &v);
        CHECK(pix[10 * SW + 10] == red);
        struct b_sdrag d;
        CHECK(b_scroll_press(L, 95, 3, &d) == 1);                                                   /* the thumb starts at the top */
        b_scroll_drag(&d, 95, 3 + 40);
        render(L, &v);
        CHECK(pix[10 * SW + 10] == blue && L->scrollers->scroll > 50);
        CHECK(b_scroll_press(L, 10, 10, &d) == 0);
    }
    {   /* overflow-x:auto: sideways scrolling with the wheel (shift), the bar and move() */
        L = run("<div style='width:100px;height:40px;overflow-x:auto;overflow-y:hidden'><div style='width:300px;height:20px;display:flex'><div style='width:100px;background:rgb(255,0,0)'></div><div style='width:200px;background:rgb(0,0,255)'></div></div></div>", "");
        render(L, &v);
        CHECK(L->scrollers && L->scrollers->content_w == 300 && L->scrollers->view_w == 100 && L->scrollers->content_h == L->scrollers->view_h);
        CHECK(pix[10 * SW + 10] == red && pix[10 * SW + 90] == red);
        CHECK(pix[35 * SW + 5] != white && pix[35 * SW + 5] != red);                       /* the bar is along the bottom */
        CHECK(b_scroll_wheel(L, 10, 10, 0, 40) == 0);                                      /* nothing to scroll vertically */
        CHECK(b_scroll_wheel(L, 10, 10, 150, 0) == 1);
        render(L, &v);
        CHECK(pix[10 * SW + 10] == blue && L->scrollers->scroll_x == 150);
        CHECK(b_scroller_move(L->scrollers, -1000, 0) == 1 && L->scrollers->scroll_x == 0 && b_scroller_move(L->scrollers, -5, 0) == 0);
        struct b_sdrag d;
        CHECK(b_scroll_press(L, 5, 35, &d) == 1 && d.axis == 1);                          /* the thumb starts at the left */
        b_scroll_drag(&d, 5 + 40, 35);
        render(L, &v);
        CHECK(pix[10 * SW + 10] == blue && L->scrollers->scroll_x > 60);
    }
    {   /* text-overflow: ellipsis cuts the line at the box edge and draws "..." there; clip just cuts */
        static uint32_t keep[SW * SH];
        const char *txt = "<div style='width:60px;overflow:hidden;white-space:nowrap%s'>Overflowing text line</div>";
        char html[256];
        snprintf(html, sizeof html, txt, ";text-overflow:ellipsis");
        L = run(html, "");
        render(L, &v);
        memcpy(keep, pix, sizeof keep);
        int ink_in = count_not(0, 0, 60, 20, white), ink_out = count_not(60, 0, SW - 60, 20, white);
        snprintf(html, sizeof html, txt, "");
        L = run(html, "");
        render(L, &v);
        int diff = 0;
        for (int j = 0; j < 20; j++) for (int i = 0; i < 60; i++) if (keep[j * SW + i] != pix[j * SW + i]) diff++;
        CHECK(ink_in > 20 && ink_out == 0 && diff > 4);
    }

    /* text and decoration */
    L = run("<p style='margin:0'>Hello</p>", "");
    render(L, &v);
    CHECK(count_not(0, 0, 40, 20, white) > 20);
    L = run("<p style='margin:0;color:rgb(255,0,0)'>Hello</p>", "");
    render(L, &v);
    {
        int found = 0;
        for (int i = 0; i < SW * 20; i++) if (pix[i] != white && (pix[i] >> 16 & 255) > 200 && (pix[i] >> 8 & 255) < 80) { found = 1; break; }
        CHECK(found);
    }
    L = run("<p style='margin:0'><a href=u>link</a></p>", "");
    render(L, &v);
    CHECK(count_not(0, 0, 30, 20, white) > 10);

    /* images */
    L = run("<img src=a.png width=8 height=8 style='display:block'>", "");
    render(L, &v);
    CHECK(pix[1 * SW + 1] == red && pix[1 * SW + 3] == blue && pix[1 * SW + 9] == white);
    L = run("<img src=zzz.png width=30 height=20 alt=picture>", "");
    render(L, &v);
    CHECK(pix[0] != white && count_not(0, 0, 30, 20, white) > 30);         /* placeholder: outline and alt text */

    /* list markers, form controls */
    L = run("<ul style='margin:0'><li>item</ul>", "");
    render(L, &v);
    CHECK(count_not(20, 0, 20, 20, white) > 5);                          /* the bullet sits in the 40px indent */
    L = run("<input type=checkbox checked>", "");
    render(L, &v);
    CHECK(count_not(0, 0, 16, 16, white) > 30);

    /* hit testing */
    L = run("<p style='margin:0'>plain <a href=u>link text</a></p><div id=d style='width:100px;height:30px'></div>", "");
    {
        struct b_hit h;
        int lx = ntos_font_width(ntos_font_get(NTOS_FONT_UI), "plain ", 6) + 4;
        CHECK(b_hit_test(L, lx, 5, &h) && h.link && !strcmp(h.link->name, "a") && h.pos.box);
        CHECK(b_hit_test(L, 2, 5, &h) && !h.link && h.pos.off == 0);
        CHECK(b_hit_test(L, 50, 30, &h) && h.box && h.box->kind == BK_BLOCK && !h.link);
        CHECK(!b_hit_test(L, 5000, 5000, &h));
    }
    L = run("<a href=u><img src=a.png width=20 height=20></a>", "");
    {
        struct b_hit h;
        CHECK(b_hit_test(L, 5, 5, &h) && h.link && h.box->kind == BK_IMG);
    }
    L = run("<div style='float:left;width:50px;height:50px'></div><div style='position:absolute;width:50px;height:50px'></div>", "");
    {
        struct b_hit h;
        CHECK(b_hit_test(L, 5, 5, &h) && h.box);
    }

    /* selection, extraction, find */
    L = run("<p style='margin:0'>alpha beta</p><p style='margin:0'>gamma <b>delta</b></p>", "");
    {
        struct b_pos a = { 0, 0 }, b = { 0, 0 }, w1, w2;
        char out[128];
        CHECK(b_nearest_pos(L, 0, 0, &a) && b_nearest_pos(L, 9999, 9999, &b));
        b_extract_text(L, a, b, out, sizeof out);
        CHECK_STR(out, "alpha beta\ngamma delta");
        b_extract_text(L, b, a, out, sizeof out);                          /* order does not matter */
        CHECK_STR(out, "alpha beta\ngamma delta");
        struct b_hit h;
        CHECK(b_hit_test(L, 3, 5, &h));
        b_word_at(h.pos, &w1, &w2);
        b_extract_text(L, w1, w2, out, sizeof out);
        CHECK_STR(out, "alpha");
        b_extract_text(L, a, b, out, 8);
        CHECK(strlen(out) == 7);                                           /* truncation keeps the NUL */
        /* selection paints the accent_soft strip behind the text */
        v.sel_a = a; v.sel_b = b;
        render(L, &v);
        CHECK(pix[1 * SW + 1] == ntos_theme_light.accent_soft || count_not(0, 0, 40, 20, white) > 0);
        int n_sel = count_not(0, 0, 60, 20, white);
        memset(&v.sel_a, 0, sizeof v.sel_a); memset(&v.sel_b, 0, sizeof v.sel_b);
        render(L, &v);
        CHECK(count_not(0, 0, 60, 20, white) < n_sel);
        CHECK(b_find_count(L, "a") == 6 && b_find_count(L, "DELTA") == 1 && b_find_count(L, "zzz") == 0 && b_find_count(L, "") == 0);
        struct b_pos m1, m2, m3;
        int y1, y2;
        CHECK(b_find_next(L, "a", 0, 0, &m1, &y1) && m1.off == 0 && y1 == 0);
        CHECK(b_find_next(L, "a", &m1, 0, &m2, &y2) && b_pos_cmp(m2, m1) > 0);
        CHECK(b_find_next(L, "a", &m1, 1, &m3, &y2) && b_pos_cmp(m3, m1) > 0 && y2 > 0);      /* backward from the first wraps to the last */
        CHECK(b_find_next(L, "delta", 0, 0, &m3, &y2) && y2 > 10 && !b_find_next(L, "nope", 0, 0, &m3, &y2));
        v.find = "beta"; v.find_cur = m1;
        render(L, &v);
        CHECK(count_not(0, 0, 100, 20, white) > 0);
        v.find = 0;
    }

    /* scrolling moves the page; clipping to a dirty rect leaves the rest untouched */
    L = run("<div style='width:50px;height:30px;background:rgb(255,0,0)'></div>", "");
    v.x = 20; v.y = -10;
    render(L, &v);
    CHECK(pix[5 * SW + 30] == red && pix[25 * SW + 30] == white && pix[5 * SW + 10] == white);
    {
        struct ntos_gc gc;
        for (int i = 0; i < SW * SH; i++) pix[i] = 0;
        ntos_gc_init(&gc, &surf);
        struct ntos_rect r = { 100, 100, 10, 10 };
        ntos_gc_set_clip(&gc, &r);
        b_paint(&gc, L, &v, &penv);
        CHECK(pix[105 * SW + 105] == white && pix[5 * SW + 5] == 0);
    }
    v.x = v.y = 0;

    test_gradient();
    test_radius();
    test_shadow();
    test_svg();
    test_svg_grad();
    test_bg_image();
    test_svg_grad2();
    test_svg_frame_budget();
    test_svg_hostile();
    test_stack();
    if (have) { b_layout_free(&lay); have = 0; }
    if (doc) { b_doc_free(doc); doc = 0; }
}
