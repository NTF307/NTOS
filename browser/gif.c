/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "gif.h"

int b_is_gif(const uint8_t *d, size_t n) { return n >= 13 && !memcmp(d, "GIF8", 4) && (d[4] == '7' || d[4] == '9') && d[5] == 'a'; }

int b_gif_info(const uint8_t *d, size_t n, int *w, int *h)
{
    if (!b_is_gif(d, n)) return -1;
    *w = d[6] | d[7] << 8;
    *h = d[8] | d[9] << 8;
    return *w > 0 && *h > 0 ? 0 : -1;
}

struct bits { const uint8_t *d; size_t n, pos; int left; uint32_t acc; int nacc; };

/* next data byte of the sub-block chain, or -1 at the terminator / end */
static int next_byte(struct bits *b)
{
    while (b->left == 0) {
        if (b->pos >= b->n) return -1;
        b->left = b->d[b->pos++];
        if (b->left == 0) return -1;
    }
    if (b->pos >= b->n) return -1;
    b->left--;
    return b->d[b->pos++];
}

int b_gif_decode(const uint8_t *d, size_t n, uint32_t *out, int stride)
{
    int W, H;
    if (b_gif_info(d, n, &W, &H) != 0) return -1;
    for (int y = 0; y < H; y++) memset(out + (size_t)y * stride, 0, (size_t)W * 4);
    size_t pos = 13;
    uint32_t gct[256], lct[256];
    int ngct = 0;
    if (d[10] & 0x80) {
        ngct = 2 << (d[10] & 7);
        if (pos + (size_t)ngct * 3 > n) return -1;
        for (int i = 0; i < ngct; i++, pos += 3) gct[i] = 0xFF000000u | d[pos] << 16 | d[pos + 1] << 8 | d[pos + 2];
    }
    int transp = -1;
    while (pos < n) {
        uint8_t t = d[pos++];
        if (t == 0x3B) return -1;                                     /* trailer before any image */
        if (t == 0x21) {                                              /* extension */
            if (pos >= n) return -1;
            uint8_t label = d[pos++];
            if (label == 0xF9 && pos + 5 <= n && d[pos] >= 4) transp = (d[pos + 1] & 1) ? d[pos + 4] : -1;
            while (pos < n && d[pos]) pos += (size_t)d[pos] + 1;      /* sub-blocks */
            pos++;
            continue;
        }
        if (t != 0x2C) return -1;
        if (pos + 9 > n) return -1;
        int fx = d[pos] | d[pos + 1] << 8, fy = d[pos + 2] | d[pos + 3] << 8, fw = d[pos + 4] | d[pos + 5] << 8, fh = d[pos + 6] | d[pos + 7] << 8;
        int flags = d[pos + 8];
        pos += 9;
        const uint32_t *ct = gct;
        int nct = ngct;
        if (flags & 0x80) {
            nct = 2 << (flags & 7);
            if (pos + (size_t)nct * 3 > n) return -1;
            for (int i = 0; i < nct; i++, pos += 3) lct[i] = 0xFF000000u | d[pos] << 16 | d[pos + 1] << 8 | d[pos + 2];
            ct = lct;
        }
        if (!nct || pos >= n) return -1;
        int minbits = d[pos++];
        if (minbits < 2 || minbits > 8) return -1;
        struct bits b = { d, n, pos, 0, 0, 0 };
        uint16_t prefix[4096];
        uint8_t suffix[4096], stack[4097];
        int clear = 1 << minbits, eoi = clear + 1, next = eoi + 1, size = minbits + 1, old = -1;
        uint8_t first = 0;
        int inter = (flags & 0x40) != 0;
        int x = 0, y = 0, pass = 0;
        for (int i = 0; i < clear; i++) { prefix[i] = 0; suffix[i] = (uint8_t)i; }
        for (;;) {
            while (b.nacc < size) {
                int c = next_byte(&b);
                if (c < 0) return 0;                              /* truncated: keep what we have */
                b.acc |= (uint32_t)c << b.nacc;
                b.nacc += 8;
            }
            int code = (int)(b.acc & ((1u << size) - 1));
            b.acc >>= size; b.nacc -= size;
            if (code == clear) { next = eoi + 1; size = minbits + 1; old = -1; continue; }
            if (code == eoi) return 0;
            int sp = 0, cur = code;
            if (old < 0) {
                if (code >= clear) return -1;
                first = suffix[code];
                stack[sp++] = first;
            } else {
                if (code > next || (code == next && next >= 4096)) return -1;
                if (code == next) { stack[sp++] = first; cur = old; }
                while (cur >= clear) { if (sp >= 4096) return -1; stack[sp++] = suffix[cur]; cur = prefix[cur]; }
                first = suffix[cur];
                stack[sp++] = first;
                if (next < 4096) { prefix[next] = (uint16_t)old; suffix[next] = first; next++; if (next == (1 << size) && size < 12) size++; }
            }
            old = code;
            while (sp) {                                          /* pixels come out in reverse */
                uint8_t idx = stack[--sp];
                int px = fx + x, py = fy + y;
                if (px < W && py < H && idx != transp && idx < nct) out[(size_t)py * stride + px] = ct[idx];
                if (++x >= fw) {
                    x = 0;
                    if (inter) {
                        static const int step[4] = { 8, 8, 4, 2 }, start[4] = { 0, 4, 2, 1 };
                        y += step[pass];
                        while (y >= fh && pass < 3) { pass++; y = start[pass]; }
                    } else y++;
                    if (y >= fh) return 0;                        /* frame complete */
                }
            }
        }
    }
    return -1;
}
