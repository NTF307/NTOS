/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "image.h"

#define WEBP_WORK_MAX (24u << 20)       /* the most work memory a file can make us ask for, besides the output */
#define B_WEBP_BAD (-NTOS_EINVAL)       /* corrupt or truncated */
#define B_WEBP_UNSUPPORTED (-NTOS_ENOSYS)   /* animated, or a feature we do not decode */
#define MAX_GROUPS 1024                 /* Huffman code groups in use */

/* ---- the container ------------------------------------------------------------------------------------------------- */
struct wp { const uint8_t *vp8l, *vp8, *alph; size_t vp8l_n, vp8_n, alph_n; int w, h, canvas_w, canvas_h; };

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static int is_webp(const uint8_t *d, size_t n) { return n >= 16 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4); }

static int parse(const uint8_t *d, size_t n, struct wp *o)
{
    memset(o, 0, sizeof *o);
    if (!is_webp(d, n)) return B_WEBP_BAD;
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
struct wa { uint8_t *base; size_t cap, used; int oom; };                     /* a bump allocator over the caller's work buffer */
struct wd { struct wa ar; struct br br; int dry; uint8_t scratch[8192]; };       /* dry: a code that is parsed and checked but not kept */
static void *wd_alloc(struct wd *w, size_t n)                                   /* zeroed, 8-byte aligned; NULL when the buffer is full */
{
    struct wa *a = &w->ar;
    n = ((n ? n : 1) + 7) & ~(size_t)7;
    if (n < 8 || n > a->cap - a->used) { a->oom = 1; return 0; }
    void *p = a->base + a->used;
    a->used += n;
    memset(p, 0, n);
    return p;
}
static void wa_init(struct wa *a, void *work, size_t ws)
{
    size_t adj = (8 - ((uintptr_t)work & 7)) & 7;
    a->base = (uint8_t *)work + adj; a->cap = ws > adj ? ws - adj : 0; a->used = 0; a->oom = 0;
}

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
/* The picture part of a VP8L stream (after the 5-byte header, or for the alpha of a lossy file straight from the start): transforms, then the pixels, then the
 * transforms undone. w->br is positioned at the first transform bit. */
static int vp8l_stream(struct wd *w, int W, int H, uint32_t *out, int stride)
{
    struct xf xf[4];
    int nx = 0, xs = W, seen = 0;
    if (stride < W) return -1;
    while (br_bits(&w->br, 1)) {
        if (nx >= 4 || w->br.eos) return -1;
        int type = (int)br_bits(&w->br, 2);
        if (seen & (1 << type)) return -1;
        seen |= 1 << type;
        struct xf *t = &xf[nx];
        memset(t, 0, sizeof *t);
        t->type = type; t->xsize = xs;
        if (type == T_PRED || type == T_CROSS) {
            t->bits = 2 + (int)br_bits(&w->br, 3);
            size_t cnt = (size_t)sub_size(xs, t->bits) * (size_t)sub_size(H, t->bits);
            t->data = wd_alloc(w, cnt * 4);
            if (!t->data || decode_image(w, sub_size(xs, t->bits), sub_size(H, t->bits), 0, t->data)) return -1;
        } else if (type == T_INDEX) {
            t->ncolors = 1 + (int)br_bits(&w->br, 8);
            t->bits = t->ncolors > 16 ? 0 : t->ncolors > 4 ? 1 : t->ncolors > 2 ? 2 : 3;
            t->data = wd_alloc(w, 256 * 4);
            if (!t->data || decode_image(w, t->ncolors, 1, 0, t->data)) return -1;
            for (int i = 1; i < t->ncolors; i++) t->data[i] = add_px(t->data[i], t->data[i - 1]);        /* stored as differences */
            xs = sub_size(xs, t->bits);
        }
        nx++;
    }
    if (w->br.eos) return -1;
    /* the picture: into out itself when it has no gaps (the colour indexing expansion then runs in place, from the end) */
    uint32_t *pix = out;
    if (stride != W) { pix = wd_alloc(w, (size_t)W * (size_t)H * 4); if (!pix) return -1; }
    if (decode_image(w, xs, H, 1, pix)) return -1;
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
    return 0;
}

/* Decodes a VP8L bitstream (the chunk payload) into out. */
static int vp8l_decode(void *work, size_t ws, const uint8_t *d, size_t n, uint32_t *out, int stride)
{
    struct wd w;
    int rc = B_WEBP_BAD;
    w.dry = 0;
    wa_init(&w.ar, work, ws);
    if (n >= 5 && d[0] == 0x2F) {
        uint32_t hdr = rd32(d + 1);
        br_init(&w.br, d + 5, n - 5);
        if (vp8l_stream(&w, (int)(hdr & 0x3FFF) + 1, (int)((hdr >> 14) & 0x3FFF) + 1, out, stride) == 0) rc = 0;
    }
    if (rc && w.ar.oom) rc = -NTOS_ENOMEM;
    return rc;
}

/* The alpha plane of a lossy file (ALPH chunk): w*h bytes, from the arena of vp8. */
static uint8_t *alpha_plane(struct wd *vw, const uint8_t *a, size_t an, int W, int H, uint32_t *scratch, int stride)
{
    if (an < 1) return 0;
    int comp = a[0] & 3, filt = (a[0] >> 2) & 3;
    uint8_t *pl = wd_alloc(vw, (size_t)W * (size_t)H);
    if (!pl) return 0;
    if (comp == 0) {
        if (an - 1 < (size_t)W * (size_t)H) return 0;
        memcpy(pl, a + 1, (size_t)W * (size_t)H);
    } else if (comp == 1) {
        struct wd w;
        w.dry = 0;
        w.ar = vw->ar;                                                   /* what the alpha stream takes is free again afterwards: vw->ar is not advanced */
        br_init(&w.br, a + 1, an - 1);
        int r = vp8l_stream(&w, W, H, scratch, stride);
        if (r) { vw->ar.oom |= w.ar.oom; return 0; }
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) pl[(size_t)y * (size_t)W + (size_t)x] = (uint8_t)(scratch[(size_t)y * (size_t)stride + (size_t)x] >> 8);
    } else return 0;
    for (int y = 0; y < H; y++) {                                        /* undo the prediction filter */
        uint8_t *row = pl + (size_t)y * (size_t)W;
        const uint8_t *prev = y ? row - W : 0;
        if (filt == 0) continue;
        if (!prev || filt == 1) {
            int pred = prev ? prev[0] : 0;
            for (int x = 0; x < W; x++) { row[x] = (uint8_t)(row[x] + pred); pred = row[x]; }
        } else if (filt == 2) {
            for (int x = 0; x < W; x++) row[x] = (uint8_t)(row[x] + prev[x]);
        } else {
            int top_left = prev[0], left = prev[0];
            for (int x = 0; x < W; x++) {
                int top = prev[x];
                left = (uint8_t)(row[x] + clamp8(left + top - top_left));
                top_left = top;
                row[x] = (uint8_t)left;
            }
        }
    }
    return pl;
}

/* ---- VP8 (lossy key frames), RFC 6386 ---------------------------------------------------------------------------------------- */
/* The three probability tables below are data tables of the VP8 specification (RFC 6386: default coefficient probabilities, coefficient probability
 * update probabilities, key frame sub-block mode probabilities [above][left][9], in libwebp's mode order). */
