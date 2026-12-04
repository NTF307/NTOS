/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Hosted test driver.
 *   ntos_host_test unit                 draw / font / geometry unit tests
 *   ntos_host_test decode in.img out.raw  decode to raw ARGB (prints "OK w h" or "ERR code")
 *   ntos_host_test fuzz in.img          mutate input many ways; must never crash or write out of bounds
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../gui/widgets.h"
#include "../gui/image/image.h"

static int g_pass, g_fail;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ------------------------------------------------------------------ images */
static uint8_t *slurp(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(*n ? *n : 1);
    if (fread(d, 1, *n, f) != *n) { fclose(f); free(d); return NULL; }
    fclose(f);
    return d;
}

static int cmd_decode(const char *in, const char *out)
{
    size_t n;
    uint8_t *d = slurp(in, &n);
    if (!d) { printf("ERR read\n"); return 2; }
    struct ntos_image_info info;
    int r = ntos_image_info(d, n, &info);
    if (r) { printf("ERR %d\n", r); return 0; }
    int stride = info.width + 3;     /* odd pitch on purpose */
    uint32_t *px = calloc((size_t)stride * info.height, 4);
    void *work = malloc(info.work_size + 1);
    r = ntos_image_decode(d, n, px, stride, work, info.work_size);
    if (r) { printf("ERR %d\n", r); return 0; }
    FILE *f = fopen(out, "wb");
    for (int y = 0; y < info.height; y++) fwrite(px + (size_t)y * stride, 4, (size_t)info.width, f);
    fclose(f);
    printf("OK %d %d\n", info.width, info.height);
    return 0;
}

static uint32_t rng_s = 12345;
static uint32_t rnd(void) { rng_s ^= rng_s << 13; rng_s ^= rng_s >> 17; rng_s ^= rng_s << 5; return rng_s; }

#define CAN 2779096485u
static int one_decode(const uint8_t *d, size_t n)
{
    struct ntos_image_info info;
    if (ntos_image_info(d, n, &info)) return 1;
    if ((uint64_t)info.width * info.height > 4u * 1024 * 1024) return 1;
    size_t np = (size_t)info.width * info.height, guard = 64;
    uint32_t *buf = malloc((np + 2 * guard) * 4);
    for (size_t i = 0; i < np + 2 * guard; i++) buf[i] = CAN;
    size_t ws = info.work_size;
    uint8_t *wk = malloc(ws + 2 * guard + 8);
    memset(wk, 0xA5, ws + 2 * guard + 8);
    int r = ntos_image_decode(d, n, buf + guard, info.width, wk + guard, ws);
    (void)r;
    int ok = 1;
    for (size_t i = 0; i < guard; i++) ok &= buf[i] == CAN && buf[np + guard + i] == CAN;
    for (size_t i = 0; i < guard - 8; i++) ok &= wk[i] == 0xA5;     /* 8 spare for alignment slack before */
    for (size_t i = 0; i < guard; i++) ok &= wk[guard + ws + i] == 0xA5;
    free(buf); free(wk);
    return ok;
}

static int cmd_fuzz(const char *in)
{
    size_t n;
    uint8_t *d = slurp(in, &n);
    if (!d || n < 8) { printf("ERR read\n"); return 2; }
    int bad = 0, runs = 0;
    uint8_t *m = malloc(n);
    for (int k = 0; k <= 32; k++) {                       /* truncations */
        size_t cut = n * (size_t)k / 32;
        runs++; if (!one_decode(d, cut)) bad++;
    }
    for (int i = 0; i < 400; i++) {                       /* single-byte corruption */
        memcpy(m, d, n);
        m[rnd() % n] = (uint8_t)rnd();
        runs++; if (!one_decode(m, n)) bad++;
    }
    for (int i = 0; i < 150; i++) {                       /* header-focused + bursts */
        memcpy(m, d, n);
        size_t lim = n < 64 ? n : 64;
        for (int j = 0; j < 4; j++) m[rnd() % lim] ^= (uint8_t)(1u << (rnd() % 8));
        for (int j = 0; j < 6; j++) m[rnd() % n] = (uint8_t)rnd();
        runs++; if (!one_decode(m, n)) bad++;
    }
    printf("fuzz %s: %d runs, %d guard violations\n", in, runs, bad);
    return bad ? 1 : 0;
}

