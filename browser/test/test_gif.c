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
