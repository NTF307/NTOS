/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Baseline / extended-sequential Huffman JPEG, 8-bit, 1 or 3 components, any h/v sampling
 * up to 4x4 (nearest chroma upsampling), restart intervals. Progressive: not supported. */
#include <string.h>
#include "image.h"

#define J_ALIGN 8
#define NTOS_ARGB_FULL(r, g, b) ((255u << 24) | (uint32_t)(r) << 16 | (uint32_t)(g) << 8 | (uint32_t)(b))
#define PLANE_MAX 1024     /* 32x32: component sampling up to 4x4 */

struct hufftab {
    uint16_t look[512];            /* (len << 8) | sym for codes of <= 9 bits */
    int32_t  maxcode[18];
    int32_t  valoff[17];
    uint8_t  vals[256];
    uint8_t  ok;
};

struct jcomp { uint8_t id, h, v, tq, td, ta; int dcpred; };

struct jdec {
    const uint8_t *p, *end;
    uint32_t bits;
    int nbits, hit, fake, err;
    int w, h, ncomp, hmax, vmax, restart, adobe, transform, have_sof, rgb_ids;
    struct jcomp c[3];
    uint16_t q[4][64];
    struct hufftab dc[4], ac[4];
    uint8_t plane[3][PLANE_MAX];
};

static const uint8_t zz[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };

static unsigned be16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }

/* ---------------- bit reader ---------------- */
static void fill(struct jdec *d)
{
    while (d->nbits <= 24) {
        unsigned b = 0;
        if (!d->hit && d->p < d->end) {
            b = *d->p;
            if (b == 0xFF) {
                while (d->p + 1 < d->end && d->p[1] == 0xFF) d->p++;   /* fill bytes */
                if (d->p + 1 >= d->end) { b = 0; d->hit = 1; }
                else if (d->p[1] == 0) { d->p += 2; }
                else { b = 0; d->hit = 1; }
            } else d->p++;
        } else {
            d->hit = 1;
            if (++d->fake > 64) d->err = 1;
        }
        d->bits |= b << (24 - d->nbits);
        d->nbits += 8;
    }
}

static unsigned getbits(struct jdec *d, int n)
{
    if (!n) return 0;
    fill(d);
    unsigned v = d->bits >> (32 - n);
    d->bits <<= n; d->nbits -= n;
    return v;
}

static int extend(int v, int t) { return v < (1 << (t - 1)) ? v - (1 << t) + 1 : v; }

static void huff_build(struct hufftab *t, const uint8_t *counts, const uint8_t *vals, int nv)
{
    memset(t->look, 0, sizeof t->look);
    memcpy(t->vals, vals, (size_t)nv);
    int code = 0, k = 0;
    for (int len = 1; len <= 16; len++) {
        t->valoff[len] = k - code;
        for (int i = 0; i < counts[len - 1]; i++, k++, code++) {
            if (len <= 9) {
                int sh = 9 - len, base = code << sh;
                for (int j = 0; j < (1 << sh) && base + j < 512; j++)
                    t->look[base + j] = (uint16_t)(len << 8 | t->vals[k]);
            }
        }
        t->maxcode[len] = counts[len - 1] ? code - 1 : -1;
        code <<= 1;
    }
    t->maxcode[17] = INT32_MAX;
    t->ok = 1;
}

static int hdecode(struct jdec *d, const struct hufftab *t)
{
    fill(d);
    unsigned e = t->look[d->bits >> 23];
    if (e) {
        int len = (int)(e >> 8);
        d->bits <<= len; d->nbits -= len;
        return (int)(e & 255);
    }
    for (int len = 10; len <= 16; len++) {
        int c = (int)(d->bits >> (32 - len));
        if (c <= t->maxcode[len]) {
            d->bits <<= len; d->nbits -= len;
            return t->vals[t->valoff[len] + c];
        }
    }
    d->err = 1;
    return 0;
}

