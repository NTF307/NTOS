/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "image.h"
#include "inflate.h"

#define LIM_PIXELS (64u * 1024 * 1024)

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

struct png_hdr { uint32_t w, h; uint8_t bd, ct, interlace; int chans; uint32_t bpp_bits; };

static int parse_ihdr(const uint8_t *d, size_t n, struct png_hdr *h)
{
    if (n < 33 || memcmp(d, "\x89PNG\r\n\x1a\n", 8) || be32(d + 8) != 13 || memcmp(d + 12, "IHDR", 4))
        return -NTOS_EINVAL;
    h->w = be32(d + 16); h->h = be32(d + 20);
    h->bd = d[24]; h->ct = d[25]; h->interlace = d[28];
    if (!h->w || !h->h || h->w > NTOS_IMAGE_MAX_DIM || h->h > NTOS_IMAGE_MAX_DIM ||
        (uint64_t)h->w * h->h > LIM_PIXELS)
        return -NTOS_EINVAL;
    if (d[26] != 0 || d[27] != 0 || h->interlace > 1) return -NTOS_EINVAL;
    static const uint8_t chans[7] = { 1, 0, 3, 1, 2, 0, 4 };
    if (h->ct > 6 || !chans[h->ct]) return -NTOS_EINVAL;
    h->chans = chans[h->ct];
    int ok;
    switch (h->ct) {
    case 0: ok = h->bd == 1 || h->bd == 2 || h->bd == 4 || h->bd == 8 || h->bd == 16; break;
    case 3: ok = h->bd == 1 || h->bd == 2 || h->bd == 4 || h->bd == 8; break;
    default: ok = h->bd == 8 || h->bd == 16;
    }
    if (!ok) return -NTOS_EINVAL;
    h->bpp_bits = h->chans * h->bd;
    return 0;
}

static uint32_t rowbytes(const struct png_hdr *h, uint32_t w) { return (w * h->bpp_bits + 7) / 8; }

#define PNG_STATE_ALIGN 8
struct png {
    struct ntos_inflate z;     /* big: keep first */
    struct png_hdr h;
    uint32_t *out; int stride;
    const uint8_t *file, *file_end, *cp;    /* chunk cursor for IDAT refill */
    uint32_t idat_left;
    int pass, row, ph, pw, rb, fill, bpp, done, err;
    uint8_t *cur, *prev;
    uint32_t pal[256];
    uint16_t key[3]; int has_key;
};

static const uint8_t ax[7] = { 0, 4, 0, 2, 0, 1, 0 }, ay[7] = { 0, 0, 4, 0, 2, 0, 1 };
static const uint8_t sx[7] = { 8, 8, 4, 4, 2, 2, 1 }, sy[7] = { 8, 8, 8, 4, 4, 2, 2 };

/* IDAT refill: walk chunks from cursor */
static int png_refill(struct ntos_inflate *z)
{
    struct png *p = (struct png *)z;
    for (;;) {
        if (p->idat_left) {
            p->idat_left = 0;
        }
        if (p->cp + 12 > p->file_end) return 0;
        uint32_t len = be32(p->cp);
        const uint8_t *type = p->cp + 4, *data = p->cp + 8;
        if ((size_t)(p->file_end - data) < (size_t)len + 4) return 0;
        p->cp = data + len + 4;
        if (!memcmp(type, "IDAT", 4)) {
            if (!len) continue;
            z->p = data; z->end = data + len;
            return 1;
        }
        if (!memcmp(type, "IEND", 4)) return 0;
        /* non-IDAT between IDATs is invalid but harmless; skip */
    }
}

static void start_pass(struct png *p)
{
    while (p->pass < (p->h.interlace ? 7 : 1)) {
        if (p->h.interlace) {
            p->pw = (int)((p->h.w - ax[p->pass] + sx[p->pass] - 1) / sx[p->pass]);
            p->ph = (int)((p->h.h - ay[p->pass] + sy[p->pass] - 1) / sy[p->pass]);
            if (p->h.w <= ax[p->pass]) p->pw = 0;
            if (p->h.h <= ay[p->pass]) p->ph = 0;
        } else {
            p->pw = (int)p->h.w; p->ph = (int)p->h.h;
        }
        if (p->pw > 0 && p->ph > 0) {
            p->rb = (int)rowbytes(&p->h, (uint32_t)p->pw) + 1;
            p->row = 0; p->fill = 0;
            memset(p->prev, 0, (size_t)p->rb);
            return;
        }
        p->pass++;
    }
    p->done = 1;
}

