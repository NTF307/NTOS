/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "webp.h"
#include <string.h>

#define WEBP_ARENA_LIMIT (24u << 20)    /* what a file may make the decoder allocate besides the output */
#define MAX_GROUPS 1024                 /* Huffman code groups in use */

/* ---- the container ------------------------------------------------------------------------------------------------- */
struct wp { const uint8_t *vp8l, *vp8, *alph; size_t vp8l_n, vp8_n, alph_n; int w, h, canvas_w, canvas_h; };

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int b_is_webp(const uint8_t *d, size_t n) { return n >= 16 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4); }

static int parse(const uint8_t *d, size_t n, struct wp *o)
{
    memset(o, 0, sizeof *o);
    if (!b_is_webp(d, n)) return B_WEBP_BAD;
    size_t riff = rd32(d + 4);
    size_t end = riff + 8 < n ? riff + 8 : n;                      /* a file longer than its RIFF size: the extra is ignored; shorter: use what is there */
    size_t pos = 12;
    int animated = 0, have_x = 0;
    while (pos + 8 <= end) {
        const uint8_t *c = d + pos;
        size_t sz = rd32(c + 4), avail = end - pos - 8;
        if (sz > avail) sz = avail;                                  /* a cut chunk: decode what is there (the decoders notice) */
        const uint8_t *p = c + 8;
        if (!memcmp(c, "VP8X", 4)) {
            if (sz < 10) return B_WEBP_BAD;
            have_x = 1;
            if (p[0] & 0x02) animated = 1;
            o->canvas_w = (int)(p[4] | p[5] << 8 | p[6] << 16) + 1;
            o->canvas_h = (int)(p[7] | p[8] << 8 | p[9] << 16) + 1;
        } else if (!memcmp(c, "ANIM", 4) || !memcmp(c, "ANMF", 4)) animated = 1;
        else if (!memcmp(c, "ALPH", 4) && !o->alph) { o->alph = p; o->alph_n = sz; }
        else if (!memcmp(c, "VP8L", 4) && !o->vp8l && !o->vp8) { o->vp8l = p; o->vp8l_n = sz; }
        else if (!memcmp(c, "VP8 ", 4) && !o->vp8l && !o->vp8) { o->vp8 = p; o->vp8_n = sz; }
        pos += 8 + sz + (sz & 1);
    }
    if (animated) return B_WEBP_UNSUPPORTED;
    if (o->vp8l) {
        if (o->vp8l_n < 5 || o->vp8l[0] != 0x2F) return B_WEBP_BAD;
        uint32_t v = rd32(o->vp8l + 1);
        o->w = (int)(v & 0x3FFF) + 1; o->h = (int)((v >> 14) & 0x3FFF) + 1;
        if ((v >> 29) != 0) return B_WEBP_UNSUPPORTED;               /* version */
    } else if (o->vp8) {
        if (o->vp8_n < 10 || o->vp8[3] != 0x9D || o->vp8[4] != 0x01 || o->vp8[5] != 0x2A || (o->vp8[0] & 1)) return B_WEBP_BAD;      /* key frame start code */
        o->w = (o->vp8[6] | o->vp8[7] << 8) & 0x3FFF; o->h = (o->vp8[8] | o->vp8[9] << 8) & 0x3FFF;
        if (o->w < 1 || o->h < 1) return B_WEBP_BAD;
    } else return B_WEBP_BAD;
    if (have_x && (o->canvas_w != o->w || o->canvas_h != o->h)) return B_WEBP_BAD;
    return 0;
}

int b_webp_info(const uint8_t *d, size_t n, int *w, int *h)
{
    struct wp p;
    int r = parse(d, n, &p);
    if (r) return r;
    *w = p.w; *h = p.h;
    return 0;
}

/* ---- bit reader (least significant bit first) ------------------------------------------------------------------------ */
struct br { const uint8_t *d; size_t n, pos; uint64_t acc; int nb, eos; };