static const uint8_t kCoeffDefault[1056] = {
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    253, 136, 254, 255, 228, 219, 128, 128, 128, 128, 128,
    189, 129, 242, 255, 227, 213, 255, 219, 128, 128, 128,
    106, 126, 227, 252, 214, 209, 255, 255, 128, 128, 128,
    1, 98, 248, 255, 236, 226, 255, 255, 128, 128, 128,
    181, 133, 238, 254, 221, 234, 255, 154, 128, 128, 128,
    78, 134, 202, 247, 198, 180, 255, 219, 128, 128, 128,
    1, 185, 249, 255, 243, 255, 128, 128, 128, 128, 128,
    184, 150, 247, 255, 236, 224, 128, 128, 128, 128, 128,
    77, 110, 216, 255, 236, 230, 128, 128, 128, 128, 128,
    1, 101, 251, 255, 241, 255, 128, 128, 128, 128, 128,
    170, 139, 241, 252, 236, 209, 255, 255, 128, 128, 128,
    37, 116, 196, 243, 228, 255, 255, 255, 128, 128, 128,
    1, 204, 254, 255, 245, 255, 128, 128, 128, 128, 128,
    207, 160, 250, 255, 238, 128, 128, 128, 128, 128, 128,
    102, 103, 231, 255, 211, 171, 128, 128, 128, 128, 128,
    1, 152, 252, 255, 240, 255, 128, 128, 128, 128, 128,
    177, 135, 243, 255, 234, 225, 128, 128, 128, 128, 128,
    80, 129, 211, 255, 194, 224, 128, 128, 128, 128, 128,
    1, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128,
    246, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128,
    255, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    198, 35, 237, 223, 193, 187, 162, 160, 145, 155, 62,
    131, 45, 198, 221, 172, 176, 220, 157, 252, 221, 1,
    68, 47, 146, 208, 149, 167, 221, 162, 255, 223, 128,
    1, 149, 241, 255, 221, 224, 255, 255, 128, 128, 128,
    184, 141, 234, 253, 222, 220, 255, 199, 128, 128, 128,
    81, 99, 181, 242, 176, 190, 249, 202, 255, 255, 128,
    1, 129, 232, 253, 214, 197, 242, 196, 255, 255, 128,
    99, 121, 210, 250, 201, 198, 255, 202, 128, 128, 128,
    23, 91, 163, 242, 170, 187, 247, 210, 255, 255, 128,
    1, 200, 246, 255, 234, 255, 128, 128, 128, 128, 128,
    109, 178, 241, 255, 231, 245, 255, 255, 128, 128, 128,
    44, 130, 201, 253, 205, 192, 255, 255, 128, 128, 128,
    1, 132, 239, 251, 219, 209, 255, 165, 128, 128, 128,
    94, 136, 225, 251, 218, 190, 255, 255, 128, 128, 128,
    22, 100, 174, 245, 186, 161, 255, 199, 128, 128, 128,
    1, 182, 249, 255, 232, 235, 128, 128, 128, 128, 128,
    124, 143, 241, 255, 227, 234, 128, 128, 128, 128, 128,
    35, 77, 181, 251, 193, 211, 255, 205, 128, 128, 128,
    1, 157, 247, 255, 236, 231, 255, 255, 128, 128, 128,
    121, 141, 235, 255, 225, 227, 255, 255, 128, 128, 128,
    45, 99, 188, 251, 195, 217, 255, 224, 128, 128, 128,
    1, 1, 251, 255, 213, 255, 128, 128, 128, 128, 128,
    203, 1, 248, 255, 255, 128, 128, 128, 128, 128, 128,
    137, 1, 177, 255, 224, 255, 128, 128, 128, 128, 128,
    253, 9, 248, 251, 207, 208, 255, 192, 128, 128, 128,
    175, 13, 224, 243, 193, 185, 249, 198, 255, 255, 128,
    73, 17, 171, 221, 161, 179, 236, 167, 255, 234, 128,
    1, 95, 247, 253, 212, 183, 255, 255, 128, 128, 128,
    239, 90, 244, 250, 211, 209, 255, 255, 128, 128, 128,
    155, 77, 195, 248, 188, 195, 255, 255, 128, 128, 128,
    1, 24, 239, 251, 218, 219, 255, 205, 128, 128, 128,
    201, 51, 219, 255, 196, 186, 128, 128, 128, 128, 128,
    69, 46, 190, 239, 201, 218, 255, 228, 128, 128, 128,
    1, 191, 251, 255, 255, 128, 128, 128, 128, 128, 128,
    223, 165, 249, 255, 213, 255, 128, 128, 128, 128, 128,
    141, 124, 248, 255, 255, 128, 128, 128, 128, 128, 128,
    1, 16, 248, 255, 255, 128, 128, 128, 128, 128, 128,
    190, 36, 230, 255, 236, 255, 128, 128, 128, 128, 128,
    149, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128,
    1, 226, 255, 128, 128, 128, 128, 128, 128, 128, 128,
    247, 192, 255, 128, 128, 128, 128, 128, 128, 128, 128,
    240, 128, 255, 128, 128, 128, 128, 128, 128, 128, 128,
    1, 134, 252, 255, 255, 128, 128, 128, 128, 128, 128,
    213, 62, 250, 255, 255, 128, 128, 128, 128, 128, 128,
    55, 93, 255, 128, 128, 128, 128, 128, 128, 128, 128,
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    202, 24, 213, 235, 186, 191, 220, 160, 240, 175, 255,
    126, 38, 182, 232, 169, 184, 228, 174, 255, 187, 128,
    61, 46, 138, 219, 151, 178, 240, 170, 255, 216, 128,
    1, 112, 230, 250, 199, 191, 247, 159, 255, 255, 128,
    166, 109, 228, 252, 211, 215, 255, 174, 128, 128, 128,
    39, 77, 162, 232, 172, 180, 245, 178, 255, 255, 128,
    1, 52, 220, 246, 198, 199, 249, 220, 255, 255, 128,
    124, 74, 191, 243, 183, 193, 250, 221, 255, 255, 128,
    24, 71, 130, 219, 154, 170, 243, 182, 255, 255, 128,
    1, 182, 225, 249, 219, 240, 255, 224, 128, 128, 128,
    149, 150, 226, 252, 216, 205, 255, 171, 128, 128, 128,
    28, 108, 170, 242, 183, 194, 254, 223, 255, 255, 128,
    1, 81, 230, 252, 204, 203, 255, 192, 128, 128, 128,
    123, 102, 209, 247, 188, 196, 255, 233, 128, 128, 128,
    20, 95, 153, 243, 164, 173, 255, 203, 128, 128, 128,
    1, 222, 248, 255, 216, 213, 128, 128, 128, 128, 128,
    168, 175, 246, 252, 235, 205, 255, 255, 128, 128, 128,
    47, 116, 215, 255, 211, 212, 255, 255, 128, 128, 128,
    1, 121, 236, 253, 212, 214, 255, 255, 128, 128, 128,
    141, 84, 213, 252, 201, 202, 255, 219, 128, 128, 128,
    42, 80, 160, 240, 162, 185, 255, 205, 128, 128, 128,
    1, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128,
    244, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128,
    238, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128,
};

