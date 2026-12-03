/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Placeholder splash: dark gradient + "NTOS" in a built-in 5x7 font.
 * Handles 32/24/16 bpp via the colour masks in struct ntos_framebuffer. */
#include "kernel.h"

static const uint8_t glyph_N[7] = { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 };
static const uint8_t glyph_T[7] = { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 };
static const uint8_t glyph_O[7] = { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E };
static const uint8_t glyph_S[7] = { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E };

static const uint8_t *glyph(char c)
{
    switch (c) {
    case 'N': return glyph_N;
    case 'T': return glyph_T;
    case 'O': return glyph_O;
    case 'S': return glyph_S;
    default:  return 0;
    }
}

static uint32_t pack(const struct ntos_framebuffer *fb, uint8_t r, uint8_t g, uint8_t b)
{
    return ((uint32_t)(r >> (8 - fb->red_size))   << fb->red_pos) |
           ((uint32_t)(g >> (8 - fb->green_size)) << fb->green_pos) |
           ((uint32_t)(b >> (8 - fb->blue_size))  << fb->blue_pos);
}

static void put_px(const struct ntos_framebuffer *fb, uint8_t *p, uint32_t v)
{
    switch (fb->bpp) {
    case 32: *(volatile uint32_t *)p = v; break;
    case 24: p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); break;
    case 16: *(volatile uint16_t *)p = (uint16_t)v; break;
    }
}

static void fill_rect(const struct ntos_framebuffer *fb, uint32_t x, uint32_t y,
                      uint32_t w, uint32_t h, uint32_t colour)
{
    uint32_t bytes = fb->bpp / 8;
    for (uint32_t j = 0; j < h && y + j < fb->height; j++) {
        uint8_t *row = (uint8_t *)(uintptr_t)fb->phys_addr + (uint64_t)(y + j) * fb->pitch + (uint64_t)x * bytes;
        for (uint32_t i = 0; i < w && x + i < fb->width; i++)
            put_px(fb, row + i * bytes, colour);
    }
}

void fb_splash(const struct ntos_framebuffer *fb, const char *text)
{
    if (!fb->phys_addr || !fb->width || !fb->height) return;
    if (fb->bpp != 32 && fb->bpp != 24 && fb->bpp != 16) return;

    /* vertical gradient, (8,10,22) at the top to (26,34,66) at the bottom */
    for (uint32_t y = 0; y < fb->height; y++) {
        uint32_t t = y * 255 / (fb->height - 1 ? fb->height - 1 : 1);
        fill_rect(fb, 0, y, fb->width, 1,
                  pack(fb, (uint8_t)(8 + (18 * t) / 255), (uint8_t)(10 + (24 * t) / 255), (uint8_t)(22 + (44 * t) / 255)));
    }

    uint32_t n = 0;
    while (text[n]) n++;
    uint32_t scale = fb->width >= 1024 ? 12 : 9;
    uint32_t gw = 5 * scale, gap = scale, th = 7 * scale;
    uint32_t tw = n * gw + (n ? n - 1 : 0) * gap;
    uint32_t x0 = fb->width > tw ? (fb->width - tw) / 2 : 0;
    uint32_t y0 = fb->height > th ? (fb->height - th) / 2 : 0;
    uint32_t ink = pack(fb, 0xE8, 0xEC, 0xF6);

    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *g = glyph(text[i]);
        if (!g) continue;
        for (uint32_t row = 0; row < 7; row++)
            for (uint32_t col = 0; col < 5; col++)
                if (g[row] & (0x10 >> col))
                    fill_rect(fb, x0 + i * (gw + gap) + col * scale, y0 + row * scale, scale, scale, ink);
    }
}