static inline int paeth(int a, int b, int c)
{
    int pp = a + b - c, pa = pp > a ? pp - a : a - pp, pb = pp > b ? pp - b : b - pp, pc = pp > c ? pp - c : c - pp;
    return (pa <= pb && pa <= pc) ? a : pb <= pc ? b : c;
}

static int unfilter(struct png *p)
{
    uint8_t *r = p->cur + 1;
    const uint8_t *u = p->prev + 1;
    int n = p->rb - 1, bpp = p->bpp, f = p->cur[0];
    if (f > 4) return -1;
    for (int i = 0; i < n; i++) {
        int a = i >= bpp ? r[i - bpp] : 0, b = u[i], c = i >= bpp ? u[i - bpp] : 0;
        switch (f) {
        case 1: r[i] = (uint8_t)(r[i] + a); break;
        case 2: r[i] = (uint8_t)(r[i] + b); break;
        case 3: r[i] = (uint8_t)(r[i] + ((a + b) >> 1)); break;
        case 4: r[i] = (uint8_t)(r[i] + paeth(a, b, c)); break;
        }
    }
    return 0;
}

static uint32_t sample(const uint8_t *r, uint32_t i, int bd)
{
    switch (bd) {
    case 1: return r[i >> 3] >> (7 - (i & 7)) & 1;
    case 2: return r[i >> 2] >> (6 - 2 * (i & 3)) & 3;
    case 4: return (i & 1) ? r[i >> 1] & 15 : r[i >> 1] >> 4;
    default: return r[i];
    }
}

static void emit_row(struct png *p)
{
    const uint8_t *r = p->cur + 1;
    int bd = p->h.bd, ct = p->h.ct;
    int xs = p->h.interlace ? ax[p->pass] : 0, xstep = p->h.interlace ? sx[p->pass] : 1;
    int y = p->h.interlace ? ay[p->pass] + p->row * sy[p->pass] : p->row;
    uint32_t *o = p->out + (size_t)y * p->stride;
    for (int i = 0; i < p->pw; i++) {
        uint32_t px;
        switch (ct) {
        case 0: {
            uint32_t v = bd == 16 ? (uint32_t)r[i * 2] << 8 | r[i * 2 + 1] : sample(r, (uint32_t)i, bd);
            uint32_t g = bd == 16 ? v >> 8 : bd == 8 ? v : v * 255 / ((1u << bd) - 1);
            uint32_t a = (p->has_key && v == p->key[0]) ? 0 : 255;
            px = a << 24 | g << 16 | g << 8 | g;
            break;
        }
        case 2: {
            uint32_t cs = bd == 16 ? 2 : 1;
            const uint8_t *s = r + i * 3 * cs;
            uint32_t rr = s[0], g = s[cs], b = s[2 * cs], a = 255;
            if (p->has_key) {
                uint32_t vr = bd == 16 ? rr << 8 | s[1] : rr, vg = bd == 16 ? g << 8 | s[cs + 1] : g,
                         vb = bd == 16 ? b << 8 | s[2 * cs + 1] : b;
                if (vr == p->key[0] && vg == p->key[1] && vb == p->key[2]) a = 0;
            }
            px = a << 24 | rr << 16 | g << 8 | b;
            break;
        }
        case 3: px = p->pal[sample(r, (uint32_t)i, bd)]; break;
        case 4: {
            uint32_t cs = bd == 16 ? 2 : 1;
            const uint8_t *s = r + i * 2 * cs;
            px = (uint32_t)s[cs] << 24 | (uint32_t)s[0] << 16 | (uint32_t)s[0] << 8 | s[0];
            break;
        }
        default: {
            uint32_t cs = bd == 16 ? 2 : 1;
            const uint8_t *s = r + i * 4 * cs;
            px = (uint32_t)s[3 * cs] << 24 | (uint32_t)s[0] << 16 | (uint32_t)s[cs] << 8 | s[2 * cs];
        }
        }
        o[xs + i * xstep] = px;
    }
}

static int png_sink(void *ctx, const uint8_t *buf, uint32_t n)
{
    struct png *p = ctx;
    while (n && !p->done) {
        uint32_t take = (uint32_t)(p->rb - p->fill);
        if (take > n) take = n;
        memcpy(p->cur + p->fill, buf, take);
        p->fill += (int)take; buf += take; n -= take;
        if (p->fill == p->rb) {
            if (unfilter(p)) { p->err = 1; return 1; }
            emit_row(p);
            uint8_t *t = p->cur; p->cur = p->prev; p->prev = t;
            p->fill = 0;
            if (++p->row >= p->ph) { p->pass++; start_pass(p); }
        }
    }
    return p->done;
}