/* ------------------------------------------------------------------ unit tests */
#define GUARD 6
struct canvas { struct ntos_surface s; uint32_t *mem; int w, h; };
static void canvas_init(struct canvas *c, int w, int h)
{
    int sw = w + 2 * GUARD, sh = h + 2 * GUARD;
    c->mem = malloc((size_t)sw * sh * 4);
    c->w = w; c->h = h;
    for (int i = 0; i < sw * sh; i++) c->mem[i] = CAN;
    c->s.pixels = c->mem + GUARD * sw + GUARD; c->s.width = w; c->s.height = h; c->s.stride = sw;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) c->s.pixels[y * sw + x] = NTOS_ARGB(255,0,0,0) | (uint32_t)(x * 7 + y * 13) << 8 | 40;
}
static int canvas_guard_ok(const struct canvas *c)
{
    int sw = c->w + 2 * GUARD, sh = c->h + 2 * GUARD, ok = 1;
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++)
            if ((x < GUARD || y < GUARD || x >= GUARD + c->w || y >= GUARD + c->h) && c->mem[y * sw + x] != CAN) ok = 0;
    return ok;
}
static void canvas_free(struct canvas *c) { free(c->mem); }

/* run `op` many times with random geometry and clip: nothing outside clip/guard may change */
typedef void (*op_fn)(struct ntos_gc *gc, int x, int y, int w, int h, int k);
static void clip_fuzz(const char *name, op_fn op)
{
    struct canvas c, ref;
    canvas_init(&c, 61, 47);
    canvas_init(&ref, 61, 47);
    int bad = 0;
    for (int it = 0; it < 400; it++) {
        memcpy(c.mem, ref.mem, (size_t)(c.w + 2 * GUARD) * (c.h + 2 * GUARD) * 4);
        struct ntos_gc gc;
        ntos_gc_init(&gc, &c.s);
        struct ntos_rect clip = ntos_rect_make((int)(rnd() % 90) - 20, (int)(rnd() % 80) - 15, (int)(rnd() % 80), (int)(rnd() % 70));
        ntos_gc_set_clip(&gc, &clip);
        op(&gc, (int)(rnd() % 120) - 40, (int)(rnd() % 100) - 30, (int)(rnd() % 90), (int)(rnd() % 80), (int)(rnd() % 20));
        if (!canvas_guard_ok(&c)) bad |= 1;
        for (int y = 0; y < c.h; y++)
            for (int x = 0; x < c.w; x++)
                if (!ntos_rect_contains(&gc.clip, x, y) && c.s.pixels[y * c.s.stride + x] != ref.s.pixels[y * ref.s.stride + x])
                    bad |= 2;
    }
    fprintf(stderr, "ran %s" "\n", name);
    if (bad) printf("  clip fuzz '%s' failed (mask %d)\n", name, bad);
    CHECK(!bad);
    canvas_free(&c); canvas_free(&ref);
}

