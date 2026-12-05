/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* PNG writer for screenshots: 8-bit RGB, per-row filter (None/Sub/Up, smallest sum wins), one deflate block with
 * the fixed Huffman codes and greedy LZ77 matches (one hash slot per 3-byte key). Screens of flat UI colours
 * shrink 10-30x this way; a dynamic-Huffman encoder would win another ~20% for several KB more code. */
#include <string.h>
#include "image.h"

struct bw { uint8_t *p; size_t n, cap; uint32_t acc; int bits; };

static void put_bits(struct bw *b, uint32_t v, int n)            /* LSB first, as deflate wants */
{
    b->acc |= v << b->bits; b->bits += n;
    while (b->bits >= 8) { if (b->n < b->cap) b->p[b->n] = (uint8_t)b->acc; b->n++; b->acc >>= 8; b->bits -= 8; }
}
static void put_code(struct bw *b, uint32_t code, int n)          /* Huffman codes go MSB first */
{
    uint32_t r = 0;
    for (int i = 0; i < n; i++) r |= ((code >> i) & 1u) << (n - 1 - i);
    put_bits(b, r, n);
}
static void lit(struct bw *b, int v)
{
    if (v < 144) put_code(b, 0x30u + (uint32_t)v, 8);
    else if (v < 256) put_code(b, 0x190u + (uint32_t)(v - 144), 9);
    else if (v < 280) put_code(b, (uint32_t)(v - 256), 7);
    else put_code(b, 0xC0u + (uint32_t)(v - 280), 8);
}

static const uint16_t LBASE[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115,
                                    131, 163, 195, 227, 258 };
static const uint8_t LEXT[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t DBASE[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537,
                                    2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };

static void match(struct bw *b, int len, int dist)
{
    int i = 28;
    while (LBASE[i] > len) i--;
    lit(b, 257 + i);
    if (LEXT[i]) put_bits(b, (uint32_t)(len - LBASE[i]), LEXT[i]);
    int d = 29;
    while (DBASE[d] > dist) d--;
    put_code(b, (uint32_t)d, 5);
    int de = d < 4 ? 0 : (d - 2) / 2;
    if (de) put_bits(b, (uint32_t)(dist - DBASE[d]), de);
}

#define HBITS 15
static void deflate_fixed(struct bw *b, const uint8_t *s, size_t n, uint32_t *head)
{
    for (size_t i = 0; i < (1u << HBITS); i++) head[i] = 0xFFFFFFFFu;
    put_bits(b, 1, 1); put_bits(b, 1, 2);                          /* BFINAL, fixed Huffman */
    size_t i = 0;
    while (i < n) {
        int best = 0; size_t from = 0;
        if (i + 3 <= n) {
            uint32_t h = ((uint32_t)s[i] << 16 | (uint32_t)s[i + 1] << 8 | s[i + 2]) * 2654435761u >> (32 - HBITS);
            uint32_t c = head[h];
            head[h] = (uint32_t)i;
            if (c != 0xFFFFFFFFu && i - c <= 32768) {
                size_t max = n - i < 258 ? n - i : 258;
                size_t l = 0;
                while (l < max && s[c + l] == s[i + l]) l++;
                if (l >= 3) { best = (int)l; from = c; }
            }
        }
        if (best) {
            match(b, best, (int)(i - from));
            for (size_t k = i + 1; k < i + (size_t)best && k + 3 <= n; k++)   /* keep the table fresh inside the match */
                head[((uint32_t)s[k] << 16 | (uint32_t)s[k + 1] << 8 | s[k + 2]) * 2654435761u >> (32 - HBITS)] = (uint32_t)k;
            i += (size_t)best;
        } else lit(b, s[i++]);
    }
    lit(b, 256);
    if (b->bits) put_bits(b, 0, 8 - b->bits);
}

static uint32_t crc_upd(uint32_t c, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) { c ^= p[i]; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; }
    return c;
}
static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void chunk_crc(uint8_t *start, size_t data_len)           /* start = length field; writes the CRC after the data */
{
    be32(start + 8 + data_len, ~crc_upd(0xFFFFFFFFu, start + 4, 4 + data_len));
}

int ntos_deflate(const uint8_t *s, size_t n, void *(*re)(void *ctx, void *p, size_t n), void *ctx, uint8_t **out, size_t *out_len)
{
    *out = 0; *out_len = 0;
    size_t cap = n + n / 8 + 64;                                  /* fixed codes: at most 9 bits a byte */
    uint32_t *head = re(ctx, 0, sizeof(uint32_t) << HBITS);
    uint8_t *o = re(ctx, 0, cap);
    if (!head || !o) { re(ctx, head, 0); re(ctx, o, 0); return -NTOS_ENOMEM; }
    struct bw b = { o, 0, cap, 0, 0 };
    deflate_fixed(&b, s, n, head);
    re(ctx, head, 0);
    if (b.n > cap) { re(ctx, o, 0); return -NTOS_ENOMEM; }
    *out = o; *out_len = b.n;
    return 0;
}

