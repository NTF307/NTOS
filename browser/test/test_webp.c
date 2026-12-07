/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../webp.h"
#include "../../gui/image/image.h"
#include <stdio.h>
#include <string.h>

extern const char *bt_testdir;

static uint8_t *slurp(const char *name, const char *ext, size_t *n)
{
    char path[640];
    snprintf(path, sizeof path, "%s/../../host/testdata/webp/%s.%s", bt_testdir ? bt_testdir : ".", name, ext);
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

/* Decodes name.png with the PNG decoder: what libwebp made of name.webp. */
static uint32_t *want_png(const char *name, int *w, int *h)
{
    size_t n;
    uint8_t *d = slurp(name, "png", &n);
    struct ntos_image_info info;
    uint32_t *px = 0;
    if (d && ntos_image_info(d, n, &info) == 0) {
        void *work = malloc(info.work_size ? info.work_size : 1);
        px = malloc((size_t)info.width * (size_t)info.height * 4);
        if (!px || !work || ntos_image_decode(d, n, px, info.width, work, info.work_size)) { free(px); px = 0; }
        free(work);
        *w = info.width; *h = info.height;
    }
    free(d);
    return px;
}

/* the largest difference of any channel of any pixel (alpha too) */
static int max_diff(const uint32_t *a, const uint32_t *b, size_t n)
{
    int m = 0;
    for (size_t i = 0; i < n; i++)
        for (int s = 0; s < 32; s += 8) { int d = (int)((a[i] >> s) & 255) - (int)((b[i] >> s) & 255); if (d < 0) d = -d; if (d > m) m = d; }
    return m;
}

static const char *const lossless[] = { "ll_grad", "ll_alpha", "ll_pal2", "ll_pal4", "ll_pal16", "ll_pal200", "ll_noise", "ll_size1x1", "ll_size3x2", "ll_size17x5",
    "ll_size100x1", "ll_size1x60", "ll_text", "ll_photo", "ll_photo_q0", "ll_photo_big", 0 };

/* an allocator that fails after a number of calls */
static int fail_after;
static void *fa_alloc(void *c, size_t n) { (void)c; if (fail_after-- <= 0) return 0; return malloc(n); }
static void fa_free(void *c, void *p) { (void)c; free(p); }

/* decodes what the header promises, like the page does (the pixel count capped) */
static int try_decode(const struct b_mem *m, const uint8_t *d, size_t n)
{
    int w, h;
    if (b_webp_info(d, n, &w, &h) != 0 || (long)w * h > 400000) return -9;
    uint32_t *px = malloc((size_t)w * (size_t)h * 4 + 4);
    int r = b_webp_decode(m, d, n, px, w);
    free(px);
    return r;
}

static void sweeps(const char *name)
{
    size_t n;
    uint8_t *d = slurp(name, "webp", &n);
    CHECK(d != 0);
    if (!d) return;
    int good = try_decode(&bt_mem, d, n);
    CHECK(good == 0);
    for (size_t k = 0; k < n; k++) try_decode(&bt_mem, d, k);                    /* every truncation: an error, never a crash or an overread (ASan) */
    int bad = 0;
    for (size_t i = 12; i < n; i++)
        for (int b = 0; b < 8; b += 3) {                                            /* bit flips through the whole file */
            d[i] ^= (uint8_t)(1 << b);
            bad += try_decode(&bt_mem, d, n) != 0;
            d[i] ^= (uint8_t)(1 << b);
        }
    CHECK(bad > 0);
    /* running out of memory at every allocation: an error each time, nothing leaked (the arena frees it all) */
    struct b_mem fm = { 0, fa_alloc, fa_free };
    for (int k = 0; k < 40; k++) { fail_after = k; try_decode(&fm, d, n); }
    free(d);
}

static const char *const lossy[] = { "lo_photo", "lo_photo_odd", "lo_photo_q95", "lo_photo_q10", "lo_grad", "lo_flat", "lo_tiny", "lo_alpha", "lo_alpha_q", "lo_filter",
    "lo_simple", "lo_big", 0 };

void test_webp(void)
{
    for (int i = 0; lossy[i]; i++) {
        size_t n;
        uint8_t *d = slurp(lossy[i], "webp", &n);
        int w = 0, h = 0;
        uint32_t *want = want_png(lossy[i], &w, &h);
        CHECK(d != 0 && want != 0);
        if (!d || !want) { free(d); free(want); continue; }
        uint32_t *got = malloc((size_t)w * (size_t)h * 4 + 4);
        int r = b_webp_decode(&bt_mem, d, n, got, w);
        int md = r == 0 ? max_diff(got, want, (size_t)w * (size_t)h) : -1;
        CHECK(r == 0 && md == 0);
        free(got); free(want); free(d);
    }
    for (int i = 0; lossless[i]; i++) {
        size_t n;
        uint8_t *d = slurp(lossless[i], "webp", &n);
        int w = 0, h = 0, ww = 0, wh = 0;
        uint32_t *want = want_png(lossless[i], &w, &h);
        CHECK(d != 0 && want != 0);
        if (!d || !want) { free(d); free(want); continue; }
        uint32_t *got = malloc((size_t)w * (size_t)h * 4 + 4);
        int ok = b_is_webp(d, n) && b_webp_info(d, n, &ww, &wh) == 0 && ww == w && wh == h && got && b_webp_decode(&bt_mem, d, n, got, w) == 0 && max_diff(got, want, (size_t)w * (size_t)h) == 0;
        if (!ok) printf("   webp vector %s differs from libwebp\n", lossless[i]);
        CHECK(ok);
        /* the same into a buffer with a row gap */
        uint32_t *gap = malloc((size_t)(w + 5) * (size_t)h * 4 + 4);
        int ok2 = gap && b_webp_decode(&bt_mem, d, n, gap, w + 5) == 0;
        for (int y = 0; ok2 && y < h; y++) ok2 = max_diff(gap + (size_t)y * (size_t)(w + 5), want + (size_t)y * (size_t)w, (size_t)w) == 0;
        if (!ok2) printf("   webp vector %s differs with a row gap\n", lossless[i]);
        CHECK(ok2);
        free(gap); free(got); free(want); free(d);
    }
    static const char *const sw[] = { "ll_alpha", "ll_pal16", "ll_noise", "ll_text", "ll_photo", "lo_tiny", "lo_photo_odd", "lo_alpha_q", "lo_filter", "lo_simple", 0 };
    for (int i = 0; sw[i]; i++) sweeps(sw[i]);
    /* container errors */
    uint8_t junk[40] = "RIFF\x20\0\0\0WEBPVP8L\x10\0\0\0\x2e";
    int w, h;
    CHECK(!b_is_webp((const uint8_t *)"RIFF", 4) && b_webp_info(junk, sizeof junk, &w, &h) == B_WEBP_BAD);
    uint8_t anim[40] = "RIFF\x20\0\0\0WEBPVP8X\x0a\0\0\0\x02\0\0\0\0\0\0\0\0\0";
    CHECK(b_webp_info(anim, sizeof anim, &w, &h) == B_WEBP_UNSUPPORTED);
}