static const uint8_t kBModeProba[900] = {
    231, 120, 48, 89, 115, 113, 120, 152, 112,
    152, 179, 64, 126, 170, 118, 46, 70, 95,
    175, 69, 143, 80, 85, 82, 72, 155, 103,
    56, 58, 10, 171, 218, 189, 17, 13, 152,
    114, 26, 17, 163, 44, 195, 21, 10, 173,
    121, 24, 80, 195, 26, 62, 44, 64, 85,
    144, 71, 10, 38, 171, 213, 144, 34, 26,
    170, 46, 55, 19, 136, 160, 33, 206, 71,
    63, 20, 8, 114, 114, 208, 12, 9, 226,
    81, 40, 11, 96, 182, 84, 29, 16, 36,
    134, 183, 89, 137, 98, 101, 106, 165, 148,
    72, 187, 100, 130, 157, 111, 32, 75, 80,
    66, 102, 167, 99, 74, 62, 40, 234, 128,
    41, 53, 9, 178, 241, 141, 26, 8, 107,
    74, 43, 26, 146, 73, 166, 49, 23, 157,
    65, 38, 105, 160, 51, 52, 31, 115, 128,
    104, 79, 12, 27, 217, 255, 87, 17, 7,
    87, 68, 71, 44, 114, 51, 15, 186, 23,
    47, 41, 14, 110, 182, 183, 21, 17, 194,
    66, 45, 25, 102, 197, 189, 23, 18, 22,
    88, 88, 147, 150, 42, 46, 45, 196, 205,
    43, 97, 183, 117, 85, 38, 35, 179, 61,
    39, 53, 200, 87, 26, 21, 43, 232, 171,
    56, 34, 51, 104, 114, 102, 29, 93, 77,
    39, 28, 85, 171, 58, 165, 90, 98, 64,
    34, 22, 116, 206, 23, 34, 43, 166, 73,
    107, 54, 32, 26, 51, 1, 81, 43, 31,
    68, 25, 106, 22, 64, 171, 36, 225, 114,
    34, 19, 21, 102, 132, 188, 16, 76, 124,
    62, 18, 78, 95, 85, 57, 50, 48, 51,
    193, 101, 35, 159, 215, 111, 89, 46, 111,
    60, 148, 31, 172, 219, 228, 21, 18, 111,
    112, 113, 77, 85, 179, 255, 38, 120, 114,
    40, 42, 1, 196, 245, 209, 10, 25, 109,
    88, 43, 29, 140, 166, 213, 37, 43, 154,
    61, 63, 30, 155, 67, 45, 68, 1, 209,
    100, 80, 8, 43, 154, 1, 51, 26, 71,
    142, 78, 78, 16, 255, 128, 34, 197, 171,
    41, 40, 5, 102, 211, 183, 4, 1, 221,
    51, 50, 17, 168, 209, 192, 23, 25, 82,
    138, 31, 36, 171, 27, 166, 38, 44, 229,
    67, 87, 58, 169, 82, 115, 26, 59, 179,
    63, 59, 90, 180, 59, 166, 93, 73, 154,
    40, 40, 21, 116, 143, 209, 34, 39, 175,
    47, 15, 16, 183, 34, 223, 49, 45, 183,
    46, 17, 33, 183, 6, 98, 15, 32, 183,
    57, 46, 22, 24, 128, 1, 54, 17, 37,
    65, 32, 73, 115, 28, 128, 23, 128, 205,
    40, 3, 9, 115, 51, 192, 18, 6, 223,
    87, 37, 9, 115, 59, 77, 64, 21, 47,
    104, 55, 44, 218, 9, 54, 53, 130, 226,
    64, 90, 70, 205, 40, 41, 23, 26, 57,
    54, 57, 112, 184, 5, 41, 38, 166, 213,
    30, 34, 26, 133, 152, 116, 10, 32, 134,
    39, 19, 53, 221, 26, 114, 32, 73, 255,
    31, 9, 65, 234, 2, 15, 1, 118, 73,
    75, 32, 12, 51, 192, 255, 160, 43, 51,
    88, 31, 35, 67, 102, 85, 55, 186, 85,
    56, 21, 23, 111, 59, 205, 45, 37, 192,
    55, 38, 70, 124, 73, 102, 1, 34, 98,
    125, 98, 42, 88, 104, 85, 117, 175, 82,
    95, 84, 53, 89, 128, 100, 113, 101, 45,
    75, 79, 123, 47, 51, 128, 81, 171, 1,
    57, 17, 5, 71, 102, 57, 53, 41, 49,
    38, 33, 13, 121, 57, 73, 26, 1, 85,
    41, 10, 67, 138, 77, 110, 90, 47, 114,
    115, 21, 2, 10, 102, 255, 166, 23, 6,
    101, 29, 16, 10, 85, 128, 101, 196, 26,
    57, 18, 10, 102, 102, 213, 34, 20, 43,
    117, 20, 15, 36, 163, 128, 68, 1, 26,
    102, 61, 71, 37, 34, 53, 31, 243, 192,
    69, 60, 71, 38, 73, 119, 28, 222, 37,
    68, 45, 128, 34, 1, 47, 11, 245, 171,
    62, 17, 19, 70, 146, 85, 55, 62, 70,
    37, 43, 37, 154, 100, 163, 85, 160, 1,
    63, 9, 92, 136, 28, 64, 32, 201, 85,
    75, 15, 9, 9, 64, 255, 184, 119, 16,
    86, 6, 28, 5, 64, 255, 25, 248, 1,
    56, 8, 17, 132, 137, 255, 55, 116, 128,
    58, 15, 20, 82, 135, 57, 26, 121, 40,
    164, 50, 31, 137, 154, 133, 25, 35, 218,
    51, 103, 44, 131, 131, 123, 31, 6, 158,
    86, 40, 64, 135, 148, 224, 45, 183, 128,
    22, 26, 17, 131, 240, 154, 14, 1, 209,
    45, 16, 21, 91, 64, 222, 7, 1, 197,
    56, 21, 39, 155, 60, 138, 23, 102, 213,
    83, 12, 13, 54, 192, 255, 68, 47, 28,
    85, 26, 85, 85, 128, 128, 32, 146, 171,
    18, 11, 7, 63, 144, 171, 4, 4, 246,
    35, 27, 10, 146, 174, 171, 12, 26, 128,
    190, 80, 35, 99, 180, 80, 126, 54, 45,
    85, 126, 47, 87, 176, 51, 41, 20, 32,
    101, 75, 128, 139, 118, 146, 116, 128, 85,
    56, 41, 15, 176, 236, 85, 37, 9, 62,
    71, 30, 17, 119, 118, 255, 17, 18, 138,
    101, 38, 60, 138, 55, 70, 43, 26, 142,
    146, 36, 19, 30, 171, 255, 97, 27, 20,
    138, 45, 61, 62, 219, 1, 81, 188, 64,
    32, 41, 20, 117, 151, 142, 20, 21, 163,
    112, 19, 12, 61, 195, 128, 48, 4, 24,
};

static const uint8_t kCoeffUpdate[1056] = {
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    176, 246, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    223, 241, 252, 255, 255, 255, 255, 255, 255, 255, 255,
    249, 253, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 244, 252, 255, 255, 255, 255, 255, 255, 255, 255,
    234, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    253, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 246, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    239, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 248, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    251, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    251, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 254, 253, 255, 254, 255, 255, 255, 255, 255, 255,
    250, 255, 254, 255, 254, 255, 255, 255, 255, 255, 255,
    254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    217, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    225, 252, 241, 253, 255, 255, 254, 255, 255, 255, 255,
    234, 250, 241, 250, 253, 255, 253, 254, 255, 255, 255,
    255, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    223, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    238, 253, 254, 254, 255, 255, 255, 255, 255, 255, 255,
    255, 248, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    249, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 253, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    247, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    252, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    253, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 254, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    250, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    186, 251, 250, 255, 255, 255, 255, 255, 255, 255, 255,
    234, 251, 244, 254, 255, 255, 255, 255, 255, 255, 255,
    251, 251, 243, 253, 254, 255, 254, 255, 255, 255, 255,
    255, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    236, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    251, 253, 253, 254, 254, 255, 255, 255, 255, 255, 255,
    255, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    248, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    250, 254, 252, 254, 255, 255, 255, 255, 255, 255, 255,
    248, 254, 249, 253, 255, 255, 255, 255, 255, 255, 255,
    255, 253, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    246, 253, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    252, 254, 251, 254, 254, 255, 255, 255, 255, 255, 255,
    255, 254, 252, 255, 255, 255, 255, 255, 255, 255, 255,
    248, 254, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    253, 255, 254, 254, 255, 255, 255, 255, 255, 255, 255,
    255, 251, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    245, 251, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    253, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 251, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    252, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 252, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    249, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    250, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
};

