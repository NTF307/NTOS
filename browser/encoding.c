/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "encoding.h"
#include "../gui/image/inflate.h"
#include <string.h>

int b_encoding_parse(const char *v)
{
    if (!v) return B_ENC_IDENTITY;
    while (b_isspace((unsigned char)*v)) v++;
    if (!*v || b_streq_ci(v, "identity")) return B_ENC_IDENTITY;
    if (b_strneq_ci(v, "gzip", 4) || b_strneq_ci(v, "x-gzip", 6)) return B_ENC_GZIP;
    if (b_strneq_ci(v, "deflate", 7)) return B_ENC_DEFLATE;
    return B_ENC_UNKNOWN;
}

uint32_t b_crc32(uint32_t crc, const uint8_t *p, size_t n)
{
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

uint32_t b_adler32(uint32_t adler, const uint8_t *p, size_t n)
{
    uint32_t a = adler & 0xFFFF, b = adler >> 16;
    while (n) {
        size_t k = n < 5552 ? n : 5552;
        n -= k;
        while (k--) { a += *p++; b += a; }
        a %= 65521; b %= 65521;
    }
    return b << 16 | a;
}

struct sinkctx { const struct b_mem *mem; uint8_t *buf; size_t n, cap, max; int err; };

static int sink(void *ctx, const uint8_t *p, uint32_t n)
{
    struct sinkctx *s = ctx;
    if (s->n + n > s->max) { s->err = B_ENC_TOO_BIG; return 1; }
    if (s->n + n + 1 > s->cap) {
        size_t nc = s->cap ? s->cap : 4096;
        while (nc < s->n + n + 1) nc *= 2;
        uint8_t *nb = s->mem->alloc(s->mem->ctx, nc);
        if (!nb) { s->err = B_ENC_NOMEM; return 1; }
        if (s->n) memcpy(nb, s->buf, s->n);
        if (s->buf) s->mem->free(s->mem->ctx, s->buf);
        s->buf = nb; s->cap = nc;
    }
    memcpy(s->buf + s->n, p, n);
    s->n += n;
    return 0;
}

static uint32_t le32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* Offset of the deflate data inside a gzip member, or 0 on a bad header. */
static size_t gzip_header(const uint8_t *p, size_t n)
{
    if (n < 18 || p[0] != 0x1F || p[1] != 0x8B || p[2] != 8) return 0;
    unsigned flg = p[3];
    if (flg & 0xE0) return 0;
    size_t i = 10;
    if (flg & 4) { if (i + 2 > n) return 0; i += 2 + (p[i] | (size_t)p[i + 1] << 8); }
    if (flg & 8) { while (i < n && p[i]) i++; i++; }
    if (flg & 16) { while (i < n && p[i]) i++; i++; }
    if (flg & 2) i += 2;
    return i < n ? i : 0;
}

int b_decode_body(const struct b_mem *mem, const uint8_t *in, size_t n, int enc, size_t max_out, uint8_t **out, size_t *outn)
{
    struct sinkctx s;
    memset(&s, 0, sizeof s);
    s.mem = mem; s.max = max_out ? max_out : (size_t)16 << 20;
    *out = 0; *outn = 0;
    if (enc == B_ENC_IDENTITY || enc == B_ENC_UNKNOWN) {
        if (n > s.max) return B_ENC_TOO_BIG;
        uint8_t *b = mem->alloc(mem->ctx, n + 1);
        if (!b) return B_ENC_NOMEM;
        if (n) memcpy(b, in, n);
        b[n] = 0;
        *out = b; *outn = n;
        return B_ENC_OK;
    }
    size_t off = 0, trailer = 0;
    int zlib = 0;
    if (enc == B_ENC_GZIP) {
        off = gzip_header(in, n);
        if (!off || off + 8 > n) return B_ENC_CORRUPT;
    } else if (n >= 2 && (in[0] & 15) == 8 && (in[0] >> 4) <= 7 && ((in[0] << 8 | in[1]) % 31) == 0) {
        zlib = 1; off = 2;                                  /* zlib header; anything else is taken as raw deflate */
    }
    (void)trailer;
    struct ntos_inflate *z = mem->alloc(mem->ctx, sizeof *z);
    if (!z) return B_ENC_NOMEM;
    ntos_inflate_init(z, in + off, n - off, 0, sink, &s);
    int r = ntos_inflate(z);
    const uint8_t *rest = z->p;
    size_t restn = (size_t)(z->end - z->p);
    mem->free(mem->ctx, z);
    int rc = B_ENC_OK;
    if (s.err) rc = s.err;
    else if (r < 0) rc = B_ENC_CORRUPT;
    else if (enc == B_ENC_GZIP) {
        if (restn < 8 || b_crc32(0, s.buf ? s.buf : (const uint8_t *)"", s.n) != le32(rest) || (uint32_t)s.n != le32(rest + 4)) rc = B_ENC_CORRUPT;
    } else if (zlib) {
        if (restn < 4 || b_adler32(1, s.buf ? s.buf : (const uint8_t *)"", s.n) != (uint32_t)(rest[0] << 24 | rest[1] << 16 | rest[2] << 8 | rest[3])) rc = B_ENC_CORRUPT;
    }
    if (rc != B_ENC_OK) { if (s.buf) mem->free(mem->ctx, s.buf); return rc; }
    if (!s.buf) {
        s.buf = mem->alloc(mem->ctx, 1);
        if (!s.buf) return B_ENC_NOMEM;
    }
    s.buf[s.n] = 0;
    *out = s.buf; *outn = s.n;
    return B_ENC_OK;
}