/* ---------------- IDCT (jidctint-style, 12-bit constants) ---------------- */
#define FSH(x) ((x) * 4096)
#define IDCT_1D(s0, s1, s2, s3, s4, s5, s6, s7)                                   \
    int t0, t1, t2, t3, p1, p2, p3, p4, p5, x0, x1, x2, x3;                       \
    p2 = s2; p3 = s6;                                                             \
    p1 = (p2 + p3) * 2217;                                                        \
    t2 = p1 + p3 * -7568;                                                         \
    t3 = p1 + p2 * 3135;                                                          \
    p2 = s0; p3 = s4;                                                             \
    t0 = FSH(p2 + p3);                                                            \
    t1 = FSH(p2 - p3);                                                            \
    x0 = t0 + t3; x3 = t0 - t3; x1 = t1 + t2; x2 = t1 - t2;                       \
    t0 = s7; t1 = s5; t2 = s3; t3 = s1;                                           \
    p3 = t0 + t2; p4 = t1 + t3; p1 = t0 + t3; p2 = t1 + t2;                       \
    p5 = (p3 + p4) * 4816;                                                        \
    t0 = t0 * 1223; t1 = t1 * 8410; t2 = t2 * 12586; t3 = t3 * 6149;              \
    p1 = p5 + p1 * -3686; p2 = p5 + p2 * -10498;                                  \
    p3 = p3 * -8035; p4 = p4 * -1598;                                             \
    t3 += p1 + p4; t2 += p2 + p3; t1 += p2 + p4; t0 += p1 + p3;

static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

static void idct(uint8_t *out, int stride, const int16_t *dd)
{
    int val[64], *v = val;
    const int16_t *c = dd;
    for (int i = 0; i < 8; i++, c++, v++) {
        if (!c[8] && !c[16] && !c[24] && !c[32] && !c[40] && !c[48] && !c[56]) {
            int dcterm = c[0] * 4;
            for (int k = 0; k < 64; k += 8) v[k] = dcterm;
        } else {
            IDCT_1D(c[0], c[8], c[16], c[24], c[32], c[40], c[48], c[56])
            x0 += 512; x1 += 512; x2 += 512; x3 += 512;
            v[0] = (x0 + t3) >> 10; v[56] = (x0 - t3) >> 10;
            v[8] = (x1 + t2) >> 10; v[48] = (x1 - t2) >> 10;
            v[16] = (x2 + t1) >> 10; v[40] = (x2 - t1) >> 10;
            v[24] = (x3 + t0) >> 10; v[32] = (x3 - t0) >> 10;
        }
    }
    v = val;
    for (int i = 0; i < 8; i++, v += 8, out += stride) {
        IDCT_1D(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7])
        x0 += 65536 + (128 << 17); x1 += 65536 + (128 << 17);
        x2 += 65536 + (128 << 17); x3 += 65536 + (128 << 17);
        out[0] = clamp8((x0 + t3) >> 17); out[7] = clamp8((x0 - t3) >> 17);
        out[1] = clamp8((x1 + t2) >> 17); out[6] = clamp8((x1 - t2) >> 17);
        out[2] = clamp8((x2 + t1) >> 17); out[5] = clamp8((x2 - t1) >> 17);
        out[3] = clamp8((x3 + t0) >> 17); out[4] = clamp8((x3 - t0) >> 17);
    }
}

static void decode_block(struct jdec *d, struct jcomp *c, int16_t *co, uint8_t *dst, int stride)
{
    memset(co, 0, 64 * sizeof *co);
    const uint16_t *q = d->q[c->tq];
    int t = hdecode(d, &d->dc[c->td]);
    if (t > 11) { d->err = 1; return; }
    int diff = t ? extend((int)getbits(d, t), t) : 0;
    c->dcpred += diff;
    co[0] = (int16_t)(c->dcpred * q[0]);
    for (int k = 1; k < 64 && !d->err; ) {
        int rs = hdecode(d, &d->ac[c->ta]), r = rs >> 4, s = rs & 15;
        if (!s) {
            if (r != 15) break;
            k += 16; continue;
        }
        k += r;
        if (k > 63 || s > 10) { d->err = 1; return; }
        co[zz[k]] = (int16_t)(extend((int)getbits(d, s), s) * q[k]);
        k++;
    }
    idct(dst, stride, co);
}

/* ---------------- marker parsing ---------------- */
/* Parse headers from p (just after SOI). Returns 0 and leaves d->p at entropy data when
 * `stop_at_sof` is 0 and SOS was reached; for info, stops after SOF. */