static const uint8_t kDcTable[128] = {
    4, 5, 6, 7, 8, 9, 10, 10, 11, 12, 13, 14, 15, 16, 17, 17, 18, 19, 20, 20, 21, 21, 22, 22, 23, 23, 24, 25, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 37, 38, 39, 40, 41, 42, 43,
    44, 45, 46, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87,
    88, 89, 91, 93, 95, 96, 98, 100, 101, 102, 104, 106, 108, 110, 112, 114, 116, 118, 122, 124, 126, 128, 130, 132, 134, 136, 138, 140, 143, 145, 148, 151, 154, 157
};
static const uint16_t kAcTable[128] = {
    4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51,
    52, 53, 54, 55, 56, 57, 58, 60, 62, 64, 66, 68, 70, 72, 74, 76, 78, 80, 82, 84, 86, 88, 90, 92, 94, 96, 98, 100, 102, 104, 106, 108, 110, 112, 114, 116, 119, 122, 125, 128, 131, 134,
    137, 140, 143, 146, 149, 152, 155, 158, 161, 164, 167, 170, 173, 177, 181, 185, 189, 193, 197, 201, 205, 209, 213, 217, 221, 225, 229, 234, 239, 245, 249, 254, 259, 264, 269, 274, 279, 284
};
static const uint8_t kBands[17] = { 0, 1, 2, 3, 6, 4, 5, 6, 6, 6, 6, 6, 6, 6, 6, 7, 0 };
static const uint8_t kZigzag[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
static const uint8_t kCat3[] = { 173, 148, 140, 0 }, kCat4[] = { 176, 155, 140, 135, 0 }, kCat5[] = { 180, 157, 141, 134, 130, 0 };
static const uint8_t kCat6[] = { 254, 254, 243, 230, 196, 177, 153, 140, 133, 130, 129, 0 };
static const uint8_t *const kCat3456[4] = { kCat3, kCat4, kCat5, kCat6 };

enum { B_DC_PRED = 0, B_TM_PRED, B_VE_PRED, B_HE_PRED, B_RD_PRED, B_VR_PRED, B_LD_PRED, B_VL_PRED, B_HD_PRED, B_HU_PRED };
#define DC_PRED B_DC_PRED
#define V_PRED B_VE_PRED
#define H_PRED B_HE_PRED
#define TM_PRED B_TM_PRED
static const int8_t kYModesIntra4[18] = { -B_DC_PRED, 1, -B_TM_PRED, 2, -B_VE_PRED, 3, 4, 6, -B_HE_PRED, 5, -B_RD_PRED, -B_VR_PRED, -B_LD_PRED, 7, -B_VL_PRED, 8, -B_HD_PRED, -B_HU_PRED };

/* the boolean entropy decoder */
struct bd { const uint8_t *p, *end; uint32_t value, range; int bits, eof; };

static void bd_load(struct bd *b)
{
    if (b->p < b->end) { b->bits += 8; b->value = (b->value << 8) | *b->p++; }
    else if (!b->eof) { b->value <<= 8; b->bits += 8; b->eof = 1; }
    else b->bits = 0;
}
static void bd_init(struct bd *b, const uint8_t *d, size_t n) { b->p = d; b->end = d + n; b->value = 0; b->range = 255 - 1; b->bits = -8; b->eof = 0; bd_load(b); }
static int bd_bit(struct bd *b, int prob)
{
    uint32_t range = b->range;
    if (b->bits < 0) bd_load(b);
    int pos = b->bits;
    uint32_t split = (range * (uint32_t)prob) >> 8;
    int bit = (b->value >> pos) > split;
    if (bit) { range -= split; b->value -= (split + 1) << pos; }
    else range = split + 1;
    int shift = 7 ^ (31 - __builtin_clz(range));
    range <<= shift;
    b->bits -= shift;
    b->range = range - 1;
    return bit;
}
static int bd_val(struct bd *b, int n) { int v = 0; while (n-- > 0) v |= bd_bit(b, 0x80) << n; return v; }
static int bd_sval(struct bd *b, int n) { int v = bd_val(b, n); return bd_bit(b, 0x80) ? -v : v; }

struct vp8q { int y1[2], y2[2], uv[2]; };
struct vp8f { uint8_t limit, ilevel, hev, inner; };
struct vp8 {
    struct bd br, part[8];
    int nparts, w, h, mbw, mbh;
    int use_seg, update_map, abs_delta, simple, level, sharpness, use_lf_delta, filter_type, use_skip, skip_p;
    int8_t quant[4], fstrength[4], ref_lf[4], mode_lf[4];
    uint8_t seg_p[3];
    struct vp8q dqm[4];
    uint8_t proba[4][8][3][11];
    struct vp8f fs[4][2];
    uint8_t *y, *u, *v;                       /* the frame, unfiltered while it is predicted, padded to whole macroblocks */
    int ys, uvs;
    struct vp8f *fi;                          /* per macroblock */
    uint8_t *top_nz;                          /* per macroblock column: y 4, u 2, v 2, dc 1 */
    uint8_t *intra_t;
};

static int clip_q(int v, int m) { return v < 0 ? 0 : v > m ? m : v; }

static int vp8_header(struct vp8 *d, const uint8_t *buf, size_t n)
{
    uint32_t tag = (uint32_t)buf[0] | (uint32_t)buf[1] << 8 | (uint32_t)buf[2] << 16;
    size_t p0 = tag >> 5;
    if (n < 10 || p0 > n - 10) return B_WEBP_BAD;
    const uint8_t *q = buf + 10;
    size_t left = n - 10;
    struct bd *br = &d->br;
    bd_init(br, q, p0);
    bd_bit(br, 0x80); bd_bit(br, 0x80);                                  /* colour space, clamping type */
    d->use_seg = bd_bit(br, 0x80);
    d->update_map = 0;
    if (d->use_seg) {
        d->update_map = bd_bit(br, 0x80);
        if (bd_bit(br, 0x80)) {
            d->abs_delta = bd_bit(br, 0x80);
            for (int s = 0; s < 4; s++) d->quant[s] = (int8_t)(bd_bit(br, 0x80) ? bd_sval(br, 7) : 0);
            for (int s = 0; s < 4; s++) d->fstrength[s] = (int8_t)(bd_bit(br, 0x80) ? bd_sval(br, 6) : 0);
        }
        if (d->update_map) for (int s = 0; s < 3; s++) d->seg_p[s] = (uint8_t)(bd_bit(br, 0x80) ? bd_val(br, 8) : 255);
    }
    d->simple = bd_bit(br, 0x80);
    d->level = bd_val(br, 6);
    d->sharpness = bd_val(br, 3);
    d->use_lf_delta = bd_bit(br, 0x80);
    if (d->use_lf_delta && bd_bit(br, 0x80)) {
        for (int i = 0; i < 4; i++) if (bd_bit(br, 0x80)) d->ref_lf[i] = (int8_t)bd_sval(br, 6);
        for (int i = 0; i < 4; i++) if (bd_bit(br, 0x80)) d->mode_lf[i] = (int8_t)bd_sval(br, 6);
    }
    d->filter_type = d->level == 0 ? 0 : d->simple ? 1 : 2;
    /* the token partitions */
    d->nparts = 1 << bd_val(br, 2);
    const uint8_t *pq = q + p0;
    size_t pleft = left - p0;
    size_t tab = (size_t)(d->nparts - 1) * 3;
    if (pleft < tab) return B_WEBP_BAD;
    const uint8_t *sz = pq, *ps = pq + tab;
    pleft -= tab;
    for (int i = 0; i < d->nparts - 1; i++) {
        size_t psize = (size_t)(sz[3 * i] | sz[3 * i + 1] << 8 | sz[3 * i + 2] << 16);
        if (psize > pleft) psize = pleft;
        bd_init(&d->part[i], ps, psize);
        ps += psize; pleft -= psize;
    }
    bd_init(&d->part[d->nparts - 1], ps, pleft);
    /* quantizers */
    int base = bd_val(br, 7);
    int dqy1_dc = bd_bit(br, 0x80) ? bd_sval(br, 4) : 0;
    int dqy2_dc = bd_bit(br, 0x80) ? bd_sval(br, 4) : 0;
    int dqy2_ac = bd_bit(br, 0x80) ? bd_sval(br, 4) : 0;
    int dquv_dc = bd_bit(br, 0x80) ? bd_sval(br, 4) : 0;
    int dquv_ac = bd_bit(br, 0x80) ? bd_sval(br, 4) : 0;
    for (int i = 0; i < 4; i++) {
        int qv;
        if (d->use_seg) { qv = d->quant[i]; if (!d->abs_delta) qv += base; }
        else { if (i > 0) { d->dqm[i] = d->dqm[0]; continue; } qv = base; }
        struct vp8q *m = &d->dqm[i];
        m->y1[0] = kDcTable[clip_q(qv + dqy1_dc, 127)];
        m->y1[1] = kAcTable[clip_q(qv, 127)];
        m->y2[0] = kDcTable[clip_q(qv + dqy2_dc, 127)] * 2;
        m->y2[1] = (kAcTable[clip_q(qv + dqy2_ac, 127)] * 101581) >> 16;
        if (m->y2[1] < 8) m->y2[1] = 8;
        m->uv[0] = kDcTable[clip_q(qv + dquv_dc, 117)];
        m->uv[1] = kAcTable[clip_q(qv + dquv_ac, 127)];
    }
    bd_bit(br, 0x80);                                                    /* refresh entropy probs: nothing follows this frame */
    for (int t = 0; t < 4; t++) for (int b = 0; b < 8; b++) for (int c = 0; c < 3; c++) for (int p = 0; p < 11; p++) {
        int idx = ((t * 8 + b) * 3 + c) * 11 + p;
        d->proba[t][b][c][p] = bd_bit(br, kCoeffUpdate[idx]) ? (uint8_t)bd_val(br, 8) : kCoeffDefault[idx];
    }
    d->use_skip = bd_bit(br, 0x80);
    d->skip_p = d->use_skip ? bd_val(br, 8) : 0;
    return br->eof ? B_WEBP_BAD : 0;
}

/* the loop filter strength for each segment and macroblock kind */
static void vp8_strengths(struct vp8 *d)
{
    for (int s = 0; s < 4; s++) {
        int base;
        if (d->use_seg) { base = d->fstrength[s]; if (!d->abs_delta) base += d->level; }
        else base = d->level;
        for (int i4 = 0; i4 < 2; i4++) {
            struct vp8f *f = &d->fs[s][i4];
            int level = base;
            if (d->use_lf_delta) { level += d->ref_lf[0]; if (i4) level += d->mode_lf[0]; }
            level = level < 0 ? 0 : level > 63 ? 63 : level;
            memset(f, 0, sizeof *f);
            if (level > 0) {
                int il = level;
                if (d->sharpness > 0) { il >>= d->sharpness > 4 ? 2 : 1; if (il > 9 - d->sharpness) il = 9 - d->sharpness; }
                if (il < 1) il = 1;
                f->ilevel = (uint8_t)il;
                f->limit = (uint8_t)(2 * level + il);
                f->hev = (uint8_t)(level >= 40 ? 2 : level >= 15 ? 1 : 0);
            }
            f->inner = (uint8_t)i4;
        }
    }
}

static int large_value(struct bd *br, const uint8_t *p)
{
    int v;
    if (!bd_bit(br, p[3])) {
        if (!bd_bit(br, p[4])) v = 2; else v = 3 + bd_bit(br, p[5]);
    } else if (!bd_bit(br, p[6])) {
        if (!bd_bit(br, p[7])) v = 5 + bd_bit(br, 159);
        else { v = 7 + 2 * bd_bit(br, 165); v += bd_bit(br, 145); }
    } else {
        int bit1 = bd_bit(br, p[8]), bit0 = bd_bit(br, p[9 + bit1]), cat = 2 * bit1 + bit0;
        v = 0;
        for (const uint8_t *t = kCat3456[cat]; *t; t++) v += v + bd_bit(br, *t);
        v += 3 + (8 << cat);
    }
    return v;
}

/* the coefficients of one block into out (raster order, dequantised); returns the position after the last one read */
static int get_coeffs(struct bd *br, const uint8_t (*prob)[3][11], int ctx, const int *dq, int n, int16_t *out)
{
    const uint8_t *p = prob[kBands[n]][ctx];
    for (; n < 16; n++) {
        if (!bd_bit(br, p[0])) return n;
        while (!bd_bit(br, p[1])) {
            if (++n == 16) return 16;
            p = prob[kBands[n]][0];
        }
        const uint8_t (*pn)[11] = prob[kBands[n + 1]];
        int v;
        if (!bd_bit(br, p[2])) { v = 1; p = pn[1]; }
        else { v = large_value(br, p); p = pn[2]; }
        out[kZigzag[n]] = (int16_t)((bd_bit(br, 0x80) ? -v : v) * dq[n > 0]);
    }
    return 16;
}

static int clip255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
#define MUL1(a) ((((a) * 20091) >> 16) + (a))
#define MUL2(a) (((a) * 35468) >> 16)

static void idct_add(const int16_t *in, uint8_t *dst, int stride)
{
    int tmp[16], *t = tmp;
    for (int i = 0; i < 4; i++, in++, t += 4) {                          /* vertical pass */
        int a = in[0] + in[8], b = in[0] - in[8];
        int c = MUL2(in[4]) - MUL1(in[12]), dd = MUL1(in[4]) + MUL2(in[12]);
        t[0] = a + dd; t[1] = b + c; t[2] = b - c; t[3] = a - dd;
    }
    t = tmp;
    for (int i = 0; i < 4; i++, t++, dst += stride) {                    /* horizontal pass */
        int dc = t[0] + 4;
        int a = dc + t[8], b = dc - t[8];
        int c = MUL2(t[4]) - MUL1(t[12]), dd = MUL1(t[4]) + MUL2(t[12]);
        dst[0] = (uint8_t)clip255(dst[0] + ((a + dd) >> 3));
        dst[1] = (uint8_t)clip255(dst[1] + ((b + c) >> 3));
        dst[2] = (uint8_t)clip255(dst[2] + ((b - c) >> 3));
        dst[3] = (uint8_t)clip255(dst[3] + ((a - dd) >> 3));
    }
}

static void wht(const int16_t *in, int16_t *dst)                         /* dst[16 * k] = the DC of block k */
{
    int tmp[16];
    for (int i = 0; i < 4; i++) {
        int a0 = in[0 + i] + in[12 + i], a1 = in[4 + i] + in[8 + i], a2 = in[4 + i] - in[8 + i], a3 = in[0 + i] - in[12 + i];
        tmp[0 + i] = a0 + a1; tmp[8 + i] = a0 - a1; tmp[4 + i] = a3 + a2; tmp[12 + i] = a3 - a2;
    }
    for (int i = 0; i < 4; i++) {
        int dc = tmp[0 + i * 4] + 3;
        int a0 = dc + tmp[3 + i * 4], a1 = tmp[1 + i * 4] + tmp[2 + i * 4], a2 = tmp[1 + i * 4] - tmp[2 + i * 4], a3 = dc - tmp[3 + i * 4];
        dst[0] = (int16_t)((a0 + a1) >> 3); dst[16] = (int16_t)((a3 + a2) >> 3); dst[32] = (int16_t)((a0 - a1) >> 3); dst[48] = (int16_t)((a3 - a2) >> 3);
        dst += 64;
    }
}

/* a pixel of a plane as intra prediction sees it: above the picture 127, left of it 129 */
static int gp(const uint8_t *pl, int stride, int x, int y) { return y < 0 ? 127 : x < 0 ? 129 : pl[(size_t)y * (size_t)stride + (size_t)x]; }

/* 16x16 luma and 8x8 chroma prediction of a whole block at (x0, y0) of size n */
static void predict_big(uint8_t *pl, int stride, int x0, int y0, int n, int mode, int has_left, int has_top)
{
    uint8_t *dst = pl + (size_t)y0 * (size_t)stride + (size_t)x0;
    switch (mode) {
    case DC_PRED: {
        int sum = 0, cnt = 0, dc;
        if (has_top) { for (int i = 0; i < n; i++) sum += dst[i - stride]; cnt++; }
        if (has_left) { for (int i = 0; i < n; i++) sum += dst[i * stride - 1]; cnt++; }
        int sh = n == 16 ? 4 : 3;
        if (cnt == 2) dc = (sum + n) >> (sh + 1);
        else if (cnt == 1) dc = (sum + n / 2) >> sh;
        else dc = 128;
        for (int y = 0; y < n; y++) memset(dst + (size_t)y * (size_t)stride, dc, (size_t)n);
        break;
    }
    case V_PRED:
        for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) dst[(size_t)y * (size_t)stride + (size_t)x] = (uint8_t)gp(pl, stride, x0 + x, y0 - 1);
        break;
    case H_PRED:
        for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) dst[(size_t)y * (size_t)stride + (size_t)x] = (uint8_t)gp(pl, stride, x0 - 1, y0 + y);
        break;
    default: {                                                           /* TM_PRED */
        int tl = gp(pl, stride, x0 - 1, y0 - 1);
        for (int y = 0; y < n; y++) {
            int l = gp(pl, stride, x0 - 1, y0 + y) - tl;
            for (int x = 0; x < n; x++) dst[(size_t)y * (size_t)stride + (size_t)x] = (uint8_t)clip255(gp(pl, stride, x0 + x, y0 - 1) + l);
        }
    }
    }
}

