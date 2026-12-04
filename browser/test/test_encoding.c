/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../encoding.h"

extern const char *bt_fixdir;

static uint8_t *slurp(const char *name, size_t *n)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", bt_fixdir, name);
    FILE *f = fopen(path, "rb");
    if (!f) { *n = 0; return 0; }
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)l + 1);
    *n = fread(b, 1, (size_t)l, f);
    fclose(f);
    return b;
}

/* allocator that fails after a number of calls */
static int fail_after;
static void *fa_alloc(void *c, size_t n) { (void)c; if (fail_after-- <= 0) return 0; return malloc(n); }
static void fa_free(void *c, void *p) { (void)c; free(p); }

static void roundtrip(const char *name, const char *ext, int enc)
{
    char fn[128];
    size_t rn, cn, on;
    uint8_t *raw, *comp, *out;
    snprintf(fn, sizeof fn, "%s.raw", name);
    raw = slurp(fn, &rn);
    snprintf(fn, sizeof fn, "%s.%s", name, ext);
    comp = slurp(fn, &cn);
    CHECK(raw && comp);
    if (!raw || !comp) { free(raw); free(comp); return; }
    int r = b_decode_body(&bt_mem, comp, cn, enc, 0, &out, &on);
    if (r != B_ENC_OK || on != rn || memcmp(out, raw, rn)) { printf("   fixture %s\n", fn); }
    CHECK(r == B_ENC_OK && on == rn && out && !memcmp(out, raw, rn) && out[on] == 0);
    if (r == B_ENC_OK) free(out);
    free(raw); free(comp);
}

