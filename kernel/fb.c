/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Early framebuffer output: boot splash and the panic screen. Placeholder until
 * the real compositor exists. Handles 32/24/16 bpp via the colour masks. The
 * framebuffer is mapped write-combining (PAT). */
#include "kernel.h"
#include "brand.h"

static struct ntos_framebuffer fb;
static uint8_t *fbv;
static uint32_t pan_x, pan_y, pan_scale;

/* 5x7 font, ASCII 32..95; lowercase is drawn as uppercase. Row bits: bit4 = leftmost. */
static const uint8_t font[64][7] = {
    {0,0,0,0,0,0,0},{4,4,4,4,4,0,4},{10,10,10,0,0,0,0},{10,10,31,10,31,10,10},
    {4,15,20,14,5,30,4},{24,25,2,4,8,19,3},{12,18,20,8,21,18,13},{12,4,8,0,0,0,0},
    {2,4,8,8,8,4,2},{8,4,2,2,2,4,8},{0,4,21,14,21,4,0},{0,4,4,31,4,4,0},
    {0,0,0,0,12,4,8},{0,0,0,31,0,0,0},{0,0,0,0,0,12,12},{1,1,2,4,8,16,16},
    {14,17,19,21,25,17,14},{4,12,4,4,4,4,14},{14,17,1,2,4,8,31},{31,2,4,2,1,17,14},
    {2,6,10,18,31,2,2},{31,16,30,1,1,17,14},{6,8,16,30,17,17,14},{31,1,2,4,8,8,8},
    {14,17,17,14,17,17,14},{14,17,17,15,1,2,12},{0,12,12,0,12,12,0},{0,12,12,0,12,4,8},
    {2,4,8,16,8,4,2},{0,0,31,0,31,0,0},{8,4,2,1,2,4,8},{14,17,1,2,4,0,4},
    {14,17,23,21,23,16,14},{14,17,17,31,17,17,17},{30,17,17,30,17,17,30},{14,17,16,16,16,17,14},
    {30,17,17,17,17,17,30},{31,16,16,30,16,16,31},{31,16,16,30,16,16,16},{14,17,16,23,17,17,15},
    {17,17,17,31,17,17,17},{14,4,4,4,4,4,14},{7,2,2,2,2,18,12},{17,18,20,24,20,18,17},
    {16,16,16,16,16,16,31},{17,27,21,21,17,17,17},{17,25,21,19,17,17,17},{14,17,17,17,17,17,14},
    {30,17,17,30,16,16,16},{14,17,17,17,21,18,13},{30,17,17,30,20,18,17},{15,16,16,14,1,1,30},
    {31,4,4,4,4,4,4},{17,17,17,17,17,17,14},{17,17,17,17,17,10,4},{17,17,17,21,21,21,10},
    {17,17,10,4,10,17,17},{17,17,10,4,4,4,4},{31,1,2,4,8,16,31},{14,8,8,8,8,8,14},
    {16,16,8,4,2,1,1},{14,2,2,2,2,2,14},{4,10,17,0,0,0,0},{0,0,0,0,0,0,31},
};
static const uint8_t font_box[7] = { 31, 17, 17, 17, 17, 17, 31 };

static const uint8_t *glyph(char c)
{
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    if (c < 32 || c > 95) return font_box;
    return font[c - 32];
}

int fb_ready(void) { return fbv != 0; }

static size_t fb_mapped;
static void (*fb_update)(int32_t x, int32_t y, int32_t w, int32_t h);

void fb_init(const struct ntos_framebuffer *f)
{
    if (fbv && fb_mapped) mmio_unmap(fbv, fb_mapped);      /* a live mode change maps the new layout */
    fb = *f;
    fbv = 0;
    fb_mapped = 0;
    if (!fb.phys_addr || !fb.width || !fb.height) return;
    if (fb.bpp != 32 && fb.bpp != 24 && fb.bpp != 16) return;
    fb_mapped = (size_t)fb.pitch * fb.height;
    fbv = mmio_map_wc(fb.phys_addr, fb_mapped);
}