static size_t work_need(const struct png_hdr *h)
{
    size_t rb = rowbytes(h, h->w) + 1;
    return sizeof(struct png) + 2 * rb + PNG_STATE_ALIGN;
}

int ntos_png_info(const uint8_t *d, size_t n, struct ntos_image_info *i)
{
    struct png_hdr h;
    int r = parse_ihdr(d, n, &h);
    if (r) return r;
    i->format = NTOS_IMG_PNG;
    i->width = (int32_t)h.w; i->height = (int32_t)h.h;
    i->has_alpha = h.ct == 4 || h.ct == 6 || h.ct == 3 || h.ct == 0 || h.ct == 2;   /* tRNS possible */
    i->work_size = (uint32_t)work_need(&h);
    return 0;
}

int ntos_png_decode(const uint8_t *d, size_t n, uint32_t *out, int stride, void *work, size_t ws)
{
    struct png_hdr h;
    int r = parse_ihdr(d, n, &h);
    if (r) return r;
    uintptr_t a = ((uintptr_t)work + PNG_STATE_ALIGN - 1) & ~(uintptr_t)(PNG_STATE_ALIGN - 1);
    ws -= a - (uintptr_t)work;
    if (ws < work_need(&h) - PNG_STATE_ALIGN) return -NTOS_ENOMEM;
    struct png *p = (struct png *)a;
    p->h = h; p->out = out; p->stride = stride;
    p->file = d; p->file_end = d + n; p->cp = d + 8;
    p->idat_left = 0; p->has_key = 0; p->done = 0; p->err = 0; p->pass = 0;
    size_t rb = rowbytes(&h, h.w) + 1;
    p->cur = (uint8_t *)(p + 1); p->prev = p->cur + rb;
    p->bpp = (int)((h.bpp_bits + 7) / 8);
    for (int i = 0; i < 256; i++) p->pal[i] = 255u << 24;
    /* ancillary: scan all chunks up to first IDAT for PLTE / tRNS */
    int have_plte = 0, seen_idat = 0;
    uint32_t npal = 0;
    for (const uint8_t *c = d + 33; c + 12 <= d + n; ) {
        uint32_t len = be32(c);
        const uint8_t *data = c + 8;
        if ((size_t)(d + n - data) < (size_t)len + 4) break;
        if (!memcmp(c + 4, "IDAT", 4)) { seen_idat = 1; break; }
        if (!memcmp(c + 4, "PLTE", 4) && len % 3 == 0 && len <= 768) {
            npal = len / 3;
            for (uint32_t i = 0; i < npal; i++)
                p->pal[i] = 255u << 24 | (uint32_t)data[i * 3] << 16 | (uint32_t)data[i * 3 + 1] << 8 | data[i * 3 + 2];
            have_plte = 1;
        } else if (!memcmp(c + 4, "tRNS", 4)) {
            if (h.ct == 3) {
                for (uint32_t i = 0; i < len && i < 256; i++)
                    p->pal[i] = (p->pal[i] & ~(255u << 24)) | (uint32_t)data[i] << 24;
            } else if (h.ct == 0 && len >= 2) {
                p->key[0] = (uint16_t)(data[0] << 8 | data[1]);
                if (h.bd < 16) p->key[0] &= (uint16_t)((1u << h.bd) - 1);
                p->has_key = 1;
            } else if (h.ct == 2 && len >= 6) {
                for (int i = 0; i < 3; i++) {
                    p->key[i] = (uint16_t)(data[i * 2] << 8 | data[i * 2 + 1]);
                    if (h.bd < 16) p->key[i] &= 255;
                }
                p->has_key = 1;
            }
        }
        c = data + len + 4;
    }
    if (!seen_idat) return -NTOS_EINVAL;
    if (h.ct == 3 && !have_plte) return -NTOS_EINVAL;
    start_pass(p);
    /* 8-bit key compare for 8-bit samples already masked; for 16-bit compare full values */
    p->cp = d + 8;
    ntos_inflate_init(&p->z, 0, 0, png_refill, png_sink, p);
    if (ntos_zlib_header(&p->z)) return -NTOS_EINVAL;
    int zr = ntos_inflate(&p->z);
    if (p->err) return -NTOS_EINVAL;
    if (!p->done) {
        /* truncated or corrupt: leave decoded rows, report failure */
        return zr ? -NTOS_EINVAL : -NTOS_EINVAL;
    }
    return 0;
}
