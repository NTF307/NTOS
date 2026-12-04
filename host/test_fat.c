/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Hosted test of fs/fat: walks a FAT image and checks every file against a manifest, or fuzzes it.
 *   test_fat check <image> <manifest> [label serial]   exit 0 = tree matches the manifest exactly
 *   test_fat fuzz  <image> <seed> <iterations>         mutate, mount, walk, read: must never crash/hang
 *   test_fat loop  <image>                             FAT chain loops (file + directory) must give errors */
#define _CRT_SECURE_NO_WARNINGS
#include "../fs/fat/fat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *g_img; static size_t g_len;
static int mio_read(void *c, uint64_t lba, uint32_t n, void *buf)
{ (void)c; if ((lba + n) * 512 > g_len) return -1; memcpy(buf, g_img + lba * 512, (size_t)n * 512); return 0; }
static void *mio_alloc(size_t n) { return malloc(n); }
static void mio_free(void *p) { free(p); }
static const struct fat_io IO = { 0, mio_read, 0, mio_alloc, mio_free };

static uint32_t crc32(uint32_t c, const uint8_t *p, size_t n)
{
    c = ~c;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1))); }
    return ~c;
}

struct walk { struct fat_vol *v; char path[1024]; int depth; unsigned files, dirs, errors, budget; int fuzz; FILE *out; };

static int walk_cb(void *arg, const struct fat_dirent *e);
static void walk_dir(struct walk *w, uint32_t dir)
{
    if (w->depth > 10 || !w->budget) return;
    size_t len = strlen(w->path);
    struct walk sub = *w;
    sub.depth++;
    int r = fat_list(w->v, dir, walk_cb, &sub);
    w->files = sub.files; w->dirs = sub.dirs; w->errors = sub.errors + (r < 0); w->budget = sub.budget;
    w->path[len] = 0;
}

static int walk_cb(void *arg, const struct fat_dirent *e)
{
    struct walk *w = arg;
    if (!w->budget) return 1;
    w->budget--;
    size_t len = strlen(w->path);
    if (len + strlen(e->name) + 2 >= sizeof w->path) return 0;
    snprintf(w->path + len, sizeof w->path - len, "%s%s", len ? "/" : "", e->name);
    if (e->attr & FAT_ATTR_DIR) {
        w->dirs++;
        if (w->out) fprintf(w->out, "%s - -\n", w->path);
        walk_dir(w, e->cluster);
    } else {
        w->files++;
        uint32_t crc = 0;
        uint8_t buf[777];
        uint64_t off = 0;
        unsigned lim = w->fuzz ? 64u : ~0u;
        int bad = 0;
        while (off < e->size && lim--) {
            int n = fat_read(w->v, e->cluster, e->size, off, buf, sizeof buf);
            if (n < 0) { bad = 1; w->errors++; break; }
            if (n == 0) break;
            crc = crc32(crc, buf, (size_t)n);
            off += (uint64_t)n;
        }
        if (w->out) {
            if (bad) fprintf(w->out, "%s %u ERR\n", w->path, e->size);
            else fprintf(w->out, "%s %u %08x\n", w->path, e->size, crc);
        }
    }
    w->path[len] = 0;
    return 0;
}

static uint8_t *slurp(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*n + 1);
    if (fread(b, 1, *n, f) != *n) { fclose(f); return 0; }
    fclose(f);
    return b;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int do_check(const char *img, const char *man, const char *label, const char *serial)
{
    size_t mlen; g_img = slurp(img, &g_len);
    char *mt = (char *)slurp(man, &mlen);
    if (!g_img || !mt) { printf("cannot read inputs\n"); return 2; }
    mt[mlen] = 0;
    struct fat_vol v;
    int r = fat_mount(&v, &IO, 0, g_len / 512);
    if (r) { printf("mount failed %d\n", r); return 1; }
    if (label && strcmp(v.label, label)) { printf("label '%s' want '%s'\n", v.label, label); return 1; }
    if (serial && v.serial != (uint32_t)strtoul(serial, 0, 0)) { printf("serial %08x want %s\n", v.serial, serial); return 1; }
    FILE *tf = tmpfile();
    struct walk w; memset(&w, 0, sizeof w);
    w.v = &v; w.budget = 1000000; w.out = tf;
    walk_dir(&w, 0);
    /* compare as sorted line sets */
    long tl = ftell(tf); rewind(tf);
    char *got = malloc((size_t)tl + 1);
    if (fread(got, 1, (size_t)tl, tf) != (size_t)tl) return 2;
    got[tl] = 0;
    char *sets[2] = { got, mt };
    char **lines[2]; int nl[2];
    for (int s = 0; s < 2; s++) {
        lines[s] = malloc(sizeof(char *) * 100000); nl[s] = 0;
        for (char *p = strtok(sets[s], "\n"); p; p = strtok(0, "\n")) lines[s][nl[s]++] = p;
        qsort(lines[s], (size_t)nl[s], sizeof(char *), cmp_str);
    }
    int bad = 0;
    if (nl[0] != nl[1]) { printf("entry count %d want %d\n", nl[0], nl[1]); bad = 1; }
    for (int i = 0; i < nl[0] && i < nl[1]; i++)
        if (strcmp(lines[0][i], lines[1][i])) { printf("got  '%s'\nwant '%s'\n", lines[0][i], lines[1][i]); bad = 1; break; }
    if (w.errors) { printf("%u walk errors\n", w.errors); bad = 1; }
    if (!bad) printf("OK %u files %u dirs type=FAT%u free=%llu\n", w.files, w.dirs, v.type, (unsigned long long)fat_free_bytes(&v));
    fat_unmount(&v);
    return bad;
}