static void br_init(struct br *b, const uint8_t *d, size_t n) { b->d = d; b->n = n; b->pos = 0; b->acc = 0; b->nb = 0; b->eos = 0; }
static void br_fill(struct br *b) { while (b->nb <= 56 && b->pos < b->n) { b->acc |= (uint64_t)b->d[b->pos++] << b->nb; b->nb += 8; } }
static void br_drop(struct br *b, int k) { b->acc >>= k; b->nb -= k; if (b->nb < 0) { b->nb = 0; b->eos = 1; } }
static uint32_t br_bits(struct br *b, int k)                                    /* k <= 32 */
{
    if (b->nb < k) br_fill(b);
    uint32_t v = k ? (uint32_t)(b->acc & (((uint64_t)1 << k) - 1)) : 0;
    br_drop(b, k);
    return v;
}

/* ---- the arena the decoder allocates from -------------------------------------------------------------------------------- */
struct wd { struct b_arena ar; struct br br; int dry; uint8_t scratch[8192]; };       /* dry: a code that is parsed and checked but not kept */
static void *wd_alloc(struct wd *w, size_t n) { return b_alloc(&w->ar, n ? n : 1); }

/* ---- prefix (Huffman) codes ------------------------------------------------------------------------------------------- */
struct huff { uint16_t count[16]; uint16_t fast[256]; int nsym, single; uint16_t sym[1]; };         /* sym[]: symbols sorted by code length, then value */

/* lengths[0..n) -> a decoding table; NULL on failure (not a complete code). A code with one used symbol decodes it from zero bits. */
static struct huff *huff_build(struct wd *w, const uint8_t *len, int n, struct huff *h)
{
    int cnt[16] = { 0 }, used = 0, last = 0;
    for (int i = 0; i < n; i++) if (len[i]) { cnt[len[i]]++; used++; last = i; }
    if (!used) return 0;
    if (!h) h = w->dry ? (struct huff *)w->scratch : wd_alloc(w, sizeof *h + (size_t)used * 2);
    if (!h) return 0;
    memset(h, 0, sizeof *h + (size_t)used * 2);
    h->nsym = used;
    if (used == 1) { h->single = 1; h->sym[0] = (uint16_t)last; return h; }
    int left = 1;
    for (int l = 1; l < 16; l++) { left <<= 1; left -= cnt[l]; if (left < 0) return 0; }
    if (left) return 0;                                                          /* over- or under-subscribed */
    int offs[16], o = 0;
    for (int l = 1; l < 16; l++) { offs[l] = o; o += cnt[l]; h->count[l] = (uint16_t)cnt[l]; }
    for (int i = 0; i < n; i++) if (len[i]) h->sym[offs[len[i]]++] = (uint16_t)i;
    /* the fast table: codes of up to 8 bits, indexed by the next 8 bits of the stream (the first bit of a code is its most significant) */
    int code = 0, idx = 0;
    for (int l = 1; l < 16; l++) {
        for (int k = 0; k < cnt[l]; k++, idx++, code++) {
            if (l > 8) continue;
            int rev = 0;
            for (int b = 0; b < l; b++) rev |= ((code >> b) & 1) << (l - 1 - b);
            for (int j = rev; j < 256; j += 1 << l) h->fast[j] = (uint16_t)(h->sym[idx] | (l << 12));
        }
        code <<= 1;
    }
    return h;
}

static int huff_read(struct br *b, const struct huff *h)
{
    if (h->single) return h->sym[0];
    if (b->nb < 15) br_fill(b);
    uint16_t e = h->fast[b->acc & 255];
    if (e) { br_drop(b, e >> 12); return e & 0xFFF; }
    int code = 0, first = 0, index = 0;
    uint64_t a = b->acc;
    for (int l = 1; l < 16; l++) {
        code |= (int)(a & 1); a >>= 1;
        int c = h->count[l];
        if (code - c < first) { br_drop(b, l); return h->sym[index + (code - first)]; }
        index += c; first += c; first <<= 1; code <<= 1;
    }
    b->eos = 1;
    return 0;
}

