/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../gif.h"

/* 3x2, palette black/red/green/blue, index 3 transparent: R G T / K R G (the code size grows from 3 to 4 bits inside the data) */
static const uint8_t G[] = { 0x47, 0x49, 0x46, 0x38, 0x39, 0x61, 0x03, 0x00, 0x02, 0x00, 0x81, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0xFF, 0x21, 0xF9, 0x04, 0x01, 0x00, 0x00, 0x03, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x02, 0x00, 0x00, 0x02, 0x04, 0x8C, 0x06, 0x21, 0x05, 0x00, 0x3B };

void test_gif(void)
{
    int w = 0, h = 0;
    uint32_t px[6];
    CHECK(b_is_gif(G, sizeof G) && b_gif_info(G, sizeof G, &w, &h) == 0 && w == 3 && h == 2);
    CHECK(b_gif_decode(G, sizeof G, px, 3) == 0);
    CHECK(px[0] == 0xFFFF0000u && px[1] == 0xFF00FF00u && px[2] == 0u);
    CHECK(px[3] == 0xFF000000u && px[4] == 0xFFFF0000u && px[5] == 0xFF00FF00u);
    CHECK(!b_is_gif((const uint8_t *)"GIF89", 5));
    /* every truncation and a few corruptions must fail or finish without touching memory outside the canvas */
    for (size_t n = 0; n < sizeof G; n++) { uint32_t t[6]; int cw, ch; if (b_gif_info(G, n, &cw, &ch) == 0) (void)b_gif_decode(G, n, t, 3); }
    for (size_t i = 0; i < sizeof G; i++) { uint8_t c[sizeof G]; uint32_t t[6]; memcpy(c, G, sizeof G); c[i] ^= 0xFF; int cw, ch; if (b_gif_info(c, sizeof c, &cw, &ch) == 0 && cw == 3 && ch == 2) (void)b_gif_decode(c, sizeof c, t, 3); }
    CHECK(1);
}

/* ---- animation: a tiny encoder (4 colours, a clear code every two pixels so the code size stays 3 bits) ---- */
struct enc { uint8_t b[1024]; size_t n; };
static void e8(struct enc *e, int v) { e->b[e->n++] = (uint8_t)v; }
static void e16(struct enc *e, int v) { e8(e, v & 255); e8(e, v >> 8); }
static void e_head(struct enc *e, int w, int h, int loops)           /* loops < 0: no NETSCAPE extension */
{
    e->n = 0;
    memcpy(e->b, "GIF89a", 6); e->n = 6;
    e16(e, w); e16(e, h); e8(e, 0x81); e8(e, 0); e8(e, 0);
    static const uint8_t pal[12] = { 0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255 };      /* black red green blue */
    memcpy(e->b + e->n, pal, 12); e->n += 12;
    if (loops >= 0) { e8(e, 0x21); e8(e, 0xFF); e8(e, 11); memcpy(e->b + e->n, "NETSCAPE2.0", 11); e->n += 11; e8(e, 3); e8(e, 1); e16(e, loops); e8(e, 0); }
}
/* one frame at x,y of w x h with the palette indexes in px[]; delay in 1/100 s, disposal 0..3, transparent index or -1 */
static void e_frame(struct enc *e, int x, int y, int w, int h, const uint8_t *px, int delay, int disp, int transp)
{
    e8(e, 0x21); e8(e, 0xF9); e8(e, 4); e8(e, (disp << 2) | (transp >= 0)); e16(e, delay); e8(e, transp >= 0 ? transp : 0); e8(e, 0);
    e8(e, 0x2C); e16(e, x); e16(e, y); e16(e, w); e16(e, h); e8(e, 0);
    e8(e, 2);                                                                         /* min code size */
    uint8_t blk[300]; size_t bn = 0; uint32_t acc = 0; int na = 0;
    for (int i = -1; i <= w * h; i++) {
        int code = i < 0 || (i > 0 && i < w * h && (i & 1) == 0) ? 4 : i == w * h ? 5 : px[i];
        int twice = i >= 0 && i < w * h && (i & 1) == 0 && i > 0;                    /* clear, then the pixel */
        for (int k = 0; k < 1 + twice; k++) {
            int c = k == 0 ? code : px[i];
            acc |= (uint32_t)c << na; na += 3;
            while (na >= 8) { blk[bn++] = (uint8_t)acc; acc >>= 8; na -= 8; }
        }
    }
    if (na) blk[bn++] = (uint8_t)acc;
    e8(e, (int)bn); memcpy(e->b + e->n, blk, bn); e->n += bn; e8(e, 0);
}