static const struct ntos_theme *T;
static void op_fill(struct ntos_gc *g, int x, int y, int w, int h, int k) { struct ntos_rect r = { x, y, w, h }; ntos_fill_rect(g, &r, k & 1 ? NTOS_ARGB(128,255,0,0) : NTOS_ARGB(255,0,255,0)); }
static void op_rr(struct ntos_gc *g, int x, int y, int w, int h, int k) { struct ntos_rect r = { x, y, w, h }; ntos_round_rect(g, &r, k, NTOS_ARGB(255,32,64,255), NTOS_ARGB(255,255,255,255)); }
static void op_rrt(struct ntos_gc *g, int x, int y, int w, int h, int k) { struct ntos_rect r = { x, y, w, h }; ntos_round_rect_top(g, &r, k, NTOS_ARGB(144,255,128,0)); }
static void op_line(struct ntos_gc *g, int x, int y, int w, int h, int k) { ntos_line(g, x, y, x + w - 40, y + h - 30, NTOS_ARGB(255,255,255,255)); ntos_line_aa(g, x, y, x + w - 40, y + h - 30, NTOS_ARGB(192,255,0,255)); }
static void op_grad(struct ntos_gc *g, int x, int y, int w, int h, int k) { struct ntos_rect r = { x, y, w, h }; if (k & 1) ntos_gradient_v(g, &r, NTOS_ARGB(255,0,0,0), NTOS_ARGB(255,255,255,255)); else ntos_gradient_h(g, &r, NTOS_ARGB(128,255,0,0), NTOS_ARGB(255,0,0,255)); }
static void op_shadow(struct ntos_gc *g, int x, int y, int w, int h, int k) { struct ntos_rect r = { x, y, w, h }, ex = { x + 4, y + 4, w - 8, h - 8 }; ntos_shadow(g, &r, k % 12, k - 10, 5, NTOS_ARGB(128,0,0,0), k & 1 ? &ex : NULL); }
static void op_text(struct ntos_gc *g, int x, int y, int w, int h, int k) { ntos_font_draw(g, ntos_font_get((enum ntos_font_id)(k % NTOS_FONT_COUNT)), x, y, "Hello, W\xC3\xB6rld \xE9 \xFF", -1, NTOS_ARGB(255,255,255,255)); ntos_font_draw_ellipsis(g, ntos_font_get(NTOS_FONT_UI), x, y + 20, "A long string that will be cut", -1, w, NTOS_ARGB(255,255,255,255)); }
static void op_blit(struct ntos_gc *g, int x, int y, int w, int h, int k)
{
    static uint32_t px[20 * 15];
    static struct ntos_surface src = { px, 20, 15, 20, 0 };
    for (int i = 0; i < 300; i++) px[i] = (uint32_t)(i * NTOS_ARGB(1,2,3,4)) | (i & 1 ? NTOS_ARGB(128,0,0,0) : NTOS_ARGB(255,0,0,0));
    struct ntos_rect sr = { k - 5, k / 2 - 3, w / 4, h / 4 };
    ntos_blit(g, x, y, &src, k & 1 ? &sr : NULL);
    ntos_blit_alpha(g, x, y, &src, k & 2 ? &sr : NULL, (uint32_t)k * 13);
    struct ntos_rect d = { x, y, w, h };
    ntos_blit_scaled(g, &d, &src, k & 4 ? &sr : NULL);
}
static void op_widgets(struct ntos_gc *g, int x, int y, int w, int h, int k)
{
    struct ntos_rect r = { x, y, w, h };
    ntos_ui_window_frame(g, T, &r, "Title that is rather long", k & 1, k % 4);
    ntos_ui_button(g, T, &r, "OK", (uint32_t)k);
    ntos_ui_textfield(g, T, &r, "text", "ph", k, (uint32_t)k);
    static const char *it[3] = { "a", "b", "c" };
    ntos_ui_list(g, T, &r, it, 3, k % 4, k % 3, k % 2);
    ntos_ui_checkbox(g, T, x, y, "chk", (uint32_t)k);
    ntos_ui_progress(g, T, &r, k, 19);
    ntos_ui_scrollbar(g, T, &r, k, 5, 24);
}

static int px_eq(uint32_t a, uint32_t b) { return a == b; }