static const uint8_t kCLOrder[19] = { 17, 18, 0, 1, 2, 3, 4, 5, 16, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };

/* reads one prefix code over an alphabet of n symbols; NULL on failure */
static struct huff *read_code(struct wd *w, int n)
{
    struct br *b = &w->br;
    uint8_t len[2328];
    memset(len, 0, (size_t)n);
    if (br_bits(b, 1)) {                                                         /* a simple code: one or two symbols */
        int two = (int)br_bits(b, 1);
        int s0 = (int)br_bits(b, br_bits(b, 1) ? 8 : 1);
        if (s0 >= n) return 0;
        len[s0] = 1;
        if (two) { int s1 = (int)br_bits(b, 8); if (s1 >= n) return 0; len[s1] = 1; }
        if (b->eos) return 0;
        return huff_build(w, len, n, 0);
    }
    uint8_t cl[19] = { 0 };
    int ncl = 4 + (int)br_bits(b, 4);
    if (ncl > 19) return 0;
    for (int i = 0; i < ncl; i++) cl[kCLOrder[i]] = (uint8_t)br_bits(b, 3);
    if (b->eos) return 0;
    union { struct huff h; uint8_t raw[sizeof(struct huff) + 40]; } chb;
    struct huff *ch = huff_build(w, cl, 19, &chb.h);
    if (!ch) return 0;
    int max_symbol = n;
    if (br_bits(b, 1)) {
        int nb = 2 + 2 * (int)br_bits(b, 3);
        max_symbol = 2 + (int)br_bits(b, nb);
        if (max_symbol > n) return 0;
    }
    int sym = 0, prev = 8;
    while (sym < n && max_symbol-- > 0) {
        int c = huff_read(b, ch);
        if (b->eos) return 0;
        if (c < 16) { len[sym++] = (uint8_t)c; if (c) prev = c; continue; }
        int rep, val = 0;
        if (c == 16) { rep = 3 + (int)br_bits(b, 2); val = prev; }
        else if (c == 17) rep = 3 + (int)br_bits(b, 3);
        else rep = 11 + (int)br_bits(b, 7);
        if (sym + rep > n) return 0;
        while (rep--) len[sym++] = (uint8_t)val;
    }
    if (b->eos) return 0;
    return huff_build(w, len, n, 0);
}

/* ---- the entropy-coded image ---------------------------------------------------------------------------------------- */
struct group { const struct huff *h[5]; };      /* green+length+cache, red, blue, alpha, distance */

static const int8_t kDist[120][2] = {
    { 0, 1 }, { 1, 0 }, { 1, 1 }, { -1, 1 }, { 0, 2 }, { 2, 0 }, { 1, 2 }, { -1, 2 }, { 2, 1 }, { -2, 1 }, { 2, 2 }, { -2, 2 }, { 0, 3 }, { 3, 0 }, { 1, 3 },
    { -1, 3 }, { 3, 1 }, { -3, 1 }, { 2, 3 }, { -2, 3 }, { 3, 2 }, { -3, 2 }, { 0, 4 }, { 4, 0 }, { 1, 4 }, { -1, 4 }, { 4, 1 }, { -4, 1 }, { 3, 3 }, { -3, 3 },
    { 2, 4 }, { -2, 4 }, { 4, 2 }, { -4, 2 }, { 0, 5 }, { 3, 4 }, { -3, 4 }, { 4, 3 }, { -4, 3 }, { 5, 0 }, { 1, 5 }, { -1, 5 }, { 5, 1 }, { -5, 1 }, { 2, 5 },
    { -2, 5 }, { 5, 2 }, { -5, 2 }, { 4, 4 }, { -4, 4 }, { 3, 5 }, { -3, 5 }, { 5, 3 }, { -5, 3 }, { 0, 6 }, { 6, 0 }, { 1, 6 }, { -1, 6 }, { 6, 1 }, { -6, 1 },
    { 2, 6 }, { -2, 6 }, { 6, 2 }, { -6, 2 }, { 4, 5 }, { -4, 5 }, { 5, 4 }, { -5, 4 }, { 3, 6 }, { -3, 6 }, { 6, 3 }, { -6, 3 }, { 0, 7 }, { 7, 0 }, { 1, 7 },
    { -1, 7 }, { 5, 5 }, { -5, 5 }, { 7, 1 }, { -7, 1 }, { 4, 6 }, { -4, 6 }, { 6, 4 }, { -6, 4 }, { 2, 7 }, { -2, 7 }, { 7, 2 }, { -7, 2 }, { 3, 7 }, { -3, 7 },
    { 7, 3 }, { -7, 3 }, { 5, 6 }, { -5, 6 }, { 6, 5 }, { -6, 5 }, { 8, 0 }, { 4, 7 }, { -4, 7 }, { 7, 4 }, { -7, 4 }, { 8, 1 }, { 8, 2 }, { 6, 6 }, { -6, 6 },
    { 8, 3 }, { 5, 7 }, { -5, 7 }, { 7, 5 }, { -7, 5 }, { 8, 4 }, { 6, 7 }, { -6, 7 }, { 7, 6 }, { -7, 6 }, { 8, 5 }, { 7, 7 }, { -7, 7 }, { 8, 6 }, { 8, 7 }
};

