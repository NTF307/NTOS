/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "image.h"

static uint32_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | rd16(p + 2) << 16; }

struct bmp {
    uint32_t off, hdr, w, bpp, comp, ncol, pal_off;
    int32_t h;              /* signed: negative = top-down */
    uint32_t mask[4];       /* R G B A */
    uint32_t stride;
};

static int bmp_parse(const uint8_t *d, size_t n, struct bmp *b)
{
    if (n < 26 || d[0] != 'B' || d[1] != 'M') return -NTOS_EINVAL;
    b->off = rd32(d + 10);
    b->hdr = rd32(d + 14);
    if (b->hdr == 12) {
        b->w = rd16(d + 18); b->h = (int16_t)rd16(d + 20);
        b->bpp = rd16(d + 24); b->comp = 0; b->ncol = 0;
    } else if (b->hdr >= 40 && b->hdr <= 124 && n >= 14 + b->hdr) {
        b->w = rd32(d + 18); b->h = (int32_t)rd32(d + 22);
        b->bpp = rd16(d + 28); b->comp = rd32(d + 30); b->ncol = rd32(d + 46);
    } else
        return -NTOS_EINVAL;
    b->pal_off = 14 + b->hdr;
    uint32_t ah = b->h < 0 ? 0u - (uint32_t)b->h : (uint32_t)b->h;
    if (!b->w || !ah || b->w > NTOS_IMAGE_MAX_DIM || ah > NTOS_IMAGE_MAX_DIM) return -NTOS_EINVAL;
    if (b->comp != 0 && b->comp != 3 && b->comp != 6) return -NTOS_ENOSYS;   /* no RLE */
    if (b->bpp != 1 && b->bpp != 4 && b->bpp != 8 && b->bpp != 16 && b->bpp != 24 && b->bpp != 32)
        return -NTOS_EINVAL;
    if ((b->comp == 3 || b->comp == 6) && b->bpp != 16 && b->bpp != 32) return -NTOS_EINVAL;
    memset(b->mask, 0, sizeof b->mask);
    if (b->bpp == 16) { b->mask[0] = 31u << 10; b->mask[1] = 31u << 5; b->mask[2] = 31; }
    if (b->bpp == 32) { b->mask[0] = 255u << 16; b->mask[1] = 255u << 8; b->mask[2] = 255; }
    if (b->comp == 3 || b->comp == 6) {
        /* masks follow a 40-byte header, or are inside V4/V5 headers at offset 54 */
        if (n < 14 + 40 + 12) return -NTOS_EINVAL;
        for (int i = 0; i < 3; i++) b->mask[i] = rd32(d + 54 + 4 * i);
        if (b->hdr >= 56 || b->comp == 6) {
            if (n >= 14 + 40 + 16) b->mask[3] = rd32(d + 66);
        }
        if (b->hdr == 40) b->pal_off += b->comp == 6 ? 16 : 12;
    } else if (b->hdr >= 108 && b->bpp == 32) {
        b->mask[3] = rd32(d + 66);   /* V4+ with BI_RGB: alpha mask may be given */
        if (b->mask[3]) { b->mask[0] = rd32(d + 54); b->mask[1] = rd32(d + 58); b->mask[2] = rd32(d + 62); }
    }
    if (b->bpp <= 8) {
        b->ncol = b->ncol ? b->ncol : 1u << b->bpp;
        if (b->ncol > (1u << b->bpp)) b->ncol = 1u << b->bpp;
    }
    b->stride = (((uint64_t)b->w * b->bpp + 31) / 32) * 4;
    if ((uint64_t)b->off + (uint64_t)b->stride * ah > n) return -NTOS_EINVAL;
    return 0;
}

int ntos_bmp_info(const uint8_t *d, size_t n, struct ntos_image_info *i)
{
    struct bmp b;
    int r = bmp_parse(d, n, &b);
    if (r) return r;
    i->format = NTOS_IMG_BMP;
    i->width = (int32_t)b.w;
    i->height = b.h < 0 ? -b.h : b.h;
    i->has_alpha = b.bpp == 32;
    i->work_size = 0;
    return 0;
}

/* extract a masked channel scaled to 8 bits */
static uint32_t chan(uint32_t v, uint32_t mask, int *present)
{
    if (!mask) { *present = 0; return 255; }
    int sh = 0;
    while (!(mask >> sh & 1)) sh++;
    uint32_t m = mask >> sh, c = v >> sh & m;
    *present = 1;
    return m == 255 ? c : c * 255 / m;
}

int ntos_bmp_decode(const uint8_t *d, size_t n, uint32_t *out, int stride)
{
    struct bmp b;
    int r = bmp_parse(d, n, &b);
    if (r) return r;
    uint32_t ah = b.h < 0 ? (uint32_t)-b.h : (uint32_t)b.h;
    uint32_t pal[256];
    if (b.bpp <= 8) {
        uint32_t esz = b.hdr == 12 ? 3 : 4;
        if ((uint64_t)b.pal_off + (uint64_t)b.ncol * esz > n) return -NTOS_EINVAL;
        for (uint32_t i = 0; i < b.ncol; i++) {
            const uint8_t *e = d + b.pal_off + i * esz;
            pal[i] = 255u << 24 | (uint32_t)e[2] << 16 | (uint32_t)e[1] << 8 | e[0];
        }
        for (uint32_t i = b.ncol; i < 256; i++) pal[i] = 255u << 24;
    }
    /* 32-bit BI_RGB without an explicit alpha mask: honour alpha only if any byte is non-zero */
    int use_alpha = b.mask[3] != 0;
    if (b.bpp == 32 && !b.mask[3] && b.comp == 0) {
        for (uint32_t y = 0; y < ah && !use_alpha; y++)
            for (uint32_t x = 0; x < b.w; x++)
                if (d[b.off + y * b.stride + x * 4 + 3]) { use_alpha = 1; break; }
        if (use_alpha) b.mask[3] = 255u << 24;
    }
    for (uint32_t y = 0; y < ah; y++) {
        const uint8_t *row = d + b.off + (b.h < 0 ? y : ah - 1 - y) * b.stride;
        uint32_t *o = out + (size_t)y * stride;
        for (uint32_t x = 0; x < b.w; x++) {
            uint32_t px;
            switch (b.bpp) {
            case 1: px = pal[row[x >> 3] >> (7 - (x & 7)) & 1]; break;
            case 4: px = pal[(x & 1) ? row[x >> 1] & 15 : row[x >> 1] >> 4]; break;
            case 8: px = pal[row[x]]; break;
            case 24: px = 255u << 24 | (uint32_t)row[x * 3 + 2] << 16 | (uint32_t)row[x * 3 + 1] << 8 | row[x * 3]; break;
            default: {
                uint32_t v = b.bpp == 16 ? rd16(row + x * 2) : rd32(row + x * 4);
                int p;
                uint32_t rr = chan(v, b.mask[0], &p), g = chan(v, b.mask[1], &p), bl = chan(v, b.mask[2], &p);
                uint32_t a = use_alpha ? chan(v, b.mask[3], &p) : 255;
                px = a << 24 | rr << 16 | g << 8 | bl;
            }
            }
            o[x] = px;
        }
    }
    return 0;
}
