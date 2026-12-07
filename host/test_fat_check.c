/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Host test for fat_check (the read-only fsck, fs/fat/fat.c): a clean volume reports nothing; each kind of damage made directly in the image
 * (lost cluster, cross-link, free cluster / bad mark / out-of-range / loop inside a chain, size mismatch, FAT copies different) is counted as
 * expected; the check never writes (no device write, image unchanged); a failing read at any position gives FAT_EIO with incomplete set, never a hang.
 *   test_fat_check <image>   (a freshly formatted FAT12/16/32 image with 512-byte clusters) */
#define _CRT_SECURE_NO_WARNINGS
#include "../fs/fat/fat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *g_img, *g_pristine; static size_t g_len;
static long g_writes, g_reads, g_fail_r = -1;
static int mio_read(void *c, uint64_t lba, uint32_t n, void *buf)
{
    (void)c;
    if ((lba + n) * 512 > g_len) return -1;
    if (g_fail_r >= 0 && g_reads >= g_fail_r) { g_fail_r = -1; g_reads++; return -1; }
    g_reads++;
    memcpy(buf, g_img + lba * 512, (size_t)n * 512);
    return 0;
}
static int mio_write(void *c, uint64_t lba, uint32_t n, const void *buf)
{
    (void)c;
    if ((lba + n) * 512 > g_len) return -1;
    memcpy(g_img + lba * 512, buf, (size_t)n * 512);
    g_writes += n;
    return 0;
}
static void *mio_alloc(size_t n) { return malloc(n); }
static void mio_free(void *p) { free(p); }
static uint64_t mio_now(void) { return 1767225600ull; }
static const struct fat_io IO = { 0, mio_read, mio_write, mio_alloc, mio_free, 0, mio_now };

static struct fat_vol V;
static int g_pass, g_fail;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL %s:%d: %s" "\x0a", __FILE__, __LINE__, #c); } } while (0)

/* raw FAT edit on both copies (or one) of the pristine-derived image */
static uint32_t fget(int type, uint32_t rsv, uint32_t c)
{
    const uint8_t *f = g_img + (size_t)rsv * 512;
    if (type == 12) { uint32_t o = c + c / 2, v = f[o] | f[o + 1] << 8; return c & 1 ? v >> 4 : v & 0xFFF; }
    if (type == 16) return f[c * 2] | f[c * 2 + 1] << 8;
    return (f[c * 4] | f[c * 4 + 1] << 8 | f[c * 4 + 2] << 16 | (uint32_t)f[c * 4 + 3] << 24) & 0x0FFFFFFF;
}
static void fput1(int type, uint8_t *f, uint32_t c, uint32_t val)
{
    if (type == 12) {
        uint32_t o = c + c / 2;
        if (c & 1) { f[o] = (uint8_t)((f[o] & 0x0F) | (val << 4)); f[o + 1] = (uint8_t)(val >> 4); }
        else { f[o] = (uint8_t)val; f[o + 1] = (uint8_t)((f[o + 1] & 0xF0) | (val >> 8)); }
    } else if (type == 16) { f[c * 2] = (uint8_t)val; f[c * 2 + 1] = (uint8_t)(val >> 8); }
    else { f[c * 4] = (uint8_t)val; f[c * 4 + 1] = (uint8_t)(val >> 8); f[c * 4 + 2] = (uint8_t)(val >> 16); f[c * 4 + 3] = (uint8_t)((f[c * 4 + 3] & 0xF0) | (val >> 24)); }
}
static uint32_t RSV, FSZ, NF; static int TYPE;
static void fput(uint32_t c, uint32_t val)
{
    for (uint32_t i = 0; i < NF; i++) fput1(TYPE, g_img + (size_t)(RSV + i * FSZ) * 512, c, val);
}
static uint32_t nth(uint32_t first, int i) { uint32_t c = first; while (i-- > 0) c = fget(TYPE, RSV, c); return c; }

static void fill(uint8_t *p, size_t n, unsigned seed) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(seed * 31u + i * 7u); }

static uint32_t K_FIRST, T_FIRST, D_FIRST;
static int setup(void)
{
    struct fat_ref a, d;
    static uint8_t buf[8192];
    fill(buf, sizeof buf, 1);
    if (fat_create(&V, 0, "KEEP.TXT", 0, &a) || fat_write(&V, &a, 0, buf, 3000) != 3000) return -1;      /* 6 clusters */
    K_FIRST = a.first;
    if (fat_create(&V, 0, "DIR", 1, &d)) return -1;
    D_FIRST = d.first;
    if (fat_create(&V, d.first, "INNER.BIN", 0, &a) || fat_write(&V, &a, 0, buf, 1500) != 1500) return -1;   /* 3 clusters */
    if (fat_create(&V, 0, "T.BIN", 0, &a) || fat_write(&V, &a, 0, buf, 1536) != 1536) return -1;           /* 3 clusters */
    T_FIRST = a.first;
    return fat_sync(&V);
}