static int copy_value(struct br *b, int sym)                                   /* a length or distance from its prefix symbol */
{
    if (sym < 4) return sym + 1;
    int extra = (sym - 2) >> 1, off = (2 + (sym & 1)) << extra;
    return off + (int)br_bits(b, extra) + 1;
}

static int sub_size(int size, int bits) { return (size + (1 << bits) - 1) >> bits; }

/* Decodes xs x ys pixels into dst. main = the picture itself (it may have several code groups chosen by an entropy image); else a transform's data. */
static int decode_image(struct wd *w, int xs, int ys, int main, uint32_t *dst)
{
    struct br *b = &w->br;
    int cache_bits = 0;
    uint32_t *cache = 0;
    if (br_bits(b, 1)) {
        cache_bits = (int)br_bits(b, 4);
        if (cache_bits < 1 || cache_bits > 11) return -1;
    }
    int meta_bits = 0, mw = 0, ngroups = 1;
    uint32_t *meta = 0;
    uint8_t *used = 0;
    if (main && br_bits(b, 1)) {
        meta_bits = 2 + (int)br_bits(b, 3);
        mw = sub_size(xs, meta_bits);
        int mh = sub_size(ys, meta_bits);
        meta = wd_alloc(w, (size_t)mw * (size_t)mh * 4);
        if (!meta || decode_image(w, mw, mh, 0, meta)) return -1;
        ngroups = 0;
        for (size_t i = 0; i < (size_t)mw * (size_t)mh; i++) { meta[i] = (meta[i] >> 8) & 0xFFFF; if ((int)meta[i] + 1 > ngroups) ngroups = (int)meta[i] + 1; }
        used = wd_alloc(w, (size_t)ngroups);
        if (!used) return -1;
        int nused = 0;
        for (size_t i = 0; i < (size_t)mw * (size_t)mh; i++) if (!used[meta[i]]) { used[meta[i]] = 1; nused++; }
        if (nused > MAX_GROUPS) return -1;
    }
    if (b->eos) return -1;
    struct group *groups = wd_alloc(w, (size_t)ngroups * sizeof *groups);
    if (!groups) return -1;
    int alpha_sizes[5] = { 256 + 24 + (cache_bits ? 1 << cache_bits : 0), 256, 256, 256, 40 };
    for (int g = 0; g < ngroups; g++) {
        for (int k = 0; k < 5; k++) {
            w->dry = used && !used[g];                                          /* not referenced: still parsed (the stream must stay in step) and checked */
            const struct huff *h = read_code(w, alpha_sizes[k]);
            w->dry = 0;
            if (!h) return -1;
            groups[g].h[k] = h;
        }
    }
    if (cache_bits) { cache = wd_alloc(w, (size_t)4 << cache_bits); if (!cache) return -1; }
    size_t total = (size_t)xs * (size_t)ys, pos = 0;
    int x = 0, y = 0, mask = meta_bits ? (1 << meta_bits) - 1 : 0;
    const struct group *g = &groups[0];
    while (pos < total) {
        if (meta && (x & mask) == 0) g = &groups[meta[(size_t)(y >> meta_bits) * (size_t)mw + (size_t)(x >> meta_bits)]];
        int s = huff_read(b, g->h[0]);
        if (b->eos) return -1;
        if (s < 256) {
            uint32_t r = (uint32_t)huff_read(b, g->h[1]), bl = (uint32_t)huff_read(b, g->h[2]), a = (uint32_t)huff_read(b, g->h[3]);
            uint32_t px = a << 24 | r << 16 | (uint32_t)s << 8 | bl;
            dst[pos++] = px;
            if (cache) cache[(0x1E35A7BDu * px) >> (32 - cache_bits)] = px;
            if (++x == xs) { x = 0; y++; }
        } else if (s < 280) {
            int len = copy_value(b, s - 256);
            int ds = huff_read(b, g->h[4]);
            int dc = copy_value(b, ds);
            int64_t dist;
            if (dc > 120) dist = dc - 120;
            else { dist = kDist[dc - 1][0] + (int64_t)kDist[dc - 1][1] * xs; if (dist < 1) dist = 1; }
            if (b->eos || dist > (int64_t)pos || (size_t)len > total - pos) return -1;
            for (int i = 0; i < len; i++) {
                uint32_t px = dst[pos - (size_t)dist];
                dst[pos++] = px;
                if (cache) cache[(0x1E35A7BDu * px) >> (32 - cache_bits)] = px;
            }
            x += len; while (x >= xs) { x -= xs; y++; }
            if (meta) g = &groups[meta[(size_t)(y >> meta_bits) * (size_t)mw + (size_t)(x >> meta_bits)]];
        } else {
            int idx = s - 280;
            if (!cache || idx >= (1 << cache_bits)) return -1;
            uint32_t px = cache[idx];
            dst[pos++] = px;
            if (++x == xs) { x = 0; y++; }
        }
    }
    return b->eos ? -1 : 0;
}