void fb_set_update(void (*fn)(int32_t x, int32_t y, int32_t w, int32_t h)) { fb_update = fn; }

static uint32_t pack(uint8_t r, uint8_t g, uint8_t b)
{
    return ((uint32_t)(r >> (8 - fb.red_size))   << fb.red_pos) |
           ((uint32_t)(g >> (8 - fb.green_size)) << fb.green_pos) |
           ((uint32_t)(b >> (8 - fb.blue_size))  << fb.blue_pos);
}

static void put_px(uint8_t *p, uint32_t v)
{
    switch (fb.bpp) {
    case 32: *(volatile uint32_t *)p = v; break;
    case 24: p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); break;
    case 16: *(volatile uint16_t *)p = (uint16_t)v; break;
    }
}

static void fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t colour)
{
    uint32_t bytes = fb.bpp / 8;
    for (uint32_t j = 0; j < h && y + j < fb.height; j++) {
        uint8_t *row = fbv + (uint64_t)(y + j) * fb.pitch + (uint64_t)x * bytes;
        for (uint32_t i = 0; i < w && x + i < fb.width; i++) put_px(row + i * bytes, colour);
    }
}

static void draw_text(uint32_t x, uint32_t y, const char *s, uint32_t scale, uint32_t colour)
{
    for (; *s; s++, x += 6 * scale) {
        const uint8_t *g = glyph(*s);
        for (uint32_t row = 0; row < 7; row++)
            for (uint32_t col = 0; col < 5; col++)
                if (g[row] & (0x10 >> col)) fill_rect(x + col * scale, y + row * scale, scale, scale, colour);
    }
}

static uint32_t text_width(const char *s, uint32_t scale)
{
    uint32_t n = 0;
    while (s[n]) n++;
    return n ? n * 6 * scale - scale : 0;
}

void fb_splash(const char *text)
{
    if (!fbv) return;
    for (uint32_t y = 0; y < fb.height; y++) {
        uint32_t t = y * 255 / (fb.height - 1 ? fb.height - 1 : 1);
        fill_rect(0, y, fb.width, 1, pack((uint8_t)(SPLASH_TOP_R + ((SPLASH_BOT_R - SPLASH_TOP_R) * t) / 255), (uint8_t)(SPLASH_TOP_G + ((SPLASH_BOT_G - SPLASH_TOP_G) * t) / 255), (uint8_t)(SPLASH_TOP_B + ((SPLASH_BOT_B - SPLASH_TOP_B) * t) / 255)));
    }
    uint32_t scale = fb.width >= 1024 ? 12 : 9;
    uint32_t tw = text_width(text, scale), th = 7 * scale;
    draw_text(fb.width > tw ? (fb.width - tw) / 2 : 0, fb.height > th ? (fb.height - th) / 2 : 0, text, scale, pack(SPLASH_INK_R, SPLASH_INK_G, SPLASH_INK_B));
}

/* ---- panic screen: plain colours, no locks, no allocation ---------------------- */
void fb_panic_begin(void)
{
    if (!fbv) return;
    fill_rect(0, 0, fb.width, fb.height, pack(BRAND_INK_R, BRAND_INK_G, BRAND_INK_B));
    pan_scale = fb.width >= 1024 ? 2 : 1;
    fill_rect(0, 0, fb.width, 8 * pan_scale * 4 + 16, pack(BRAND_RED_R, BRAND_RED_G, BRAND_RED_B));
    draw_text(24, 12, "NTOS STOPPED", 4 * pan_scale, pack(BRAND_CREAM_R, BRAND_CREAM_G, BRAND_CREAM_B));
    pan_x = 24;
    pan_y = 8 * pan_scale * 4 + 40;
}

