/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Freestanding LZMA1 decoder for NTLZ files (see lzma.h). Decodes straight into
 * a flat output buffer that holds the whole result, so the output itself is the
 * dictionary. Written from the LZMA format description; no allocation and no libc. */
#include "lzma.h"

typedef uint16_t prob;

#define PROB_INIT 1024u                     /* 1 << 11 / 2 */

struct lendec { prob choice, choice2, low[16][8], mid[16][8], high[256]; };

struct model {                               /* all members are prob: initialised as one array */
    prob is_match[12 << 4], is_rep[12], is_rep_g0[12], is_rep_g1[12], is_rep_g2[12], is_rep0_long[12 << 4];
    prob pos_slot[4][64], pos_dec[114], align[16];
    struct lendec len, rep_len;
    prob lit[];                              /* 0x300 << (lc + lp) */
};
_Static_assert(sizeof(struct model) == 1846 * sizeof(prob), "model layout must match the LZMA probability count");

struct rc {
    const uint8_t *p, *end;
    uint32_t range, code;
    int err;
};

static inline uint32_t rc_byte(struct rc *r)
{
    if (r->p >= r->end) { r->err = 1; return 0; }
    return *r->p++;
}

static inline void rc_norm(struct rc *r)
{
    if (r->range < (1u << 24)) {
        r->range <<= 8;
        r->code = (r->code << 8) | rc_byte(r);
    }
}

static unsigned rc_bit(struct rc *r, prob *p)
{
    uint32_t bound = (r->range >> 11) * *p;
    unsigned b;
    if (r->code < bound) {
        *p = (prob)(*p + ((2048u - *p) >> 5));
        r->range = bound;
        b = 0;
    } else {
        *p = (prob)(*p - (*p >> 5));
        r->code -= bound;
        r->range -= bound;
        b = 1;
    }
    rc_norm(r);
    return b;
}

static uint32_t rc_direct(struct rc *r, unsigned n)
{
    uint32_t res = 0;
    while (n--) {
        r->range >>= 1;
        r->code -= r->range;
        uint32_t t = 0u - (r->code >> 31);  /* all ones if code went "negative" */
        r->code += r->range & t;
        if (r->code == r->range) r->err = 1;
        rc_norm(r);
        res = (res << 1) + t + 1;
    }
    return res;
}

static unsigned tree(struct rc *r, prob *p, unsigned bits)
{
    unsigned m = 1;
    for (unsigned i = 0; i < bits; i++) m = (m << 1) + rc_bit(r, &p[m]);
    return m - (1u << bits);
}

static unsigned tree_rev(struct rc *r, prob *p, unsigned bits)
{
    unsigned m = 1, sym = 0;
    for (unsigned i = 0; i < bits; i++) {
        unsigned b = rc_bit(r, &p[m]);
        m = (m << 1) + b;
        sym |= b << i;
    }
    return sym;
}

static unsigned len_decode(struct rc *r, struct lendec *d, unsigned pos_state)
{
    if (!rc_bit(r, &d->choice)) return tree(r, d->low[pos_state], 3);
    if (!rc_bit(r, &d->choice2)) return 8 + tree(r, d->mid[pos_state], 3);
    return 16 + tree(r, d->high, 8);
}

static uint32_t dist_decode(struct rc *r, struct model *m, unsigned len)
{
    unsigned slot = tree(r, m->pos_slot[len < 3 ? len : 3], 6);
    if (slot < 4) return slot;
    unsigned nbits = (slot >> 1) - 1;
    uint32_t dist = (2u | (slot & 1)) << nbits;
    if (slot < 14) return dist + tree_rev(r, m->pos_dec + dist - slot, nbits);
    dist += rc_direct(r, nbits - 4) << 4;
    return dist + tree_rev(r, m->align, 4);
}