/* ---- the inverse transforms ----------------------------------------------------------------------------------------- */
enum { T_PRED = 0, T_CROSS = 1, T_GREEN = 2, T_INDEX = 3 };
struct xf { int type, bits, xsize; uint32_t *data; int ncolors; };

static uint32_t add_px(uint32_t a, uint32_t b)
{
    return (((a & 0xFF00FF00u) + (b & 0xFF00FF00u)) & 0xFF00FF00u) | (((a & 0x00FF00FFu) + (b & 0x00FF00FFu)) & 0x00FF00FFu);
}
static uint32_t avg2(uint32_t a, uint32_t b)
{
    return (((a ^ b) & 0xFEFEFEFEu) >> 1) + (a & b);
}
static int iabs(int v) { return v < 0 ? -v : v; }
static int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
static uint32_t select_px(uint32_t L, uint32_t T, uint32_t TL)
{
    int pl = 0, pt = 0;
    for (int s = 0; s < 32; s += 8) {
        int l = (int)((L >> s) & 255), t = (int)((T >> s) & 255), tl = (int)((TL >> s) & 255);
        pl += iabs(t - tl); pt += iabs(l - tl);
    }
    return pl < pt ? L : T;
}
static uint32_t clamp_full(uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t r = 0;
    for (int s = 0; s < 32; s += 8) r |= (uint32_t)clamp8((int)((a >> s) & 255) + (int)((b >> s) & 255) - (int)((c >> s) & 255)) << s;
    return r;
}
static uint32_t clamp_half(uint32_t a, uint32_t b)
{
    uint32_t r = 0;
    for (int s = 0; s < 32; s += 8) { int av = (int)((a >> s) & 255); r |= (uint32_t)clamp8(av + (av - (int)((b >> s) & 255)) / 2) << s; }
    return r;
}