#define AVG3(a, b, c) ((uint8_t)(((a) + 2 * (b) + (c) + 2) >> 2))
#define AVG2(a, b) ((uint8_t)(((a) + (b) + 1) >> 1))

/* one 4x4 luma block; top[0..7] (the last four are the top right), left[0..3], tl. o[y][x] */
static void predict4(uint8_t *dst, int stride, int mode, const uint8_t *top, const uint8_t *left, int tl)
{
    uint8_t o[4][4];
    int I = left[0], J = left[1], K = left[2], L = left[3], X = tl;
    int A = top[0], B = top[1], C = top[2], D = top[3], E = top[4], F = top[5], G = top[6], H = top[7];
    switch (mode) {
    case B_DC_PRED: { int dc = 4; for (int i = 0; i < 4; i++) dc += top[i] + left[i]; dc >>= 3; memset(o, dc, sizeof o); break; }
    case B_TM_PRED: for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) o[y][x] = (uint8_t)clip255(top[x] + left[y] - tl); break;
    case B_VE_PRED: {
        uint8_t v[4] = { AVG3(X, A, B), AVG3(A, B, C), AVG3(B, C, D), AVG3(C, D, E) };
        for (int y = 0; y < 4; y++) memcpy(o[y], v, 4);
        break;
    }
    case B_HE_PRED: {
        uint8_t v[4] = { AVG3(X, I, J), AVG3(I, J, K), AVG3(J, K, L), AVG3(K, L, L) };
        for (int y = 0; y < 4; y++) memset(o[y], v[y], 4);
        break;
    }
    case B_RD_PRED:
        o[3][0] = AVG3(J, K, L);
        o[3][1] = o[2][0] = AVG3(I, J, K);
        o[3][2] = o[2][1] = o[1][0] = AVG3(X, I, J);
        o[3][3] = o[2][2] = o[1][1] = o[0][0] = AVG3(A, X, I);
        o[2][3] = o[1][2] = o[0][1] = AVG3(B, A, X);
        o[1][3] = o[0][2] = AVG3(C, B, A);
        o[0][3] = AVG3(D, C, B);
        break;
    case B_VR_PRED:
        o[0][0] = o[2][1] = AVG2(X, A);
        o[0][1] = o[2][2] = AVG2(A, B);
        o[0][2] = o[2][3] = AVG2(B, C);
        o[0][3] = AVG2(C, D);
        o[3][0] = AVG3(K, J, I);
        o[2][0] = AVG3(J, I, X);
        o[3][1] = o[1][0] = AVG3(I, X, A);
        o[3][2] = o[1][1] = AVG3(X, A, B);
        o[3][3] = o[1][2] = AVG3(A, B, C);
        o[1][3] = AVG3(B, C, D);
        break;
    case B_LD_PRED:
        o[0][0] = AVG3(A, B, C);
        o[0][1] = o[1][0] = AVG3(B, C, D);
        o[0][2] = o[1][1] = o[2][0] = AVG3(C, D, E);
        o[0][3] = o[1][2] = o[2][1] = o[3][0] = AVG3(D, E, F);
        o[1][3] = o[2][2] = o[3][1] = AVG3(E, F, G);
        o[2][3] = o[3][2] = AVG3(F, G, H);
        o[3][3] = AVG3(G, H, H);
        break;
    case B_VL_PRED:
        o[0][0] = AVG2(A, B);
        o[0][1] = o[2][0] = AVG2(B, C);
        o[0][2] = o[2][1] = AVG2(C, D);
        o[0][3] = o[2][2] = AVG2(D, E);
        o[1][0] = AVG3(A, B, C);
        o[1][1] = o[3][0] = AVG3(B, C, D);
        o[1][2] = o[3][1] = AVG3(C, D, E);
        o[1][3] = o[3][2] = AVG3(D, E, F);
        o[2][3] = AVG3(E, F, G);
        o[3][3] = AVG3(F, G, H);
        break;
    case B_HD_PRED:
        o[0][0] = o[1][2] = AVG2(I, X);
        o[1][0] = o[2][2] = AVG2(J, I);
        o[2][0] = o[3][2] = AVG2(K, J);
        o[3][0] = AVG2(L, K);
        o[0][3] = AVG3(A, B, C);
        o[0][2] = AVG3(X, A, B);
        o[0][1] = o[1][3] = AVG3(I, X, A);
        o[1][1] = o[2][3] = AVG3(J, I, X);
        o[2][1] = o[3][3] = AVG3(K, J, I);
        o[3][1] = AVG3(L, K, J);
        break;
    default:                                                             /* B_HU_PRED */
        o[0][0] = AVG2(I, J);
        o[0][2] = o[1][0] = AVG2(J, K);
        o[1][2] = o[2][0] = AVG2(K, L);
        o[0][1] = AVG3(I, J, K);
        o[0][3] = o[1][1] = AVG3(J, K, L);
        o[1][3] = o[2][1] = AVG3(K, L, L);
        o[2][2] = o[2][3] = o[3][0] = o[3][1] = o[3][2] = o[3][3] = (uint8_t)L;
        break;
    }
    for (int y = 0; y < 4; y++) memcpy(dst + (size_t)y * (size_t)stride, o[y], 4);
}