void test_gif_anim(void)
{
    struct enc e;
    int nf = 0, plays = 0;
    uint16_t dl[8];
    uint32_t out[9 * 4];                                                             /* 2x2 canvases: 8 frames + 1 scratch */
    static const uint8_t red4[4] = { 1, 1, 1, 1 }, grn4[4] = { 2, 2, 2, 2 }, one_blue[1] = { 3 }, one_clear[1] = { 0 };
    const uint32_t R = 0xFFFF0000u, G = 0xFF00FF00u, B = 0xFF0000FFu, K = 0xFF000000u;

    /* plain: red 10 cs, green 30 cs, endless */
    e_head(&e, 2, 2, 0); e_frame(&e, 0, 0, 2, 2, red4, 10, 0, -1); e_frame(&e, 0, 0, 2, 2, grn4, 3, 0, -1); e8(&e, 0x3B);
    CHECK(b_gif_scan(e.b, e.n, &nf, &plays) == 0 && nf == 2 && plays == 0);
    CHECK(b_gif_decode_all(e.b, e.n, out, 2, dl) == 2 && dl[0] == 100 && dl[1] == 30);
    CHECK(out[0] == R && out[3] == R && out[4] == G && out[7] == G);
    /* the first frame alone is what a still decode gives */
    { uint32_t one[4]; CHECK(b_gif_decode(e.b, e.n, one, 2) == 0 && one[0] == R && one[3] == R); }
    /* loop counts: none = once, 0 = forever, 3 = four plays */
    e_head(&e, 2, 2, -1); e_frame(&e, 0, 0, 2, 2, red4, 5, 0, -1); e_frame(&e, 0, 0, 2, 2, grn4, 5, 0, -1); e8(&e, 0x3B);
    CHECK(b_gif_scan(e.b, e.n, &nf, &plays) == 0 && plays == 1);
    e_head(&e, 2, 2, 3); e_frame(&e, 0, 0, 2, 2, red4, 5, 0, -1); e8(&e, 0x3B);
    CHECK(b_gif_scan(e.b, e.n, &nf, &plays) == 0 && nf == 1 && plays == 4);
    /* delays: 0 and 1 cs become 20 ms, a long one stays */
    e_head(&e, 2, 2, 0); e_frame(&e, 0, 0, 2, 2, red4, 0, 0, -1); e_frame(&e, 0, 0, 2, 2, grn4, 1, 0, -1); e_frame(&e, 0, 0, 2, 2, red4, 2, 0, -1); e8(&e, 0x3B);
    CHECK(b_gif_decode_all(e.b, e.n, out, 3, dl) == 3 && dl[0] == 20 && dl[1] == 20 && dl[2] == 20);
    /* disposal 1 (leave): a 1x1 blue pixel at (1,1) over the red frame keeps the red around it */
    e_head(&e, 2, 2, 0); e_frame(&e, 0, 0, 2, 2, red4, 5, 1, -1); e_frame(&e, 1, 1, 1, 1, one_blue, 5, 1, -1); e8(&e, 0x3B);
    CHECK(b_gif_decode_all(e.b, e.n, out, 2, dl) == 2 && out[4] == R && out[7] == B && out[5] == R && out[6] == R);
    /* disposal 2 (background): the first frame is cleared before the second, a transparent pixel of the second shows through as clear */
    e_head(&e, 2, 2, 0); e_frame(&e, 0, 0, 2, 2, red4, 5, 2, -1); e_frame(&e, 0, 0, 1, 1, one_clear, 5, 0, 0); e8(&e, 0x3B);
    CHECK(b_gif_decode_all(e.b, e.n, out, 2, dl) == 2 && out[0] == R && out[4] == 0 && out[7] == 0);
    /* disposal 3 (previous): the 1x1 blue frame is undone, the third frame starts from the red canvas */
    e_head(&e, 2, 2, 0); e_frame(&e, 0, 0, 2, 2, red4, 5, 1, -1); e_frame(&e, 1, 1, 1, 1, one_blue, 5, 3, -1); e_frame(&e, 0, 0, 1, 1, one_clear, 5, 0, 0); e8(&e, 0x3B);
    CHECK(b_gif_decode_all(e.b, e.n, out, 3, dl) == 3 && out[4 + 3] == B && out[8 + 3] == R && out[8] == R);
    /* a smaller frame count asked for stops there; bad data after frame 1 keeps frame 1 */
    CHECK(b_gif_decode_all(e.b, e.n, out, 1, dl) == 1);
    e_head(&e, 2, 2, 0); e_frame(&e, 0, 0, 2, 2, red4, 5, 0, -1); e8(&e, 0x2C); e8(&e, 0x99);
    CHECK(b_gif_decode_all(e.b, e.n, out, 2, dl) == 1 && out[0] == R);
    (void)K; (void)G;
    /* truncation and corruption everywhere: no crash, no write outside the canvases (ASan) */
    e_head(&e, 2, 2, 0); e_frame(&e, 0, 0, 2, 2, red4, 5, 2, -1); e_frame(&e, 1, 1, 1, 1, one_blue, 5, 3, 1); e_frame(&e, 0, 0, 2, 2, grn4, 5, 0, -1); e8(&e, 0x3B);
    for (size_t n = 0; n <= e.n; n++) { int a, b2; if (b_gif_scan(e.b, n, &a, &b2) == 0 && a > 0 && a <= 3) (void)b_gif_decode_all(e.b, n, out, a, dl); }
    for (size_t i = 0; i < e.n; i++) for (int v = 0; v < 4; v++) {
        struct enc c = e; c.b[i] ^= (uint8_t)(0x01 << (v * 2));
        int a, b2, cw = 0, ch = 0;
        if (b_gif_info(c.b, c.n, &cw, &ch) == 0 && cw * ch <= 4 && b_gif_scan(c.b, c.n, &a, &b2) == 0 && a > 0 && a <= 8) (void)b_gif_decode_all(c.b, c.n, out, a > 8 ? 8 : a, dl);
    }
    CHECK(1);
}