static uint32_t predict(int mode, const uint32_t *p, int xs)             /* p: the pixel being decoded; neighbours L = p[-1], T = p[-xs], TL = p[-xs-1], TR = p[-xs+1] */
{
    uint32_t L = p[-1], T = p[-xs], TL = p[-xs - 1], TR = p[-xs + 1];
    switch (mode) {
    case 1: return L;
    case 2: return T;
    case 3: return TR;
    case 4: return TL;
    case 5: return avg2(avg2(L, TR), T);
    case 6: return avg2(L, TL);
    case 7: return avg2(L, T);
    case 8: return avg2(TL, T);
    case 9: return avg2(T, TR);
    case 10: return avg2(avg2(L, TL), avg2(T, TR));
    case 11: return select_px(L, T, TL);
    case 12: return clamp_full(L, T, TL);
    case 13: return clamp_half(avg2(L, T), TL);
    }
    return 0xFF000000u;
}

static int cdelta(int t, int c) { return ((int)(int8_t)t * (int)(int8_t)c) >> 5; }

static void undo_transform(const struct xf *t, uint32_t *px, int ys)         /* in place on the image of width t->xsize (the width before the transform was applied) */
{
    int xs = t->xsize;
    switch (t->type) {
    case T_PRED: {
        int bw = sub_size(xs, t->bits);
        px[0] = add_px(px[0], 0xFF000000u);
        for (int x = 1; x < xs; x++) px[x] = add_px(px[x], px[x - 1]);
        for (int y = 1; y < ys; y++) {
            uint32_t *row = px + (size_t)y * (size_t)xs;
            row[0] = add_px(row[0], row[-xs]);
            for (int x = 1; x < xs; x++) {
                int mode = (int)((t->data[(size_t)(y >> t->bits) * (size_t)bw + (size_t)(x >> t->bits)] >> 8) & 15);
                row[x] = add_px(row[x], predict(mode, row + x, xs));
            }
        }
        break;
    }
    case T_CROSS: {
        int bw = sub_size(xs, t->bits);
        for (int y = 0; y < ys; y++) {
            uint32_t *row = px + (size_t)y * (size_t)xs;
            for (int x = 0; x < xs; x++) {
                uint32_t m = t->data[(size_t)(y >> t->bits) * (size_t)bw + (size_t)(x >> t->bits)], v = row[x];
                int g2r = (int)(m & 255), g2b = (int)((m >> 8) & 255), r2b = (int)((m >> 16) & 255);
                int green = (int)((v >> 8) & 255), red = (int)((v >> 16) & 255), blue = (int)(v & 255);
                red = (red + cdelta(g2r, green)) & 255;
                blue = (blue + cdelta(g2b, green)) & 255;
                blue = (blue + cdelta(r2b, red)) & 255;
                row[x] = (v & 0xFF00FF00u) | (uint32_t)red << 16 | (uint32_t)blue;
            }
        }
        break;
    }
    case T_GREEN:
        for (size_t i = 0; i < (size_t)xs * (size_t)ys; i++) {
            uint32_t v = px[i], g = (v >> 8) & 255;
            px[i] = (v & 0xFF00FF00u) | ((((v >> 16) & 255) + g) & 255) << 16 | ((v + g) & 255);
        }
        break;
    }
}