static uint32_t rd32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int ntlz_probe(const void *buf, uint64_t size, uint64_t *unpacked)
{
    const uint8_t *h = buf;
    if (size < NTLZ_HEADER_SIZE || h[0] != 'N' || h[1] != 'T' || h[2] != 'L' || h[3] != 'Z') return 0;
    unsigned d = h[4], lc = d % 9, lp = (d / 9) % 5;
    if (d >= 9 * 5 * 5 || lc + lp > 4 || h[5] != 0) return 0;
    if (rd32(h + 12) > size - NTLZ_HEADER_SIZE) return 0;
    *unpacked = rd32(h + 16) | (uint64_t)rd32(h + 20) << 32;
    return 1;
}

int ntlz_decode(const void *in, uint64_t in_size, void *outv, uint64_t out_size, void *work)
{
    uint64_t total;
    if (!ntlz_probe(in, in_size, &total) || total > out_size) return -1;
    const uint8_t *h = in;
    unsigned d = h[4], lc = d % 9, lp = (d / 9) % 5, pb = d / 45;
    uint8_t *out = outv;
    struct model *m = work;
    prob *all = work;
    for (uint32_t i = 0, n = 1846 + (0x300u << (lc + lp)); i < n; i++) all[i] = PROB_INIT;

    struct rc r = { h + NTLZ_HEADER_SIZE, h + NTLZ_HEADER_SIZE + rd32(h + 12), 0xFFFFFFFFu, 0, 0 };
    if (rc_byte(&r) != 0) return -1;         /* the first stream byte is always 0 */
    for (int i = 0; i < 4; i++) r.code = (r.code << 8) | rc_byte(&r);

    uint32_t rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;
    unsigned state = 0;
    uint64_t pos = 0;
    const uint32_t pb_mask = (1u << pb) - 1, lp_mask = (1u << lp) - 1;
    while (pos < total) {
        if (r.err) return -1;
        unsigned ps = (unsigned)pos & pb_mask;
        if (!rc_bit(&r, &m->is_match[(state << 4) + ps])) {            /* literal */
            unsigned prev = pos ? out[pos - 1] : 0;
            prob *lp_probs = m->lit + 0x300u * (((((unsigned)pos & lp_mask) << lc) + (prev >> (8 - lc))));
            unsigned sym = 1;
            if (state >= 7) {                                           /* after a match: use the match byte */
                unsigned mb = out[pos - rep0 - 1];
                do {
                    unsigned mbit = (mb >> 7) & 1;
                    mb <<= 1;
                    unsigned b = rc_bit(&r, &lp_probs[((1 + mbit) << 8) + sym]);
                    sym = (sym << 1) | b;
                    if (mbit != b) break;
                } while (sym < 0x100);
            }
            while (sym < 0x100) sym = (sym << 1) | rc_bit(&r, &lp_probs[sym]);
            out[pos++] = (uint8_t)sym;
            state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
            continue;
        }
        unsigned len;
        if (rc_bit(&r, &m->is_rep[state])) {
            if (!pos) return -1;
            if (!rc_bit(&r, &m->is_rep_g0[state])) {
                if (!rc_bit(&r, &m->is_rep0_long[(state << 4) + ps])) {    /* short rep: one byte */
                    state = state < 7 ? 9 : 11;
                    out[pos] = out[pos - rep0 - 1];
                    pos++;
                    continue;
                }
            } else {
                uint32_t dist;
                if (!rc_bit(&r, &m->is_rep_g1[state])) dist = rep1;
                else {
                    if (!rc_bit(&r, &m->is_rep_g2[state])) dist = rep2;
                    else { dist = rep3; rep3 = rep2; }
                    rep2 = rep1;
                }
                rep1 = rep0;
                rep0 = dist;
            }
            len = len_decode(&r, &m->rep_len, ps);
            state = state < 7 ? 8 : 11;
        } else {
            rep3 = rep2; rep2 = rep1; rep1 = rep0;
            len = len_decode(&r, &m->len, ps);
            state = state < 7 ? 7 : 10;
            rep0 = dist_decode(&r, m, len);
            if (rep0 == 0xFFFFFFFFu) break;                             /* end marker */
            if (rep0 >= pos) return -1;
        }
        len += 2;
        if (len > total - pos) return -1;
        for (const uint8_t *s = out + pos - rep0 - 1; len--; ) out[pos++] = *s++;
    }
    return (pos == total && !r.err) ? 0 : -1;
}