/* ---- the loop filter ----------------------------------------------------------------------------------------------- */
static int sclip1(int v) { return v < -128 ? -128 : v > 127 ? 127 : v; }
static int sclip2(int v) { return v < -16 ? -16 : v > 15 ? 15 : v; }
static int iabs0(int v) { return v < 0 ? -v : v; }

static void do_filter2(uint8_t *p, int step)
{
    int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];
    int a = 3 * (q0 - p0) + sclip1(p1 - q1);
    int a1 = sclip2((a + 4) >> 3), a2 = sclip2((a + 3) >> 3);
    p[-step] = (uint8_t)clip255(p0 + a2);
    p[0] = (uint8_t)clip255(q0 - a1);
}
static void do_filter4(uint8_t *p, int step)
{
    int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];
    int a = 3 * (q0 - p0);
    int a1 = sclip2((a + 4) >> 3), a2 = sclip2((a + 3) >> 3), a3 = (a1 + 1) >> 1;
    p[-2 * step] = (uint8_t)clip255(p1 + a3);
    p[-step] = (uint8_t)clip255(p0 + a2);
    p[0] = (uint8_t)clip255(q0 - a1);
    p[step] = (uint8_t)clip255(q1 - a3);
}
static void do_filter6(uint8_t *p, int step)
{
    int p2 = p[-3 * step], p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step], q2 = p[2 * step];
    int a = sclip1(3 * (q0 - p0) + sclip1(p1 - q1));
    int a1 = (27 * a + 63) >> 7, a2 = (18 * a + 63) >> 7, a3 = (9 * a + 63) >> 7;
    p[-3 * step] = (uint8_t)clip255(p2 + a3);
    p[-2 * step] = (uint8_t)clip255(p1 + a2);
    p[-step] = (uint8_t)clip255(p0 + a1);
    p[0] = (uint8_t)clip255(q0 - a1);
    p[step] = (uint8_t)clip255(q1 - a2);
    p[2 * step] = (uint8_t)clip255(q2 - a3);
}
static int hev(const uint8_t *p, int step, int thresh)
{
    int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];
    return iabs0(p1 - p0) > thresh || iabs0(q1 - q0) > thresh;
}
static int needs1(const uint8_t *p, int step, int t)
{
    int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];
    return 4 * iabs0(p0 - q0) + iabs0(p1 - q1) <= t;
}
static int needs2(const uint8_t *p, int step, int t, int it)
{
    int p3 = p[-4 * step], p2 = p[-3 * step], p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step], q2 = p[2 * step], q3 = p[3 * step];
    if (4 * iabs0(p0 - q0) + iabs0(p1 - q1) > t) return 0;
    return iabs0(p3 - p2) <= it && iabs0(p2 - p1) <= it && iabs0(p1 - p0) <= it && iabs0(q3 - q2) <= it && iabs0(q2 - q1) <= it && iabs0(q1 - q0) <= it;
}
static void simple_loop(uint8_t *p, int hs, int vs, int thresh)         /* 16 pixels along the edge */
{
    int t2 = 2 * thresh + 1;
    for (int i = 0; i < 16; i++, p += vs) if (needs1(p, hs, t2)) do_filter2(p, hs);
}
static void loop26(uint8_t *p, int hs, int vs, int size, int thresh, int ithresh, int hev_t)
{
    int t2 = 2 * thresh + 1;
    for (; size-- > 0; p += vs)
        if (needs2(p, hs, t2, ithresh)) { if (hev(p, hs, hev_t)) do_filter2(p, hs); else do_filter6(p, hs); }
}
static void loop24(uint8_t *p, int hs, int vs, int size, int thresh, int ithresh, int hev_t)
{
    int t2 = 2 * thresh + 1;
    for (; size-- > 0; p += vs)
        if (needs2(p, hs, t2, ithresh)) { if (hev(p, hs, hev_t)) do_filter2(p, hs); else do_filter4(p, hs); }
}

