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

struct gif {
    const uint8_t *d;
    size_t n, pos;
    int W, H, ngct;
    uint32_t gct[256];
    int gce_disp, gce_delay, gce_transp;                          /* from the last graphic control extension: for the next image */
    int loops, have_loops;                                        /* NETSCAPE2.0 */
};
struct gframe { int x, y, w, h, delay_cs, disposal; };

static size_t skip_blocks(const uint8_t *d, size_t n, size_t pos)
{
    while (pos < n && d[pos]) { pos += (size_t)d[pos] + 1; if (pos > n) return n; }
    return pos < n ? pos + 1 : n;
}

static int gif_open(struct gif *g, const uint8_t *d, size_t n)
{
    if (b_gif_info(d, n, &g->W, &g->H) != 0) return -1;
    g->d = d; g->n = n; g->pos = 13; g->ngct = 0; g->loops = 0; g->have_loops = 0;
    g->gce_disp = 0; g->gce_delay = 0; g->gce_transp = -1;
    if (d[10] & 0x80) {
        g->ngct = 2 << (d[10] & 7);
        if (g->pos + (size_t)g->ngct * 3 > n) return -1;
        for (int i = 0; i < g->ngct; i++, g->pos += 3) g->gct[i] = 0xFF000000u | d[g->pos] << 16 | d[g->pos + 1] << 8 | d[g->pos + 2];
    }
    return 0;
}

/* The next image of the file: 1 = got one (drawn onto canvas, W x H with row pitch stride, when canvas is not NULL), 0 = no more, -1 = bad data.
 * Pixels the frame leaves transparent keep what the canvas has. A frame whose data is cut short keeps the pixels that came out. */
static int gif_next(struct gif *g, struct gframe *fi, uint32_t *canvas, int stride)
{
    const uint8_t *d = g->d;
    size_t n = g->n, pos = g->pos;
    int W = g->W, H = g->H;
    uint32_t lct[256];
    while (pos < n) {
        uint8_t t = d[pos++];
        if (t == 0x3B) break;
        if (t == 0x21) {                                              /* extension */
            if (pos >= n) break;
            uint8_t label = d[pos++];
            if (label == 0xF9 && pos + 5 <= n && d[pos] >= 4) {
                g->gce_disp = (d[pos + 1] >> 2) & 7;
                g->gce_delay = d[pos + 2] | d[pos + 3] << 8;
                g->gce_transp = (d[pos + 1] & 1) ? d[pos + 4] : -1;
            } else if (label == 0xFF && pos + 17 <= n && d[pos] == 11 && !memcmp(d + pos + 1, "NETSCAPE2.0", 11) && d[pos + 12] == 3 && d[pos + 13] == 1) {
                g->loops = d[pos + 14] | d[pos + 15] << 8; g->have_loops = 1;
            }
            pos = skip_blocks(d, n, pos);
            continue;
        }
        if (t != 0x2C || pos + 9 > n) { g->pos = n; return -1; }
        int fx = d[pos] | d[pos + 1] << 8, fy = d[pos + 2] | d[pos + 3] << 8, fw = d[pos + 4] | d[pos + 5] << 8, fh = d[pos + 6] | d[pos + 7] << 8;
        int flags = d[pos + 8];
        pos += 9;
        const uint32_t *ct = g->gct;
        int nct = g->ngct;
        if (flags & 0x80) {
            nct = 2 << (flags & 7);
            if (pos + (size_t)nct * 3 > n) { g->pos = n; return -1; }
            for (int i = 0; i < nct; i++, pos += 3) lct[i] = 0xFF000000u | d[pos] << 16 | d[pos + 1] << 8 | d[pos + 2];
            ct = lct;
        }
        if (!nct || pos >= n) { g->pos = n; return -1; }
        int minbits = d[pos++];
        if (minbits < 2 || minbits > 8) { g->pos = n; return -1; }
        size_t dend = skip_blocks(d, n, pos);
        if (fi) { fi->x = fx; fi->y = fy; fi->w = fw; fi->h = fh; fi->delay_cs = g->gce_delay; fi->disposal = g->gce_disp; }
        int transp = g->gce_transp;
        g->gce_disp = 0; g->gce_delay = 0; g->gce_transp = -1;
        g->pos = dend;
        if (!canvas) return 1;
        struct bits b = { d, dend, pos, 0, 0, 0 };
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
                if (c < 0) return 1;                              /* truncated: keep what we have */
                b.acc |= (uint32_t)c << b.nacc;
                b.nacc += 8;
            }
            int code = (int)(b.acc & ((1u << size) - 1));
            b.acc >>= size; b.nacc -= size;
            if (code == clear) { next = eoi + 1; size = minbits + 1; old = -1; continue; }
            if (code == eoi) return 1;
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
                if (px < W && py < H && idx != transp && idx < nct) canvas[(size_t)py * stride + px] = ct[idx];
                if (++x >= fw) {
                    x = 0;
                    if (inter) {
                        static const int step[4] = { 8, 8, 4, 2 }, start[4] = { 0, 4, 2, 1 };
                        y += step[pass];
                        while (y >= fh && pass < 3) { pass++; y = start[pass]; }
                    } else y++;
                    if (y >= fh) return 1;                        /* frame complete */
                }
            }
        }
    }
    g->pos = n;
    return 0;
}

