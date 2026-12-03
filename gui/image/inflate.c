/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "inflate.h"

static const uint16_t lbase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,
                                    131,163,195,227,258 };
static const uint8_t lext[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const uint16_t dbase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
                                    1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
static const uint8_t dext[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
static const uint8_t clorder[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };

static int next_byte(struct ntos_inflate *z)
{
    while (z->p >= z->end) {
        if (!z->refill || !z->refill(z)) { z->err = 1; return 0; }
    }
    return *z->p++;
}

static uint32_t getbits(struct ntos_inflate *z, int n)
{
    while (z->nbits < n) {
        z->bits |= (uint32_t)next_byte(z) << z->nbits;
        z->nbits += 8;
    }
    uint32_t v = z->bits & ((1u << n) - 1);
    z->bits >>= n;
    z->nbits -= n;
    return v;
}

static void flush(struct ntos_inflate *z)
{
    uint32_t n = z->pos - z->flushed;
    if (n && !z->stopped && z->sink(z->ctx, z->win + (z->flushed & 32767), n))
        z->stopped = 1;
    z->flushed = z->pos;
}

static inline void put(struct ntos_inflate *z, uint8_t b)
{
    z->win[z->pos++ & 32767] = b;
    if (!(z->pos & 32767))
        flush(z);
}

static void huff_build(struct huff *h, const uint8_t *len, unsigned n)
{
    uint16_t offs[16];
    memset(h->counts, 0, sizeof h->counts);
    for (unsigned i = 0; i < n; i++) h->counts[len[i]]++;
    h->counts[0] = 0;
    offs[0] = offs[1] = 0;
    for (int i = 1; i < 15; i++) offs[i + 1] = offs[i] + h->counts[i];
    for (unsigned i = 0; i < n; i++)
        if (len[i]) h->syms[offs[len[i]]++] = (uint16_t)i;
}

static int huff_decode(struct ntos_inflate *z, const struct huff *h, unsigned nsyms)
{
    int sum = 0, cur = 0, len = 0;
    do {
        cur = 2 * cur + (int)getbits(z, 1);
        if (++len > 15) { z->err = 1; return 0; }
        sum += h->counts[len];
        cur -= h->counts[len];
    } while (cur >= 0);
    if (sum + cur >= (int)nsyms) { z->err = 1; return 0; }
    return h->syms[sum + cur];
}

static void inflate_block(struct ntos_inflate *z)
{
    while (!z->err && !z->stopped) {
        int sym = huff_decode(z, &z->lit, 288);
        if (z->err) return;
        if (sym < 256) { put(z, (uint8_t)sym); continue; }
        if (sym == 256) return;
        sym -= 257;
        if (sym >= 29) { z->err = 1; return; }
        uint32_t len = lbase[sym] + getbits(z, lext[sym]);
        int ds = huff_decode(z, &z->dist, 30);
        if (z->err || ds >= 30) { z->err = 1; return; }
        uint32_t dist = dbase[ds] + getbits(z, dext[ds]);
        if (dist > z->pos) { z->err = 1; return; }
        while (len--) put(z, z->win[(z->pos - dist) & 32767]);
    }
}

static void read_dynamic(struct ntos_inflate *z)
{
    uint8_t len[288 + 32];
    unsigned hlit = getbits(z, 5) + 257, hdist = getbits(z, 5) + 1, hclen = getbits(z, 4) + 4;
    if (hlit > 286 || hdist > 30) { z->err = 1; return; }
    memset(len, 0, 19);
    for (unsigned i = 0; i < hclen; i++) len[clorder[i]] = (uint8_t)getbits(z, 3);
    huff_build(&z->lit, len, 19);          /* code-length code lives in lit temporarily */
    unsigned n = 0;
    while (n < hlit + hdist && !z->err) {
        int sym = huff_decode(z, &z->lit, 19);
        if (z->err) return;
        if (sym < 16) { len[n++] = (uint8_t)sym; continue; }
        uint8_t prev = 0;
        unsigned rep;
        if (sym == 16) {
            if (!n) { z->err = 1; return; }
            prev = len[n - 1]; rep = 3 + getbits(z, 2);
        } else if (sym == 17) rep = 3 + getbits(z, 3);
        else rep = 11 + getbits(z, 7);
        if (n + rep > hlit + hdist) { z->err = 1; return; }
        while (rep--) len[n++] = prev;
    }
    if (z->err) return;
    /* the buffer len[] was overwritten above; the code-length code is no longer needed */
    huff_build(&z->lit, len, hlit);
    huff_build(&z->dist, len + hlit, hdist);
}

static void fixed_tables(struct ntos_inflate *z)
{
    uint8_t len[288];
    int i = 0;
    for (; i < 144; i++) len[i] = 8;
    for (; i < 256; i++) len[i] = 9;
    for (; i < 280; i++) len[i] = 7;
    for (; i < 288; i++) len[i] = 8;
    huff_build(&z->lit, len, 288);
    memset(len, 5, 30);
    huff_build(&z->dist, len, 30);
}

void ntos_inflate_init(struct ntos_inflate *z, const uint8_t *p, size_t n, ntos_inflate_refill refill,
                       ntos_inflate_sink sink, void *ctx)
{
    z->p = p; z->end = p + n;
    z->refill = refill; z->sink = sink; z->ctx = ctx;
    z->bits = 0; z->nbits = 0; z->err = 0; z->stopped = 0;
    z->pos = z->flushed = 0;
}

int ntos_zlib_header(struct ntos_inflate *z)
{
    unsigned cmf = (unsigned)next_byte(z), flg = (unsigned)next_byte(z);
    if (z->err || (cmf & 15) != 8 || (cmf >> 4) > 7 || ((cmf << 8 | flg) % 31) || (flg & 32))
        return -1;
    return 0;
}

int ntos_inflate(struct ntos_inflate *z)
{
    int final;
    do {
        final = (int)getbits(z, 1);
        unsigned type = getbits(z, 2);
        if (z->err) break;
        if (type == 0) {
            z->bits = 0; z->nbits = 0;    /* drop to byte boundary (bits buffer holds < 8 spare bits) */
            unsigned len = (unsigned)next_byte(z); len |= (unsigned)next_byte(z) << 8;
            unsigned nlen = (unsigned)next_byte(z); nlen |= (unsigned)next_byte(z) << 8;
            if (z->err || (len ^ 0xFFFF) != nlen) { z->err = 1; break; }
            while (len-- && !z->err && !z->stopped) put(z, (uint8_t)next_byte(z));
        } else if (type == 1) {
            fixed_tables(z);
            inflate_block(z);
        } else if (type == 2) {
            read_dynamic(z);
            if (!z->err) inflate_block(z);
        } else {
            z->err = 1;
        }
    } while (!final && !z->err && !z->stopped);
    if (!z->err)
        flush(z);
    return z->err ? -1 : 0;
}