static void filter_mb(const struct vp8 *d, int mx, int my)
{
    const struct vp8f *f = &d->fi[(size_t)my * (size_t)d->mbw + (size_t)mx];
    int limit = f->limit, il = f->ilevel, ht = f->hev;
    if (!limit) return;
    int ys = d->ys, us = d->uvs;
    uint8_t *y = d->y + (size_t)my * 16 * (size_t)ys + (size_t)mx * 16;
    uint8_t *u = d->u + (size_t)my * 8 * (size_t)us + (size_t)mx * 8, *v = d->v + (size_t)my * 8 * (size_t)us + (size_t)mx * 8;
    if (d->filter_type == 1) {
        if (mx > 0) simple_loop(y, 1, ys, limit + 4);
        if (f->inner) for (int k = 4; k < 16; k += 4) simple_loop(y + k, 1, ys, limit);
        if (my > 0) simple_loop(y, ys, 1, limit + 4);
        if (f->inner) for (int k = 4; k < 16; k += 4) simple_loop(y + (size_t)k * (size_t)ys, ys, 1, limit);
        return;
    }
    if (mx > 0) { loop26(y, 1, ys, 16, limit + 4, il, ht); loop26(u, 1, us, 8, limit + 4, il, ht); loop26(v, 1, us, 8, limit + 4, il, ht); }
    if (f->inner) {
        for (int k = 4; k < 16; k += 4) loop24(y + k, 1, ys, 16, limit, il, ht);
        loop24(u + 4, 1, us, 8, limit, il, ht); loop24(v + 4, 1, us, 8, limit, il, ht);
    }
    if (my > 0) { loop26(y, ys, 1, 16, limit + 4, il, ht); loop26(u, us, 1, 8, limit + 4, il, ht); loop26(v, us, 1, 8, limit + 4, il, ht); }
    if (f->inner) {
        for (int k = 4; k < 16; k += 4) loop24(y + (size_t)k * (size_t)ys, ys, 1, 16, limit, il, ht);
        loop24(u + (size_t)4 * (size_t)us, us, 1, 8, limit, il, ht); loop24(v + (size_t)4 * (size_t)us, us, 1, 8, limit, il, ht);
    }
}