static int cmd_unit(void)
{
    T = &ntos_theme_light;
    /* blend */
    CHECK(px_eq(ntos_blend(NTOS_ARGB(255,16,32,48), NTOS_ARGB(255,160,176,192), 0), NTOS_ARGB(255,16,32,48)));
    CHECK(px_eq(ntos_blend(NTOS_ARGB(255,16,32,48), NTOS_ARGB(255,160,176,192), 255), NTOS_ARGB(255,160,176,192)));
    uint32_t mid = ntos_blend(NTOS_ARGB(255,0,0,0), NTOS_ARGB(255,255,255,255), 128);
    CHECK((mid & 255) >= 127 && (mid & 255) <= 129 && (mid >> 24) == 255);
    CHECK((ntos_blend(NTOS_ARGB(0,0,0,0), NTOS_ARGB(255,255,0,0), 128) >> 24) == 128);          /* onto transparent */
    CHECK(px_eq(ntos_lerp_color(NTOS_ARGB(255,0,0,0), NTOS_ARGB(255,255,255,255), 0), NTOS_ARGB(255,0,0,0)));
    CHECK(px_eq(ntos_lerp_color(NTOS_ARGB(255,0,0,0), NTOS_ARGB(255,255,255,255), 256), NTOS_ARGB(255,255,255,255)));
    /* rects */
    struct ntos_rect a = { 0, 0, 10, 10 }, b = { 5, 5, 10, 10 }, o;
    CHECK(ntos_rect_intersect(&a, &b, &o) && o.x == 5 && o.w == 5 && o.h == 5);
    struct ntos_rect c = { 20, 20, 5, 5 };
    CHECK(!ntos_rect_intersect(&a, &c, &o) && o.w == 0);
    o = ntos_rect_union(&a, &c);
    CHECK(o.x == 0 && o.w == 25 && o.h == 25);
    /* dirty list */
    struct ntos_dirty d; ntos_dirty_clear(&d);
    ntos_dirty_add(&d, &a); ntos_dirty_add(&d, &b);
    CHECK(d.n == 1 && d.r[0].w == 15);
    ntos_dirty_add(&d, &c);
    CHECK(d.n == 2);
    for (int i = 0; i < 30; i++) { struct ntos_rect r = { i * 40, i * 13 % 50 * 40, 5, 5 }; ntos_dirty_add(&d, &r); }
    CHECK(d.n <= NTOS_DIRTY_MAX);
    {   /* every added rect is covered by the union of the list */
        struct ntos_dirty dd; ntos_dirty_clear(&dd);
        struct ntos_rect rs[40]; int bad = 0;
        for (int i = 0; i < 40; i++) { rs[i] = ntos_rect_make((int)(rnd() % 500), (int)(rnd() % 500), 1 + (int)(rnd() % 30), 1 + (int)(rnd() % 30)); ntos_dirty_add(&dd, &rs[i]); }
        for (int i = 0; i < 40; i++) {
            int cov = 0;
            for (int j = 0; j < dd.n; j++) if (rs[i].x >= dd.r[j].x && rs[i].y >= dd.r[j].y && rs[i].x + rs[i].w <= dd.r[j].x + dd.r[j].w && rs[i].y + rs[i].h <= dd.r[j].y + dd.r[j].h) cov = 1;
            if (!cov) bad = 1;
        }
        CHECK(!bad);
    }
    /* exact drawing */
    {
        struct canvas cv; canvas_init(&cv, 40, 30);
        struct ntos_gc gc; ntos_gc_init(&gc, &cv.s);
        struct ntos_rect r = { 5, 5, 20, 10 };
        ntos_fill_rect(&gc, &r, NTOS_ARGB(255,18,52,86));
        CHECK(cv.s.pixels[5 * cv.s.stride + 5] == NTOS_ARGB(255,18,52,86) && cv.s.pixels[14 * cv.s.stride + 24] == NTOS_ARGB(255,18,52,86));
        CHECK(cv.s.pixels[15 * cv.s.stride + 24] != NTOS_ARGB(255,18,52,86) && cv.s.pixels[14 * cv.s.stride + 25] != NTOS_ARGB(255,18,52,86));
        /* rounded rect: opaque centre, untouched outer corner, partial coverage on the arc */
        struct ntos_rect q = { 0, 0, 40, 30 };
        ntos_fill_rect(&gc, &q, NTOS_ARGB(255,0,0,0));
        ntos_round_rect(&gc, &q, 10, NTOS_ARGB(255,255,255,255), NTOS_ARGB(255,255,0,0));
        CHECK(cv.s.pixels[0] == NTOS_ARGB(255,0,0,0));                                       /* corner outside the arc */
        CHECK(cv.s.pixels[15 * cv.s.stride + 20] == NTOS_ARGB(255,255,255,255));                   /* interior */
        CHECK(cv.s.pixels[15 * cv.s.stride + 0] == NTOS_ARGB(255,255,0,0));                    /* left border, middle */
        CHECK(cv.s.pixels[0 * cv.s.stride + 20] == NTOS_ARGB(255,255,0,0));                    /* top border */
        int aa = 0;                                                                 /* AA pixels on the arc */
        for (int j = 0; j < 10; j++) for (int i = 0; i < 10; i++) {
            uint32_t v = cv.s.pixels[j * cv.s.stride + i];
            if (v != NTOS_ARGB(255,0,0,0) && v != NTOS_ARGB(255,255,255,255) && v != NTOS_ARGB(255,255,0,0)) aa++;
        }
        CHECK(aa >= 8);
        CHECK(canvas_guard_ok(&cv));
        /* symmetry: all four corners identical */
        int sym = 1;
        for (int j = 0; j < 10; j++) for (int i = 0; i < 10; i++) {
            uint32_t v = cv.s.pixels[j * cv.s.stride + i];
            sym &= cv.s.pixels[j * cv.s.stride + 39 - i] == v && cv.s.pixels[(29 - j) * cv.s.stride + i] == v &&
                   cv.s.pixels[(29 - j) * cv.s.stride + 39 - i] == v;
        }
        CHECK(sym);
        /* shadow is symmetric, peaks inside, fades to 0 at the extent */
        ntos_fill_rect(&gc, &q, NTOS_ARGB(255,255,255,255));
        struct ntos_rect box = { 14, 10, 12, 10 };
        ntos_shadow(&gc, &box, 3, 0, 0, NTOS_ARGB(255,0,0,0), NULL);
        CHECK((cv.s.pixels[15 * cv.s.stride + 20] & 255) < 40);                     /* dark inside the box */
        CHECK(cv.s.pixels[0] == NTOS_ARGB(255,255,255,255));                                       /* far away untouched */
        CHECK((cv.s.pixels[15 * cv.s.stride + 13] & 255) < (cv.s.pixels[15 * cv.s.stride + 11] & 255)); /* darker nearer the box */
        canvas_free(&cv);
    }
    /* fonts */
    for (int id = 0; id < NTOS_FONT_COUNT; id++) {
        const struct ntos_font *f = ntos_font_get((enum ntos_font_id)id);
        CHECK(ntos_font_width(f, "", 0) == 0);
        int w1 = ntos_font_width(f, "iiii", -1), w2 = ntos_font_width(f, "WWWW", -1);
        CHECK(w1 > 0 && w2 > w1 - 1);
        CHECK(ntos_font_width(f, "abc", 3) == ntos_font_width(f, "abcdef", 3));
        int fit = ntos_font_fit(f, "hello world", -1, ntos_font_width(f, "hello", 5));
        CHECK(fit >= 4 && fit <= 6);
        CHECK(ntos_font_height(f) >= 10);
    }
    CHECK(ntos_font_width(ntos_font_get(NTOS_FONT_MONO), "iiiiiiii", 8) == ntos_font_width(ntos_font_get(NTOS_FONT_MONO), "WWWWWWWW", 8));
    CHECK(ntos_font_width(ntos_font_get(NTOS_FONT_UI), "iiiiiiii", 8) < ntos_font_width(ntos_font_get(NTOS_FONT_UI), "WWWWWWWW", 8));
    {   /* UTF-8: e-acute as UTF-8 == as Latin-1 byte; invalid sequence falls back */
        const struct ntos_font *f = ntos_font_get(NTOS_FONT_UI);
        CHECK(ntos_font_width(f, "\xC3\xA9", -1) == ntos_font_width(f, "\xE9", -1));
        const char *s = "\xC3\xA9z"; uint32_t cp = ntos_utf8_next(&s, s + 3);
        CHECK(cp == 0xE9 && s[0] == 'z');
        const char *bad = "\xC3Z"; cp = ntos_utf8_next(&bad, bad + 2);
        CHECK(cp == 0xC3 && bad[0] == 'Z');
        const char *e = "ab"; CHECK(ntos_utf8_next(&e, e) == 0);
        /* glyphs actually draw: text leaves pixels, clip is respected */
        struct canvas cv; canvas_init(&cv, 100, 24);
        struct ntos_gc gc; ntos_gc_init(&gc, &cv.s);
        struct ntos_rect all = { 0, 0, 100, 24 };
        ntos_fill_rect(&gc, &all, NTOS_ARGB(255,0,0,0));
        int adv = ntos_font_draw(&gc, f, 2, 2, "Test", -1, NTOS_ARGB(255,255,255,255));
        CHECK(adv == ntos_font_width(f, "Test", -1));
        int lit = 0, outside = 0;
        for (int y = 0; y < 24; y++) for (int x = 0; x < 100; x++) {
            if (cv.s.pixels[y * cv.s.stride + x] != NTOS_ARGB(255,0,0,0)) { lit++; if (x > 2 + adv + 1) outside++; }
        }
        CHECK(lit > 40 && outside == 0);
        canvas_free(&cv);
    }
    /* clipping fuzz over every primitive */
    clip_fuzz("fill", op_fill);
    clip_fuzz("round_rect", op_rr);
    clip_fuzz("round_rect_top", op_rrt);
    clip_fuzz("lines", op_line);
    clip_fuzz("gradients", op_grad);
    clip_fuzz("shadow", op_shadow);
    clip_fuzz("text", op_text);
    clip_fuzz("blits", op_blit);
    clip_fuzz("widgets-light", op_widgets);
    T = &ntos_theme_dark;
    clip_fuzz("widgets-dark", op_widgets);
    printf("unit: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

int test_wm_run(void);
int test_apps_run(const char *testdata, const char *extra, const char *fnt);
int test_wm_bench(void);
int test_hid_run(void);

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "wm")) return test_wm_run();
    if (argc >= 3 && !strcmp(argv[1], "apps")) return test_apps_run(argv[2], argc >= 4 ? argv[3] : NULL, argc >= 5 ? argv[4] : NULL);
    if (argc >= 2 && !strcmp(argv[1], "hid")) return test_hid_run();
    if (argc >= 2 && !strcmp(argv[1], "wmbench")) return test_wm_bench();
    if (argc >= 2 && !strcmp(argv[1], "unit")) return cmd_unit();
    if (argc >= 4 && !strcmp(argv[1], "decode")) return cmd_decode(argv[2], argv[3]);
    if (argc >= 3 && !strcmp(argv[1], "fuzz")) return cmd_fuzz(argv[2]);
    fprintf(stderr, "usage: ntos_host_test unit | decode in out.raw | fuzz in\n");
    return 2;
}