/* ---- VP8L ------------------------------------------------------------------------------------------------------------ */
/* Decodes a VP8L bitstream (the chunk payload) into out. */
static int vp8l_decode(const struct b_mem *mem, const uint8_t *d, size_t n, uint32_t *out, int stride, int *wo, int *ho)
{
    struct wd w;
    uint32_t hdr;
    int rc = B_WEBP_BAD;
    w.dry = 0;
    b_arena_init(&w.ar, mem, WEBP_ARENA_LIMIT);
    if (n < 5 || d[0] != 0x2F) goto done;
    hdr = rd32(d + 1);
    int W = (int)(hdr & 0x3FFF) + 1, H = (int)((hdr >> 14) & 0x3FFF) + 1;
    if (stride < W) goto done;
    br_init(&w.br, d + 5, n - 5);
    struct xf xf[4];
    int nx = 0, xs = W, seen = 0;
    while (br_bits(&w.br, 1)) {
        if (nx >= 4 || w.br.eos) goto done;
        int type = (int)br_bits(&w.br, 2);
        if (seen & (1 << type)) goto done;
        seen |= 1 << type;
        struct xf *t = &xf[nx];
        memset(t, 0, sizeof *t);
        t->type = type; t->xsize = xs;
        if (type == T_PRED || type == T_CROSS) {
            t->bits = 2 + (int)br_bits(&w.br, 3);
            size_t cnt = (size_t)sub_size(xs, t->bits) * (size_t)sub_size(H, t->bits);
            t->data = wd_alloc(&w, cnt * 4);
            if (!t->data || decode_image(&w, sub_size(xs, t->bits), sub_size(H, t->bits), 0, t->data)) goto done;
        } else if (type == T_INDEX) {
            t->ncolors = 1 + (int)br_bits(&w.br, 8);
            t->bits = t->ncolors > 16 ? 0 : t->ncolors > 4 ? 1 : t->ncolors > 2 ? 2 : 3;
            t->data = wd_alloc(&w, 256 * 4);
            if (!t->data || decode_image(&w, t->ncolors, 1, 0, t->data)) goto done;
            for (int i = 1; i < t->ncolors; i++) t->data[i] = add_px(t->data[i], t->data[i - 1]);        /* stored as differences */
            xs = sub_size(xs, t->bits);
        }
        nx++;
    }
    if (w.br.eos) goto done;
    {
        /* the picture: into out itself when it has no gaps (the colour indexing expansion then runs in place, from the end) */
        uint32_t *pix = out;
        if (stride != W) { pix = wd_alloc(&w, (size_t)W * (size_t)H * 4); if (!pix) goto done; }
        if (decode_image(&w, xs, H, 1, pix)) goto done;
        for (int i = nx - 1; i >= 0; i--) {
            const struct xf *t = &xf[i];
            if (t->type != T_INDEX) { undo_transform(t, pix, H); continue; }
            int bits = t->bits, pw = xs;                                     /* packed width -> full width */
            int bpp = 8 >> bits, pmask = (1 << bpp) - 1;
            for (int y = H - 1; y >= 0; y--) {
                const uint32_t *src = pix + (size_t)y * (size_t)pw;
                uint32_t *dst = pix + (size_t)y * (size_t)t->xsize;
                for (int x = t->xsize - 1; x >= 0; x--) {
                    uint32_t g = (src[x >> bits] >> 8) & 255;
                    int idx = bits ? (int)((g >> ((x & ((1 << bits) - 1)) * bpp)) & (uint32_t)pmask) : (int)g;
                    dst[x] = idx < t->ncolors ? t->data[idx] : 0;
                }
            }
            xs = t->xsize;
        }
        if (pix != out) for (int y = 0; y < H; y++) memcpy(out + (size_t)y * (size_t)stride, pix + (size_t)y * (size_t)W, (size_t)W * 4);
    }
    *wo = W; *ho = H;
    rc = 0;
done:
    b_arena_free(&w.ar);
    return rc;
}

int b_webp_decode(const struct b_mem *mem, const uint8_t *d, size_t n, uint32_t *out, int stride)
{
    struct wp p;
    int r = parse(d, n, &p), w = 0, h = 0;
    if (r) return r;
    if (p.vp8l) return vp8l_decode(mem, p.vp8l, p.vp8l_n, out, stride, &w, &h);
    return B_WEBP_UNSUPPORTED;                                                       /* lossy: not yet */
}