static int parse(struct jdec *d, int stop_at_sof)
{
    for (;;) {
        while (d->p < d->end && *d->p != 0xFF) d->p++;
        while (d->p < d->end && *d->p == 0xFF) d->p++;
        if (d->p >= d->end) return -NTOS_EINVAL;
        int m = *d->p++;
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7) || m == 0) continue;
        if (m == 0xD9) return -NTOS_EINVAL;
        if (d->end - d->p < 2) return -NTOS_EINVAL;
        unsigned len = be16(d->p);
        if (len < 2 || (size_t)(d->end - d->p) < len) return -NTOS_EINVAL;
        const uint8_t *s = d->p + 2, *se = d->p + len;
        d->p += len;
        switch (m) {
        case 0xC0: case 0xC1: {
            if (se - s < 6 || s[0] != 8) return -NTOS_ENOSYS;
            d->h = (int)be16(s + 1); d->w = (int)be16(s + 3); d->ncomp = s[5];
            if (d->w < 1 || d->h < 1 || d->w > NTOS_IMAGE_MAX_DIM || d->h > NTOS_IMAGE_MAX_DIM) return -NTOS_EINVAL;
            if (d->ncomp != 1 && d->ncomp != 3) return d->ncomp == 4 ? -NTOS_ENOSYS : -NTOS_EINVAL;
            if (se - s < 6 + 3 * d->ncomp) return -NTOS_EINVAL;
            d->hmax = d->vmax = 1;
            for (int i = 0; i < d->ncomp; i++) {
                struct jcomp *c = &d->c[i];
                c->id = s[6 + i * 3]; c->h = s[7 + i * 3] >> 4; c->v = s[7 + i * 3] & 15; c->tq = s[8 + i * 3];
                if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4 || c->tq > 3) return -NTOS_EINVAL;
                if (c->h > d->hmax) d->hmax = c->h;
                if (c->v > d->vmax) d->vmax = c->v;
            }
            if (d->ncomp == 1) { d->c[0].h = d->c[0].v = 1; d->hmax = d->vmax = 1; }
            for (int i = 0; i < d->ncomp; i++)
                if (d->hmax % d->c[i].h || d->vmax % d->c[i].v) return -NTOS_ENOSYS;
            d->rgb_ids = d->ncomp == 3 && d->c[0].id == 'R' && d->c[1].id == 'G' && d->c[2].id == 'B';
            d->have_sof = 1;
            if (stop_at_sof) return 0;
            break;
        }
        case 0xC2: case 0xC3: case 0xC5: case 0xC6: case 0xC7: case 0xC9: case 0xCA: case 0xCB:
        case 0xCD: case 0xCE: case 0xCF:
            return -NTOS_ENOSYS;                      /* progressive / lossless / arithmetic */
        case 0xDB:
            while (s < se) {
                int pq = *s >> 4, tq = *s & 15;
                s++;
                if (tq > 3 || se - s < (pq ? 128 : 64)) return -NTOS_EINVAL;
                for (int i = 0; i < 64; i++) { d->q[tq][i] = pq ? (uint16_t)be16(s) : *s; s += pq ? 2 : 1; }
            }
            break;
        case 0xC4:
            while (se - s >= 17) {
                int tc = *s >> 4, th = *s & 15, n = 0;
                if (tc > 1 || th > 3) return -NTOS_EINVAL;
                for (int i = 0; i < 16; i++) n += s[1 + i];
                if (n > 256 || se - s < 17 + n) return -NTOS_EINVAL;
                huff_build(tc ? &d->ac[th] : &d->dc[th], s + 1, s + 17, n);
                s += 17 + n;
            }
            break;
        case 0xDD:
            if (se - s >= 2) d->restart = (int)be16(s);
            break;
        case 0xEE:
            if (se - s >= 12 && !memcmp(s, "Adobe", 5)) { d->adobe = 1; d->transform = s[11]; }
            break;
        case 0xDA: {
            if (!d->have_sof || se - s < 1 || s[0] != d->ncomp || se - s < 1 + 2 * d->ncomp + 3)
                return d->have_sof && se - s >= 1 && s[0] != d->ncomp ? -NTOS_ENOSYS : -NTOS_EINVAL;
            for (int i = 0; i < d->ncomp; i++) {
                int id = s[1 + 2 * i], tt = s[2 + 2 * i], k;
                for (k = 0; k < d->ncomp && d->c[k].id != id; k++) ;
                if (k == d->ncomp || (tt >> 4) > 3 || (tt & 15) > 3) return -NTOS_EINVAL;
                d->c[k].td = tt >> 4; d->c[k].ta = tt & 15;
                if (!d->dc[d->c[k].td].ok || !d->ac[d->c[k].ta].ok) return -NTOS_EINVAL;
            }
            return 0;
        }
        default: break;                               /* APPn, COM, ... */
        }
    }
}