int b_gif_decode(const uint8_t *d, size_t n, uint32_t *out, int stride)
{
    struct gif g;
    if (gif_open(&g, d, n) != 0) return -1;
    for (int y = 0; y < g.H; y++) memset(out + (size_t)y * stride, 0, (size_t)g.W * 4);
    return gif_next(&g, 0, out, stride) == 1 ? 0 : -1;
}

int b_gif_scan(const uint8_t *d, size_t n, int *nframes, int *plays)
{
    struct gif g;
    int c = 0;
    if (gif_open(&g, d, n) != 0) return -1;
    while (c < 100000 && gif_next(&g, 0, 0, 0) == 1) c++;
    *nframes = c;
    *plays = g.have_loops ? (g.loops ? g.loops + 1 : 0) : 1;
    return c ? 0 : -1;
}

static void clear_rect(uint32_t *c, int W, int H, const struct gframe *f)
{
    int x0 = f->x < 0 ? 0 : f->x, y0 = f->y < 0 ? 0 : f->y;
    int x1 = f->x + f->w > W ? W : f->x + f->w, y1 = f->y + f->h > H ? H : f->y + f->h;
    for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) c[(size_t)y * W + x] = 0;
}

int b_gif_decode_all(const uint8_t *d, size_t n, uint32_t *out, int maxframes, uint16_t *delay_ms)
{
    struct gif g;
    if (maxframes < 1 || gif_open(&g, d, n) != 0) return -1;
    size_t wh = (size_t)g.W * (size_t)g.H;
    uint32_t *saved = out + (size_t)maxframes * wh;
    memset(out, 0, wh * 4);
    int got = 0;
    for (int i = 0; i < maxframes; i++) {
        struct gframe fi;
        uint32_t *cur = out + (size_t)i * wh;
        memcpy(saved, cur, wh * 4);                               /* the canvas this frame starts from, for disposal 3 */
        if (gif_next(&g, &fi, cur, g.W) != 1) break;
        int ms = fi.delay_cs * 10;
        delay_ms[i] = (uint16_t)(ms < 20 ? 20 : ms > 65000 ? 65000 : ms);
        got = i + 1;
        if (i + 1 < maxframes) {                                  /* the next frame starts from this one after its disposal */
            uint32_t *nx = cur + wh;
            memcpy(nx, cur, wh * 4);
            if (fi.disposal == 2) clear_rect(nx, g.W, g.H, &fi);
            else if (fi.disposal == 3) memcpy(nx, saved, wh * 4);
        }
    }
    return got ? got : -1;
}