static struct fat_report run(const char *what, int *rc)
{
    struct fat_report rp;
    long w0 = g_writes;
    uint8_t *before = malloc(g_len);
    memcpy(before, g_img, g_len);
    int r = fat_mount(&V, &IO, 0, g_len / 512);
    if (r) { printf("  mount failed in %s: %d" "\x0a", what, r); g_fail++; memset(&rp, 0, sizeof rp); *rc = r; free(before); return rp; }
    *rc = fat_check(&V, &rp);
    CHECK(g_writes == w0);                                       /* never writes */
    CHECK(!memcmp(before, g_img, g_len));
    fat_unmount(&V);
    free(before);
    return rp;
}

static void restore(void) { memcpy(g_img, g_pristine, g_len); }

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END); g_len = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    g_img = malloc(g_len); g_pristine = malloc(g_len);
    if (fread(g_img, 1, g_len, f) != g_len) return 2;
    fclose(f);
    if (fat_mount(&V, &IO, 0, g_len / 512)) { printf("mount failed" "\x0a"); return 2; }
    if (setup()) { printf("setup failed" "\x0a"); return 2; }
    TYPE = V.type; RSV = V.reserved; FSZ = V.fat_sectors; NF = V.nfats;
    fat_unmount(&V);
    memcpy(g_pristine, g_img, g_len);
    int rc;
    struct fat_report r;

    r = run("clean", &rc);
    CHECK(rc == 0 && !r.incomplete && r.problems == 0 && r.lost == 0);
    CHECK(r.files == 4 && r.dirs == 1);
    CHECK(r.used == 6 + 1 + 3 + 3 + 1 + (TYPE == 32 ? 1u : 0u));     /* KEEP, DIR itself, INNER, T, x.txt (+ the FAT32 root cluster) */
    CHECK(r.type == (uint32_t)TYPE);

    restore();                                                   /* a lost cluster: allocated, nobody owns it */
    { uint32_t c = 2; while (fget(TYPE, RSV, c)) c++; fput(c, TYPE == 12 ? 0xFFF : TYPE == 16 ? 0xFFFF : 0x0FFFFFFF); }
    r = run("lost", &rc);
    CHECK(rc == 0 && r.lost == 1 && r.problems == 1 && r.cross_links == 0 && r.bad_chains == 0);

    restore();                                                   /* cross-link: KEEP's chain runs on into T's */
    fput(nth(K_FIRST, 5), T_FIRST);
    r = run("cross", &rc);
    CHECK(rc == 0 && r.cross_links == 1 && r.size_mismatch == 1 && r.lost == 0);

    restore();                                                   /* a free cluster inside a chain */
    fput(nth(K_FIRST, 2), 0);
    r = run("free-in-chain", &rc);
    CHECK(rc == 0 && r.bad_chains == 1 && r.lost == 3 && r.size_mismatch == 0);

    restore();                                                   /* a chain that leaves the volume */
    fput(nth(K_FIRST, 1), V.nclusters + 10 < (TYPE == 12 ? 0xFF0u : 0xFFF0u) ? V.nclusters + 10 : 0xFF0u);
    r = run("out-of-range", &rc);
    CHECK(rc == 0 && r.bad_chains == 1);

    restore();                                                   /* a cluster marked bad inside a chain */
    fput(nth(K_FIRST, 1), TYPE == 12 ? 0xFF7 : TYPE == 16 ? 0xFFF7 : 0x0FFFFFF7);
    r = run("bad-in-chain", &rc);
    CHECK(rc == 0 && r.bad_chains == 1);

    restore();                                                   /* a loop */
    fput(nth(K_FIRST, 5), nth(K_FIRST, 1));
    r = run("loop", &rc);
    CHECK(rc == 0 && r.bad_chains == 1 && r.cross_links == 0);

    restore();                                                   /* the chain is shorter than the size says */
    fput(nth(K_FIRST, 2), TYPE == 12 ? 0xFFF : TYPE == 16 ? 0xFFFF : 0x0FFFFFFF);
    r = run("short", &rc);
    CHECK(rc == 0 && r.size_mismatch == 1 && r.lost == 3 && r.bad_chains == 0);

    restore();                                                   /* FAT copy 2 differs */
    if (NF == 2) {
        g_img[(size_t)(RSV + FSZ) * 512 + 400] ^= 0x55;
        r = run("fat-diff", &rc);
        CHECK(rc == 0 && r.fat_diff == 1 && r.problems == 1);
    }

    restore();                                                   /* a failing read, at every position: an error, incomplete, no writes, no hang */
    int succeeded = 0;
    for (long k = 0; k < 200000 && !succeeded; k++) {
        if (fat_mount(&V, &IO, 0, g_len / 512)) { g_fail++; printf("  mount failed in the read loop" "\x0a"); break; }
        long w0 = g_writes;
        g_reads = 0;
        g_fail_r = k;
        struct fat_report rp;
        int cr = fat_check(&V, &rp);
        g_fail_r = -1;
        CHECK(g_writes == w0);
        if (cr == 0) { succeeded = 1; CHECK(!rp.incomplete && rp.problems == 0); }
        else CHECK(cr == FAT_EIO && rp.incomplete);
        fat_unmount(&V);
    }
    CHECK(succeeded);
    CHECK(!memcmp(g_pristine, g_img, g_len));

    printf("fat check FAT%d: %d passed, %d failed" "\x0a", TYPE, g_pass, g_fail);
    return g_fail != 0;
}