void fb_panic_line(const char *s)
{
    if (!fbv) return;
    uint32_t lh = 9 * pan_scale;
    if (pan_y + lh > fb.height) return;
    draw_text(pan_x, pan_y, s, pan_scale, pack(BRAND_CREAM_R, BRAND_CREAM_G, BRAND_CREAM_B));
    pan_y += lh + 2;
}

/* ---- text console support ------------------------------------------------------------------ */
int fb_size(uint32_t *w, uint32_t *h)
{
    if (!fbv) return 0;
    *w = fb.width; *h = fb.height;
    return 1;
}

void fb_fill_rgb(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb)
{
    if (!fbv) return;
    fill_rect(x, y, w, h, pack((uint8_t)(rgb >> 16), (uint8_t)(rgb >> 8), (uint8_t)rgb));
}

/* One character cell: cov[w*h] is 0..255 foreground coverage; fg/bg are 0xRRGGBB. */
void fb_cell(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *cov, uint32_t fg, uint32_t bg)
{
    if (!fbv) return;
    uint32_t bytes = fb.bpp / 8;
    for (uint32_t j = 0; j < h && y + j < fb.height; j++) {
        uint8_t *row = fbv + (uint64_t)(y + j) * fb.pitch + (uint64_t)x * bytes;
        for (uint32_t i = 0; i < w && x + i < fb.width; i++) {
            uint32_t a = cov[j * w + i], na = 255 - a;
            uint8_t r = (uint8_t)((((fg >> 16) & 255) * a + ((bg >> 16) & 255) * na) / 255);
            uint8_t g = (uint8_t)((((fg >> 8) & 255) * a + ((bg >> 8) & 255) * na) / 255);
            uint8_t b = (uint8_t)(((fg & 255) * a + (bg & 255) * na) / 255);
            put_px(row + i * bytes, pack(r, g, b));
        }
    }
}

/* Copies a rectangle of an ARGB8888 back buffer to the display (any 32/24/16 bpp layout). */
void fb_blit(const uint32_t *src, uint32_t stride_px, int32_t x, int32_t y, int32_t w, int32_t h)
{
    if (!fbv) return;
    if (x < 0) { w += x; src -= x; x = 0; }
    if (y < 0) { h += y; src -= (int64_t)y * stride_px; y = 0; }
    if (x + w > (int32_t)fb.width) w = (int32_t)fb.width - x;
    if (y + h > (int32_t)fb.height) h = (int32_t)fb.height - y;
    if (w <= 0 || h <= 0) return;
    uint32_t bytes = fb.bpp / 8;
    int fast = fb.bpp == 32 && fb.red_pos == 16 && fb.green_pos == 8 && fb.blue_pos == 0 && fb.red_size == 8 &&
               fb.green_size == 8 && fb.blue_size == 8;
    if (fb_update) {                                       /* after the copy: the device reads it then */
        for (int32_t j = 0; j < h; j++) {
            const uint32_t *sp = src + (size_t)j * stride_px;
            uint8_t *dp = fbv + (uint64_t)(y + j) * fb.pitch + (uint64_t)x * bytes;
            if (fast) memcpy(dp, sp, (size_t)w * 4);
            else for (int32_t i = 0; i < w; i++) put_px(dp + i * bytes, pack((uint8_t)(sp[i] >> 16), (uint8_t)(sp[i] >> 8), (uint8_t)sp[i]));
        }
        fb_update(x, y, w, h);
        return;
    }
    for (int32_t j = 0; j < h; j++) {
        const uint32_t *sp = src + (size_t)j * stride_px;
        uint8_t *dp = fbv + (uint64_t)(y + j) * fb.pitch + (uint64_t)x * bytes;
        if (fast) { memcpy(dp, sp, (size_t)w * 4); continue; }
        for (int32_t i = 0; i < w; i++) {
            uint32_t c = sp[i];
            put_px(dp + (size_t)i * bytes, pack((uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c));
        }
    }
}