int ntos_png_encode(const uint32_t *px, int w, int h, int stride, void *(*re)(void *ctx, void *p, size_t n), void *ctx,
                    uint8_t **out, size_t *out_len)
{
    *out = 0; *out_len = 0;
    if (w < 1 || h < 1 || w > 16384 || h > 16384 || stride < w) return -NTOS_EINVAL;
    size_t row = (size_t)w * 3 + 1, raw_n = row * (size_t)h;
    uint8_t *raw = re(ctx, 0, raw_n);
    uint8_t *tmp = re(ctx, 0, row * 4);                           /* the row in RGB + the three filtered candidates */
    uint32_t *head = re(ctx, 0, sizeof(uint32_t) << HBITS);
    size_t cap = 8 + 25 + 12 + 2 + raw_n + raw_n / 8 + 64 + 4 + 12;   /* fixed codes: at most 9 bits a byte */
    uint8_t *o = re(ctx, 0, cap);
    if (!raw || !tmp || !head || !o) { re(ctx, raw, 0); re(ctx, tmp, 0); re(ctx, head, 0); re(ctx, o, 0); return -NTOS_ENOMEM; }
    uint8_t *cur = tmp, *prev = tmp + row;                        /* cur/prev hold plain RGB (index 1..) */
    memset(prev, 0, row);
    for (int y = 0; y < h; y++) {
        const uint32_t *s = px + (size_t)y * stride;
        for (int x = 0; x < w; x++) { cur[1 + x * 3] = (uint8_t)(s[x] >> 16); cur[2 + x * 3] = (uint8_t)(s[x] >> 8); cur[3 + x * 3] = (uint8_t)s[x]; }
        uint8_t *d = raw + (size_t)y * row;
        uint32_t sum[3] = { 0, 0, 0 };
        for (size_t i = 1; i < row; i++) {
            uint8_t v = cur[i], sb = (uint8_t)(v - (i > 3 ? cur[i - 3] : 0)), up = (uint8_t)(v - prev[i]);
            sum[0] += v < 128 ? v : 256u - v; sum[1] += sb < 128 ? sb : 256u - sb; sum[2] += up < 128 ? up : 256u - up;
        }
        int f = sum[1] < sum[0] ? (sum[2] < sum[1] ? 2 : 1) : (sum[2] < sum[0] ? 2 : 0);
        d[0] = (uint8_t)f;
        for (size_t i = 1; i < row; i++)
            d[i] = f == 0 ? cur[i] : f == 1 ? (uint8_t)(cur[i] - (i > 3 ? cur[i - 3] : 0)) : (uint8_t)(cur[i] - prev[i]);
        uint8_t *t = prev; prev = cur; cur = t;
    }
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    memcpy(o, sig, 8);
    uint8_t *ih = o + 8;                                          /* IHDR */
    be32(ih, 13); memcpy(ih + 4, "IHDR", 4); be32(ih + 8, (uint32_t)w); be32(ih + 12, (uint32_t)h);
    ih[16] = 8; ih[17] = 2; ih[18] = 0; ih[19] = 0; ih[20] = 0;
    chunk_crc(ih, 13);
    uint8_t *id = o + 33;                                         /* IDAT: zlib header, deflate, Adler-32 */
    memcpy(id + 4, "IDAT", 4);
    id[8] = 0x78; id[9] = 0x01;
    struct bw b = { id + 10, 0, cap - 33 - 10 - 4 - 4 - 12, 0, 0 };
    deflate_fixed(&b, raw, raw_n, head);
    int ok = b.n <= b.cap;
    if (ok) {
        uint32_t a = 1, c = 0;
        for (size_t i = 0; i < raw_n; i++) { a += raw[i]; if (a >= 65521) a -= 65521; c += a; if (c >= 65521) c -= 65521; }
        be32(id + 10 + b.n, c << 16 | a);
        size_t dl = 2 + b.n + 4;
        be32(id, (uint32_t)dl);
        chunk_crc(id, dl);
        uint8_t *ie = id + 12 + dl;
        be32(ie, 0); memcpy(ie + 4, "IEND", 4); chunk_crc(ie, 0);
        *out_len = (size_t)(ie + 12 - o);
        *out = o;
    }
    re(ctx, raw, 0); re(ctx, tmp, 0); re(ctx, head, 0);
    if (!ok) { re(ctx, o, 0); return -NTOS_ENOMEM; }
    return 0;
}