/* ---- YUV to ARGB, with the chroma upsampling libwebp uses ("fancy") -------------------------------------------------------- */
static int mulhi(int v, int c) { return (v * c) >> 8; }
static int clip8(int v) { return (v & ~((256 << 6) - 1)) == 0 ? v >> 6 : v < 0 ? 0 : 255; }
static uint32_t yuv_px(int y, int u, int v, int a)
{
    int r = clip8(mulhi(y, 19077) + mulhi(v, 26149) - 14234);
    int g = clip8(mulhi(y, 19077) - mulhi(u, 6419) - mulhi(v, 13320) + 8708);
    int b = clip8(mulhi(y, 19077) + mulhi(u, 33050) - 17685);
    return (uint32_t)a << 24 | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

/* The chroma value of output pixel x of a row of len pixels, from a chroma row t (the one above in the pair) and c (the one below). is_top: the row is the
 * upper output of the pair, so it leans to t. The pair of pixels (2k-1, 2k) sits between chroma samples k-1 and k. */
static int up_chroma(const uint8_t *t, const uint8_t *c, int x, int len, int is_top)
{
    int last = (len - 1) >> 1;
    if (x == 0) return is_top ? (3 * t[0] + c[0] + 2) >> 2 : (3 * c[0] + t[0] + 2) >> 2;
    if (!(len & 1) && x == len - 1) return is_top ? (3 * t[last] + c[last] + 2) >> 2 : (3 * c[last] + t[last] + 2) >> 2;
    int k = (x + 1) >> 1;
    int tl = t[k - 1], tt = t[k], ll = c[k - 1], uv = c[k];
    int avg = tl + tt + ll + uv + 8, d12 = (avg + 2 * (tt + ll)) >> 3, d03 = (avg + 2 * (tl + uv)) >> 3;
    if (x & 1) return is_top ? (d12 + tl) >> 1 : (d03 + ll) >> 1;
    return is_top ? (d03 + tt) >> 1 : (d12 + uv) >> 1;
}

static int vp8_decode(void *work, size_t ws, const uint8_t *buf, size_t n, const uint8_t *alph, size_t alph_n, uint32_t *out, int stride)
{
    struct wd w;
    struct vp8 *d;
    int rc = B_WEBP_BAD;
    w.dry = 0;
    wa_init(&w.ar, work, ws);
    d = wd_alloc(&w, sizeof *d);
    if (!d || n < 10 || (buf[0] & 1) || buf[3] != 0x9D || buf[4] != 0x01 || buf[5] != 0x2A) goto done;
    d->w = (buf[6] | buf[7] << 8) & 0x3FFF; d->h = (buf[8] | buf[9] << 8) & 0x3FFF;
    if (d->w < 1 || d->h < 1 || stride < d->w) goto done;
    d->mbw = (d->w + 15) >> 4; d->mbh = (d->h + 15) >> 4;
    memset(d->seg_p, 255, sizeof d->seg_p);
    if (vp8_header(d, buf, n)) goto done;
    vp8_strengths(d);
    d->ys = d->mbw * 16; d->uvs = d->mbw * 8;
    d->y = wd_alloc(&w, (size_t)d->ys * (size_t)d->mbh * 16);
    d->u = wd_alloc(&w, (size_t)d->uvs * (size_t)d->mbh * 8);
    d->v = wd_alloc(&w, (size_t)d->uvs * (size_t)d->mbh * 8);
    d->fi = wd_alloc(&w, (size_t)d->mbw * (size_t)d->mbh * sizeof *d->fi);
    d->top_nz = wd_alloc(&w, (size_t)d->mbw * 9);
    d->intra_t = wd_alloc(&w, (size_t)d->mbw * 4);
    if (!d->y || !d->u || !d->v || !d->fi || !d->top_nz || !d->intra_t) goto done;
    memset(d->intra_t, B_DC_PRED, (size_t)d->mbw * 4);
    for (int my = 0; my < d->mbh; my++) {
        struct bd *tb = &d->part[my & (d->nparts - 1)];
        uint8_t left_nz[9] = { 0 }, intra_l[4] = { 0 };
        for (int mx = 0; mx < d->mbw; mx++) {
            struct bd *br = &d->br;
            uint8_t *tnz = d->top_nz + (size_t)mx * 9;                   /* y 0..3, u 4..5, v 6..7, dc 8 */
            int seg = 0, skip = 0, is4 = 0, ymode = 0, uvmode, bm[16] = { 0 };
            if (d->update_map) seg = !bd_bit(br, d->seg_p[0]) ? bd_bit(br, d->seg_p[1]) : 2 + bd_bit(br, d->seg_p[2]);
            if (d->use_skip) skip = bd_bit(br, d->skip_p);
            is4 = !bd_bit(br, 145);
            uint8_t *top = d->intra_t + (size_t)mx * 4;
            if (!is4) {
                ymode = bd_bit(br, 156) ? (bd_bit(br, 128) ? TM_PRED : H_PRED) : (bd_bit(br, 163) ? V_PRED : DC_PRED);
                memset(top, ymode, 4); memset(intra_l, ymode, 4);
            } else {
                for (int by = 0; by < 4; by++) {
                    int m = intra_l[by];
                    for (int bx = 0; bx < 4; bx++) {
                        const uint8_t *pr = kBModeProba + ((size_t)top[bx] * 10 + (size_t)m) * 9;
                        int i = kYModesIntra4[bd_bit(br, pr[0])];
                        while (i > 0) i = kYModesIntra4[2 * i + bd_bit(br, pr[i])];
                        m = -i;
                        top[bx] = (uint8_t)m;
                        bm[by * 4 + bx] = m;
                    }
                    intra_l[by] = (uint8_t)m;
                }
            }
            uvmode = !bd_bit(br, 142) ? DC_PRED : !bd_bit(br, 114) ? V_PRED : bd_bit(br, 183) ? TM_PRED : H_PRED;
            if (br->eof) goto done;
            /* the residuals */
            int16_t yc[16][16], uc[8][16];
            memset(yc, 0, sizeof yc); memset(uc, 0, sizeof uc);
            int nonzero = 0;
            const struct vp8q *q = &d->dqm[seg];
            if (!skip) {
                int first = 0;
                const uint8_t (*acp)[3][11] = d->proba[3];
                if (!is4) {
                    int16_t dc[16] = { 0 }, out_dc[256];
                    int nz = get_coeffs(tb, d->proba[1], tnz[8] + left_nz[8], q->y2, 0, dc);
                    tnz[8] = left_nz[8] = (uint8_t)(nz > 0);
                    memset(out_dc, 0, sizeof out_dc);
                    if (nz > 1) wht(dc, out_dc);
                    else { int dc0 = (dc[0] + 3) >> 3; for (int i = 0; i < 16; i++) out_dc[i * 16] = (int16_t)dc0; }
                    for (int i = 0; i < 16; i++) yc[i][0] = out_dc[i * 16];
                    first = 1; acp = d->proba[0];
                }
                for (int by = 0; by < 4; by++) {
                    int l = left_nz[by];
                    for (int bx = 0; bx < 4; bx++) {
                        int nz = get_coeffs(tb, acp, l + tnz[bx], q->y1, first, yc[by * 4 + bx]);
                        l = nz > first;
                        tnz[bx] = (uint8_t)l;
                        nonzero |= nz > 1 || yc[by * 4 + bx][0] != 0;
                    }
                    left_nz[by] = (uint8_t)l;
                }
                for (int ch = 0; ch < 2; ch++) {
                    int o = 4 + ch * 2;
                    for (int by = 0; by < 2; by++) {
                        int l = left_nz[o + by];
                        for (int bx = 0; bx < 2; bx++) {
                            int16_t *blk = uc[ch * 4 + by * 2 + bx];
                            int nz = get_coeffs(tb, d->proba[2], l + tnz[o + bx], q->uv, 0, blk);
                            l = nz > 0;
                            tnz[o + bx] = (uint8_t)l;
                            nonzero |= nz > 1 || blk[0] != 0;
                        }
                        left_nz[o + by] = (uint8_t)l;
                    }
                }
                if (tb->eof) goto done;
            } else {
                memset(tnz, 0, 8); memset(left_nz, 0, 8);
                if (!is4) { tnz[8] = 0; left_nz[8] = 0; }
            }
            {   /* the loop filter strength of this macroblock */
                struct vp8f *f = &d->fi[(size_t)my * (size_t)d->mbw + (size_t)mx];
                *f = d->fs[seg][is4];
                if (!skip && nonzero) f->inner = 1;
            }
            /* reconstruction */
            int x0 = mx * 16, y0 = my * 16;
            if (!is4) {
                predict_big(d->y, d->ys, x0, y0, 16, ymode, mx > 0, my > 0);
                for (int i = 0; i < 16; i++) {
                    int16_t *c = yc[i];
                    int any = 0;
                    for (int k = 0; k < 16 && !any; k++) any = c[k] != 0;
                    if (any) idct_add(c, d->y + (size_t)(y0 + (i >> 2) * 4) * (size_t)d->ys + (size_t)(x0 + (i & 3) * 4), d->ys);
                }
            } else {
                uint8_t tr[4];                                           /* the macroblock's top right: the row above the next macroblock */
                if (my == 0) memset(tr, 127, 4);
                else if (mx >= d->mbw - 1) memset(tr, d->y[(size_t)(y0 - 1) * (size_t)d->ys + (size_t)(x0 + 15)], 4);
                else memcpy(tr, d->y + (size_t)(y0 - 1) * (size_t)d->ys + (size_t)(x0 + 16), 4);
                for (int i = 0; i < 16; i++) {
                    int bx = i & 3, by = i >> 2, px = x0 + bx * 4, py = y0 + by * 4;
                    uint8_t tp[8], lf[4];
                    for (int k = 0; k < 4; k++) { tp[k] = (uint8_t)gp(d->y, d->ys, px + k, py - 1); lf[k] = (uint8_t)gp(d->y, d->ys, px - 1, py + k); }
                    if (bx == 3) memcpy(tp + 4, tr, 4);
                    else for (int k = 4; k < 8; k++) tp[k] = (uint8_t)gp(d->y, d->ys, px + k, py - 1);
                    uint8_t *dst = d->y + (size_t)py * (size_t)d->ys + (size_t)px;
                    predict4(dst, d->ys, bm[i], tp, lf, gp(d->y, d->ys, px - 1, py - 1));
                    int16_t *c = yc[i];
                    int any = 0;
                    for (int k = 0; k < 16 && !any; k++) any = c[k] != 0;
                    if (any) idct_add(c, dst, d->ys);
                }
            }
            for (int ch = 0; ch < 2; ch++) {
                uint8_t *pl = ch ? d->v : d->u;
                predict_big(pl, d->uvs, mx * 8, my * 8, 8, uvmode, mx > 0, my > 0);
                for (int i = 0; i < 4; i++) {
                    int16_t *c = uc[ch * 4 + i];
                    int any = 0;
                    for (int k = 0; k < 16 && !any; k++) any = c[k] != 0;
                    if (any) idct_add(c, pl + (size_t)(my * 8 + (i >> 1) * 4) * (size_t)d->uvs + (size_t)(mx * 8 + (i & 1) * 4), d->uvs);
                }
            }
        }
    }
    if (d->filter_type) for (int my = 0; my < d->mbh; my++) for (int mx = 0; mx < d->mbw; mx++) filter_mb(d, mx, my);
    uint8_t *alpha = 0;
    if (alph) { alpha = alpha_plane(&w, alph, alph_n, d->w, d->h, out, stride); if (!alpha) goto done; }
    {
        int chh = (d->h + 1) >> 1;
        for (int y = 0; y < d->h; y++) {
            int k = (y + 1) >> 1, is_top = y & 1;                        /* odd rows are the upper output of the pair (k-1, k), even rows the lower */
            int tk = k > 0 ? k - 1 : 0, ck = k < chh ? k : chh - 1;
            if (y == 0) { tk = 0; ck = 0; }
            const uint8_t *yr = d->y + (size_t)y * (size_t)d->ys;
            const uint8_t *tu = d->u + (size_t)tk * (size_t)d->uvs, *tv = d->v + (size_t)tk * (size_t)d->uvs;
            const uint8_t *cu = d->u + (size_t)ck * (size_t)d->uvs, *cv = d->v + (size_t)ck * (size_t)d->uvs;
            uint32_t *dst = out + (size_t)y * (size_t)stride;
            for (int x = 0; x < d->w; x++)
                dst[x] = yuv_px(yr[x], up_chroma(tu, cu, x, d->w, is_top || y == 0), up_chroma(tv, cv, x, d->w, is_top || y == 0), alpha ? alpha[(size_t)y * (size_t)d->w + (size_t)x] : 255);
        }
    }
    rc = 0;
done:
    if (rc && w.ar.oom) rc = -NTOS_ENOMEM;
    return rc;
}

/* ---- the public entry points -------------------------------------------------------------------------------------------- */
/* Work memory: the VP8L code groups, transforms and a pixel copy, or the VP8 frame planes (plus the alpha stream's tables). An estimate from the size, never
 * more than WEBP_WORK_MAX; a file that needs more than that is refused with -NTOS_ENOMEM when it is decoded. */
static size_t lossless_work(uint64_t wh)
{
    uint64_t g = wh / 16 + 1, ng = g < 1024 ? g : 1024;
    return (size_t)(98304 + 4 * wh + g * 68 + ng * 9728);
}

int ntos_webp_info(const uint8_t *d, size_t n, struct ntos_image_info *i)
{
    struct wp p;
    int r = parse(d, n, &p);
    if (r) return r;
    uint64_t wh = (uint64_t)p.w * (uint64_t)p.h, mbs = (uint64_t)((p.w + 15) >> 4) * (uint64_t)((p.h + 15) >> 4), need;
    if (p.vp8l) need = lossless_work(wh);
    else {
        need = sizeof(struct vp8) + 400 * mbs + 4096 + 16 * (uint64_t)((p.w + 15) >> 4);
        if (p.alph) need += wh + lossless_work(wh);
    }
    i->format = NTOS_IMG_WEBP;
    i->width = p.w; i->height = p.h;
    i->has_alpha = p.alph != 0 || (p.vp8l && (rd32(p.vp8l + 1) >> 28 & 1));
    i->work_size = (uint32_t)(need > WEBP_WORK_MAX ? WEBP_WORK_MAX : need);
    return 0;
}

int ntos_webp_decode(const uint8_t *d, size_t n, uint32_t *out, int stride, void *work, size_t ws)
{
    struct wp p;
    int r = parse(d, n, &p);
    if (r) return r;
    if (p.vp8l) return vp8l_decode(work, ws, p.vp8l, p.vp8l_n, out, stride);
    return vp8_decode(work, ws, p.vp8, p.vp8_n, p.alph, p.alph_n, out, stride);
}