void test_encoding(void)
{
    static const char *names[] = { "empty", "hello", "text", "rand", "zeros" };
    CHECK(bt_fixdir != 0);
    if (!bt_fixdir) return;

    CHECK(b_crc32(0, (const uint8_t *)"123456789", 9) == 0xCBF43926u);
    CHECK(b_adler32(1, (const uint8_t *)"Wikipedia", 9) == 0x11E60398u);
    CHECK(b_encoding_parse("gzip") == B_ENC_GZIP && b_encoding_parse(" X-Gzip") == B_ENC_GZIP && b_encoding_parse("DEFLATE") == B_ENC_DEFLATE);
    CHECK(b_encoding_parse("") == B_ENC_IDENTITY && b_encoding_parse(0) == B_ENC_IDENTITY && b_encoding_parse("identity") == B_ENC_IDENTITY);
    CHECK(b_encoding_parse("br") == B_ENC_UNKNOWN && b_encoding_parse("zstd") == B_ENC_UNKNOWN);

    for (unsigned i = 0; i < sizeof names / sizeof *names; i++) {
        static const char *lv[] = { "l0", "l1", "l6", "l9" };
        for (int k = 0; k < 4; k++) {
            char e[16];
            snprintf(e, sizeof e, "%s.gz", lv[k]);  roundtrip(names[i], e, B_ENC_GZIP);
            snprintf(e, sizeof e, "%s.zz", lv[k]);  roundtrip(names[i], e, B_ENC_DEFLATE);     /* zlib-wrapped deflate */
            snprintf(e, sizeof e, "%s.df", lv[k]);  roundtrip(names[i], e, B_ENC_DEFLATE);     /* raw deflate, as some servers send */
        }
        roundtrip(names[i], "full.gz", B_ENC_GZIP);                                              /* FEXTRA|FNAME|FCOMMENT|FHCRC */
    }

    /* identity copies */
    {
        uint8_t *out; size_t on;
        CHECK(b_decode_body(&bt_mem, (const uint8_t *)"abc", 3, B_ENC_IDENTITY, 0, &out, &on) == 0 && on == 3 && !strcmp((char *)out, "abc"));
        free(out);
        CHECK(b_decode_body(&bt_mem, (const uint8_t *)"abc", 3, B_ENC_IDENTITY, 2, &out, &on) == B_ENC_TOO_BIG);
    }

    /* size limit (decompression bomb) */
    {
        size_t cn, on; uint8_t *out;
        uint8_t *c = slurp("zeros.l9.gz", &cn);
        CHECK(c && cn < 2000);                                                                   /* 300000 zero bytes compress to ~300 B */
        CHECK(b_decode_body(&bt_mem, c, cn, B_ENC_GZIP, 100000, &out, &on) == B_ENC_TOO_BIG && !out);
        CHECK(b_decode_body(&bt_mem, c, cn, B_ENC_GZIP, 300000, &out, &on) == B_ENC_OK);
        free(out);
        free(c);
    }

    /* corruption: truncation at every length near the ends and sampled in the middle, and byte flips */
    {
        size_t cn, on; uint8_t *out;
        uint8_t *c = slurp("text.l6.gz", &cn);
        CHECK(c != 0);
        int bad = 0;
        for (size_t cut = 0; cut < cn; cut += (cut < 64 || cut + 64 > cn) ? 1 : 997) {
            int r = b_decode_body(&bt_mem, c, cut, B_ENC_GZIP, 0, &out, &on);
            if (r == B_ENC_OK) { bad++; free(out); }
        }
        CHECK(bad == 0);                                                                         /* a truncated member never decodes */
        unsigned seed = 99;
        int accepted = 0;
        for (int i = 0; i < 400; i++) {
            seed = seed * 1103515245u + 12345u;
            size_t pos = (seed >> 8) % cn;
            uint8_t save = c[pos];
            c[pos] ^= (uint8_t)(1u << ((seed >> 4) & 7));
            int r = b_decode_body(&bt_mem, c, cn, B_ENC_GZIP, 0, &out, &on);
            if (r == B_ENC_OK) { accepted++; free(out); }
            c[pos] = save;
        }
        CHECK(accepted == 0);                                                                    /* CRC-32 + length catch every flip */
        free(c);
        c = slurp("text.l6.zz", &cn);
        accepted = 0;
        for (int i = 0; i < 400; i++) {
            seed = seed * 1103515245u + 12345u;
            size_t pos = (seed >> 8) % cn;
            uint8_t save = c[pos];
            c[pos] ^= (uint8_t)(1u << ((seed >> 4) & 7));
            int r = b_decode_body(&bt_mem, c, cn, B_ENC_DEFLATE, 0, &out, &on);
            if (r == B_ENC_OK) { accepted++; free(out); }
            c[pos] = save;
        }
        CHECK(accepted == 0);
        free(c);
        /* random garbage must not crash whatever the claimed encoding */
        uint8_t junk[512];
        for (int i = 0; i < 300; i++) {
            for (unsigned k = 0; k < sizeof junk; k++) { seed = seed * 1103515245u + 12345u; junk[k] = (uint8_t)(seed >> 16); }
            if (i & 1) { junk[0] = 0x1F; junk[1] = 0x8B; junk[2] = 8; junk[3] = 0; }
            int r = b_decode_body(&bt_mem, junk, sizeof junk, (i & 2) ? B_ENC_GZIP : B_ENC_DEFLATE, 1 << 20, &out, &on);
            if (r == B_ENC_OK) free(out);
        }
        CHECK(b_decode_body(&bt_mem, (const uint8_t *)"", 0, B_ENC_GZIP, 0, &out, &on) == B_ENC_CORRUPT);
        CHECK(b_decode_body(&bt_mem, (const uint8_t *)"", 0, B_ENC_DEFLATE, 0, &out, &on) == B_ENC_CORRUPT);
    }

    /* allocation failures at every point are reported, not crashed on */
    {
        struct b_mem fm = { 0, fa_alloc, fa_free };
        size_t cn, on; uint8_t *out;
        uint8_t *c = slurp("text.l6.gz", &cn);
        int ok = 0, nomem = 0;
        for (fail_after = 0; fail_after < 12; fail_after++) {
            int saved = fail_after;
            int r = b_decode_body(&fm, c, cn, B_ENC_GZIP, 0, &out, &on);
            fail_after = saved;
            if (r == B_ENC_OK) { ok++; free(out); } else if (r == B_ENC_NOMEM) nomem++;
        }
        CHECK(nomem >= 1 && ok >= 1);
        free(c);
    }
}