int ntos_jpeg_info(const uint8_t *data, size_t n, struct ntos_image_info *i)
{
    const uint8_t *p = data + 2, *e = data + n;
    for (;;) {
        while (p < e && *p != 0xFF) p++;
        while (p < e && *p == 0xFF) p++;
        if (p >= e) return -NTOS_EINVAL;
        int m = *p++;
        if (m == 0xD8 || m == 0x01 || m == 0 || (m >= 0xD0 && m <= 0xD7)) continue;
        if (m == 0xD9 || m == 0xDA) return -NTOS_EINVAL;
        if (e - p < 2) return -NTOS_EINVAL;
        unsigned len = be16(p);
        if (len < 2 || (size_t)(e - p) < len) return -NTOS_EINVAL;
        if (m == 0xC0 || m == 0xC1) {
            if (len < 8 + 3 || p[2] != 8) return -NTOS_ENOSYS;
            int h = (int)be16(p + 3), w = (int)be16(p + 5), nc = p[7];
            if (w < 1 || h < 1 || w > NTOS_IMAGE_MAX_DIM || h > NTOS_IMAGE_MAX_DIM) return -NTOS_EINVAL;
            if (nc != 1 && nc != 3) return nc == 4 ? -NTOS_ENOSYS : -NTOS_EINVAL;
            i->format = NTOS_IMG_JPEG; i->width = w; i->height = h; i->has_alpha = 0;
            i->work_size = (uint32_t)(sizeof(struct jdec) + J_ALIGN);
            return 0;
        }
        if ((m >= 0xC2 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC)) return -NTOS_ENOSYS;
        p += len;
    }
}

int ntos_jpeg_decode(const uint8_t *data, size_t n, uint32_t *out, int stride, void *work, size_t ws)
{
    uintptr_t a = ((uintptr_t)work + J_ALIGN - 1) & ~(uintptr_t)(J_ALIGN - 1);
    if (ws < sizeof(struct jdec) + (a - (uintptr_t)work)) return -NTOS_ENOMEM;
    struct jdec *d = (struct jdec *)a;
    memset(d, 0, sizeof *d);
    d->p = data + 2; d->end = data + n;
    int r = parse(d, 0);
    if (r) return r;
    int mw = d->hmax * 8, mh = d->vmax * 8;
    int mcux = (d->w + mw - 1) / mw, mcuy = (d->h + mh - 1) / mh;
    int ycc = d->ncomp == 3 && !d->rgb_ids && !(d->adobe && d->transform == 0);
    int16_t co[64];
    int cnt = 0;
    for (int my = 0; my < mcuy; my++)
        for (int mx = 0; mx < mcux; mx++, cnt++) {
            if (d->restart && cnt && cnt % d->restart == 0) {
                d->bits = 0; d->nbits = 0; d->hit = 0; d->fake = 0;
                while (d->p + 1 < d->end && !(d->p[0] == 0xFF && d->p[1] >= 0xD0 && d->p[1] <= 0xD7)) d->p++;
                if (d->p + 1 >= d->end) return -NTOS_EINVAL;
                d->p += 2;
                for (int i = 0; i < d->ncomp; i++) d->c[i].dcpred = 0;
            }
            for (int ci = 0; ci < d->ncomp; ci++) {
                struct jcomp *c = &d->c[ci];
                int pstride = c->h * 8;
                for (int by = 0; by < c->v; by++)
                    for (int bx = 0; bx < c->h; bx++)
                        decode_block(d, c, co, d->plane[ci] + by * 8 * pstride + bx * 8, pstride);
                if (d->err) return -NTOS_EINVAL;
            }
            int x0 = mx * mw, y0 = my * mh;
            int pw = x0 + mw > d->w ? d->w - x0 : mw, ph = y0 + mh > d->h ? d->h - y0 : mh;
            for (int py = 0; py < ph; py++) {
                uint32_t *o = out + (size_t)(y0 + py) * stride + x0;
                const uint8_t *row[3];
                for (int ci = 0; ci < d->ncomp; ci++)
                    row[ci] = d->plane[ci] + (py * d->c[ci].v / d->vmax) * (d->c[ci].h * 8);
                for (int px = 0; px < pw; px++) {
                    int y = row[0][px * d->c[0].h / d->hmax];
                    if (d->ncomp == 1) { o[px] = NTOS_ARGB_FULL(y, y, y); continue; }
                    int u = row[1][px * d->c[1].h / d->hmax], v = row[2][px * d->c[2].h / d->hmax];
                    if (!ycc) { o[px] = NTOS_ARGB_FULL(y, u, v); continue; }
                    u -= 128; v -= 128;
                    int rr = y + ((91881 * v + 32768) >> 16);
                    int g = y - ((22554 * u + 46802 * v + 32768) >> 16);
                    int b = y + ((116130 * u + 32768) >> 16);
                    o[px] = NTOS_ARGB_FULL(clamp8(rr), clamp8(g), clamp8(b));
                }
            }
        }
    return 0;
}