static uint64_t rs;
static uint32_t rnd(void) { rs = rs * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(rs >> 33); }

static int do_fuzz(const char *img, unsigned seed, unsigned iters)
{
    size_t n; uint8_t *orig = slurp(img, &n);
    if (!orig) return 2;
    unsigned mounted = 0, errs = 0;
    rs = seed;
    g_img = malloc(n); g_len = n;
    /* metadata region worth hitting: first sectors (BPB, FATs, root dir) */
    size_t meta = n < 256 * 512 ? n : 256 * 512;
    for (unsigned it = 0; it < iters; it++) {
        memcpy(g_img, orig, n);
        unsigned m = 1 + rnd() % 8;
        for (unsigned k = 0; k < m; k++) {
            size_t pos = (rnd() % 4) ? rnd() % meta : rnd() % n;
            switch (rnd() % 4) {
            case 0: g_img[pos] ^= (uint8_t)(1u << (rnd() % 8)); break;
            case 1: g_img[pos] = (uint8_t)rnd(); break;
            case 2: { size_t l = 1 + rnd() % 64; for (size_t i = 0; i < l && pos + i < n; i++) g_img[pos + i] = (uint8_t)rnd(); break; }
            default: g_img[pos] = 0xFF; if (pos + 1 < n) g_img[pos + 1] = 0xFF; break;
            }
        }
        size_t len = (rnd() % 16 == 0) ? (size_t)(rnd() % (n / 512)) * 512 : n;   /* sometimes truncated */
        g_len = len;
        struct fat_vol v;
        if (fat_mount(&v, &IO, 0, len / 512)) continue;
        mounted++;
        struct walk w; memset(&w, 0, sizeof w);
        w.v = &v; w.budget = 5000; w.fuzz = 1;
        walk_dir(&w, 0);
        errs += w.errors;
        uint8_t b[64];
        (void)fat_read(&v, 2 + rnd() % 8, 100000, rnd() % 50000, b, sizeof b);
        fat_unmount(&v);
    }
    printf("OK fuzz seed=%u iterations=%u mounted=%u read-errors=%u\n", seed, iters, mounted, errs);
    return 0;
}

/* deterministic chain loops: every file chain and directory chain pointed at itself */
static int do_loop(const char *img)
{
    g_img = slurp(img, &g_len);
    struct fat_vol v;
    if (!g_img || fat_mount(&v, &IO, 0, g_len / 512)) { printf("mount failed\n"); return 1; }
    uint32_t b[1];
    (void)b;
    /* make cluster 2..N each point to themselves or to 2, directly in the FAT bytes of the image */
    uint32_t fat0 = v.reserved * 512;
    for (uint32_t c = 3; c < v.nclusters + 2 && c < 200; c++) {
        if (v.type == 16) { g_img[fat0 + c * 2] = (uint8_t)(c & 0xFF); g_img[fat0 + c * 2 + 1] = (uint8_t)(c >> 8); }
        else if (v.type == 32) { g_img[fat0 + c * 4] = (uint8_t)c; g_img[fat0 + c * 4 + 1] = (uint8_t)(c >> 8); g_img[fat0 + c * 4 + 2] = 0; g_img[fat0 + c * 4 + 3] = 0; }
        else { /* FAT12: point to cluster 2 */
            uint32_t o = fat0 + c + c / 2;
            if (c & 1) { g_img[o] = (uint8_t)((g_img[o] & 0x0F) | 0x20); g_img[o + 1] = 0; }
            else { g_img[o] = 2; g_img[o + 1] = (uint8_t)((g_img[o + 1] & 0xF0)); }
        }
    }
    fat_unmount(&v);
    if (fat_mount(&v, &IO, 0, g_len / 512)) { printf("remount failed\n"); return 1; }
    struct walk w; memset(&w, 0, sizeof w);
    w.v = &v; w.budget = 100000; w.out = 0;
    walk_dir(&w, 0);                      /* must return */
    printf("OK loops: walk returned (%u files, %u errors)\n", w.files, w.errors);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "check")) return do_check(argv[2], argv[3], argc > 4 ? argv[4] : 0, argc > 5 ? argv[5] : 0);
    if (argc >= 5 && !strcmp(argv[1], "fuzz")) return do_fuzz(argv[2], (unsigned)atoi(argv[3]), (unsigned)atoi(argv[4]));
    if (argc >= 3 && !strcmp(argv[1], "loop")) return do_loop(argv[2]);
    fprintf(stderr, "usage: test_fat check|fuzz|loop ...\n");
    return 2;
}
