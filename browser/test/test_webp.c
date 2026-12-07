/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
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

/* decodes through the public entry point with a work buffer of the size the header asks for, scaled by num/16 (16 = as asked) */
static int try_decode_w(const uint8_t *d, size_t n, int num, int *rcinfo)
{
    struct ntos_image_info info;
    int r = ntos_image_info(d, n, &info);
    if (rcinfo) *rcinfo = r;
    if (r || (long)info.width * info.height > 400000) return r ? r : -9;
    size_t ws = (size_t)info.work_size * (size_t)num / 16;
    uint32_t *px = malloc((size_t)info.width * (size_t)info.height * 4 + 4);
    uint8_t *work = malloc(ws + 16);
    r = ntos_webp_decode(d, n, px, info.width, work, ws);
    free(work); free(px);
    return r;
}
static int try_decode(const uint8_t *d, size_t n) { return try_decode_w(d, n, 16, 0); }

static void sweeps(const char *name)
{
    size_t n;
    uint8_t *d = slurp(name, "webp", &n);
    CHECK(d != 0);
    if (!d) return;
    int good = try_decode(d, n);
    CHECK(good == 0);
    for (size_t k = 0; k < n; k++) try_decode(d, k);                    /* every truncation: an error, never a crash or an overread (ASan) */
    int bad = 0;
    for (size_t i = 12; i < n; i++)
        for (int b = 0; b < 8; b += 3) {                                            /* bit flips through the whole file */
            d[i] ^= (uint8_t)(1 << b);
            bad += try_decode(d, n) != 0;
            d[i] ^= (uint8_t)(1 << b);
        }
    CHECK(bad > 0);
    /* a work buffer too small for the file: an error each time (0 .. 15/16 of what was asked), never a crash or a write outside the buffer (ASan) */
    for (int k = 0; k < 16; k++) { int r = try_decode_w(d, n, k, 0); CHECK(r == 0 || r == -NTOS_ENOMEM); }
    free(d);
}

static const char *const lossy[] = { "lo_photo", "lo_photo_odd", "lo_photo_q95", "lo_photo_q10", "lo_grad", "lo_flat", "lo_tiny", "lo_alpha", "lo_alpha_q", "lo_filter",
    "lo_simple", "lo_big", 0 };

static int try_into(const uint8_t *d, size_t n, uint32_t *out, int stride, const struct ntos_image_info *ii)
{
    void *wk = malloc(ii->work_size + 16);
    int r = ntos_image_decode(d, n, out, stride, wk, ii->work_size);
    free(wk);
    return r;
}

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
        struct ntos_image_info ii;
        int r = ntos_image_info(d, n, &ii) ? -1 : 0;
        void *wk = malloc(ii.work_size + 16);
        if (r == 0) r = ntos_image_decode(d, n, got, w, wk, ii.work_size);
        free(wk);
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
        struct ntos_image_info ii;
        int ok = ntos_image_info(d, n, &ii) == 0 && ii.format == NTOS_IMG_WEBP && (ww = ii.width, wh = ii.height, 1) && ww == w && wh == h && got && try_into(d, n, got, w, &ii) == 0 && max_diff(got, want, (size_t)w * (size_t)h) == 0;
        if (!ok) printf("   webp vector %s differs from libwebp\n", lossless[i]);
        CHECK(ok);
        /* the same into a buffer with a row gap */
        uint32_t *gap = malloc((size_t)(w + 5) * (size_t)h * 4 + 4);
        int ok2 = gap && try_into(d, n, gap, w + 5, &ii) == 0;
        for (int y = 0; ok2 && y < h; y++) ok2 = max_diff(gap + (size_t)y * (size_t)(w + 5), want + (size_t)y * (size_t)w, (size_t)w) == 0;
        if (!ok2) printf("   webp vector %s differs with a row gap\n", lossless[i]);
        CHECK(ok2);
        free(gap); free(got); free(want); free(d);
    }
    static const char *const sw[] = { "ll_alpha", "ll_pal16", "ll_noise", "ll_text", "ll_photo", "lo_tiny", "lo_photo_odd", "lo_alpha_q", "lo_filter", "lo_simple", 0 };
    for (int i = 0; sw[i]; i++) sweeps(sw[i]);
    /* container errors */
    uint8_t junk[40] = "RIFF\x20\0\0\0WEBPVP8L\x10\0\0\0\x2e";
    struct ntos_image_info ji;
    CHECK(ntos_image_info((const uint8_t *)"RIFF", 4, &ji) != 0 && ntos_image_info(junk, sizeof junk, &ji) == -NTOS_EINVAL);
    uint8_t anim[40] = "RIFF\x20\0\0\0WEBPVP8X\x0a\0\0\0\x02\0\0\0\0\0\0\0\0\0";
    CHECK(ntos_image_info(anim, sizeof anim, &ji) == -NTOS_ENOSYS);
}
