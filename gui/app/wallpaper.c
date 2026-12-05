/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Picture wallpaper file (wallpaper.h). */
#include <string.h>
#include <ntos/types.h>
#include "wallpaper.h"
#include "../image/image.h"

/* box-filter shrink: every destination pixel is the average of the source block it covers */
static void shrink(const uint32_t *s, int sw, int sh, uint32_t *d, int dw, int dh)
{
    for (int y = 0; y < dh; y++) {
        int y0 = (int)((int64_t)y * sh / dh), y1 = (int)((int64_t)(y + 1) * sh / dh);
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < dw; x++) {
            int x0 = (int)((int64_t)x * sw / dw), x1 = (int)((int64_t)(x + 1) * sw / dw);
            if (x1 <= x0) x1 = x0 + 1;
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int yy = y0; yy < y1; yy++)
                for (int xx = x0; xx < x1; xx++) {
                    uint32_t p = s[(size_t)yy * sw + xx];
                    r += (p >> 16) & 0xFF; g += (p >> 8) & 0xFF; b += p & 0xFF; n++;
                }
            d[(size_t)y * dw + x] = 0xFF000000u | (r / n) << 16 | (g / n) << 8 | (b / n);
        }
    }
}

int wallpaper_make(const struct app_fs *fs, void *(*re)(void *ctx, void *p, size_t n), void *ctx,
                   const char *src, int max_w, int max_h, uint32_t serial)
{
    if (max_w < 1 || max_h < 1) return -NTOS_EINVAL;
    char *data; size_t len;
    int r = fs_read_file(fs, re, ctx, src, &data, &len);
    if (r < 0) return r;
    struct ntos_image_info info;
    r = ntos_image_info(data, len, &info);
    if (r < 0 || info.format == NTOS_IMG_UNKNOWN) { re(ctx, data, 0); return r < 0 ? r : -NTOS_EINVAL; }
    if ((uint64_t)info.width * (uint64_t)info.height > (64u << 20) / 4) { re(ctx, data, 0); return -NTOS_ENOMEM; }
    uint32_t *px = re(ctx, 0, (size_t)info.width * (size_t)info.height * 4);
    void *work = info.work_size ? re(ctx, 0, info.work_size) : 0;
    if (!px || (info.work_size && !work)) { re(ctx, px, 0); re(ctx, work, 0); re(ctx, data, 0); return -NTOS_ENOMEM; }
    r = ntos_image_decode(data, len, px, info.width, work, info.work_size);
    re(ctx, work, 0);
    re(ctx, data, 0);
    if (r < 0) { re(ctx, px, 0); return r; }
    /* the smallest size that still covers the screen, never bigger than the picture */
    int w = info.width, h = info.height;
    int64_t sx = (int64_t)max_w * 65536 / w, sy = (int64_t)max_h * 65536 / h, s = sx > sy ? sx : sy;
    int dw = w, dh = h;
    if (s < 65536) {
        dw = (int)(((int64_t)w * s + 65535) >> 16); dh = (int)(((int64_t)h * s + 65535) >> 16);
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
    }
    size_t bytes = sizeof(struct ntos_wall_hdr) + (size_t)dw * dh * 4;
    uint8_t *out = re(ctx, 0, bytes);
    if (!out) { re(ctx, px, 0); return -NTOS_ENOMEM; }
    struct ntos_wall_hdr hd = { NTOS_WALLPAPER_MAGIC, (uint32_t)dw, (uint32_t)dh, serial };
    memcpy(out, &hd, sizeof hd);
    uint32_t *op = (uint32_t *)(out + sizeof hd);
    if (dw == w && dh == h) for (size_t i = 0; i < (size_t)w * h; i++) op[i] = px[i] | 0xFF000000u;   /* opaque */
    else shrink(px, w, h, op, dw, dh);
    re(ctx, px, 0);
    if (fs->mkdir) fs->mkdir(fs->ctx, "/etc");                   /* exists on NTOS; may not in a test root */
    r = fs_write_file(fs, NTOS_WALLPAPER_FILE, out, bytes);
    re(ctx, out, 0);
    return r < 0 ? r : 0;
}
