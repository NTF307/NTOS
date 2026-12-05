/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Hosted test of fs/iso9660: lists an ISO image (every file read and checksummed), or fuzzes it.
 *   test_iso list <image>                       prints "<path> <size> <crc32>" for every file, "<path>/" for directories, then "label=<l>"
 *                                               and the El Torito catalog ("boot=none <rc>" or "boot=<platform> <media> <sectors> <block> <bootable> <seg>" per entry)
 *   test_iso fuzz <image> <seed> <iterations>   mutate, mount, walk, read: must never crash or hang */
#define _CRT_SECURE_NO_WARNINGS
#include "../fs/iso9660/iso9660.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *g_img; static size_t g_len;
static int mio_read(void *c, uint64_t lba, uint32_t n, void *buf)
{ (void)c; if ((lba + n) * 512 > g_len) return -1; memcpy(buf, g_img + lba * 512, (size_t)n * 512); return 0; }
static void *mio_alloc(size_t n) { return malloc(n); }
static void mio_free(void *p) { free(p); }
static const struct iso_io IO = { 0, mio_read, mio_alloc, mio_free };

static uint32_t crc32(uint32_t c, const uint8_t *p, size_t n)
{
    c = ~c;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1))); }
    return ~c;
}

struct walk { struct iso_vol *v; char path[1024]; int depth; unsigned budget, errors; FILE *out; };

static int walk_cb(void *arg, const struct iso_dirent *e);
static void walk_dir(struct walk *w, uint32_t extent, uint32_t size)
{
    if (w->depth > 12 || !w->budget) return;
    size_t len = strlen(w->path);
    struct walk sub = *w;
    sub.depth++;
    int r = iso_list(w->v, extent, size, walk_cb, &sub);
    w->budget = sub.budget; w->errors = sub.errors + (r < 0);
    w->path[len] = 0;
}

static int walk_cb(void *arg, const struct iso_dirent *e)
{
    struct walk *w = arg;
    if (!w->budget) return 1;
    w->budget--;
    size_t len = strlen(w->path);
    if (len + strlen(e->name) + 2 >= sizeof w->path) return 0;
    strcat(w->path, "/"); strcat(w->path, e->name);
    if (e->is_dir) {
        if (w->out) fprintf(w->out, "%s/ 0 0\n", w->path);
        walk_dir(w, e->extent, e->size);
    } else {
        uint32_t crc = 0;
        uint8_t buf[3000];
        uint64_t off = 0;
        for (;;) {
            int r = e->next > 1 ? iso_read_ext(w->v, e->ext, e->next, e->size, off, buf, sizeof buf - (off % 7))
                                : iso_read(w->v, e->extent, e->size, off, buf, sizeof buf - (off % 7));      /* odd sizes: unaligned reads */
            if (r < 0) { w->errors++; break; }
            if (r == 0) break;
            crc = crc32(crc, buf, (size_t)r);
            off += (uint64_t)r;
            if (off > (64u << 20)) break;
        }
        if (w->out) fprintf(w->out, "%s %u %08x\n", w->path, e->size, crc);
    }
    w->path[len] = 0;
    return 0;
}

static int load(const char *p)
{
    FILE *f = fopen(p, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); g_len = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    g_img = malloc(g_len);
    if (!g_img || fread(g_img, 1, g_len, f) != g_len) { fclose(f); return -1; }
    fclose(f);
    return 0;
}

static int walk_volume(FILE *out, int quiet)
{
    struct iso_vol v;
    int r = iso_mount(&v, &IO, 0, g_len / 512);
    if (r) { if (!quiet) printf("mount failed %d\n", r); return r; }
    struct walk w = { &v, "", 0, 20000, 0, out };
    walk_dir(&w, v.root_extent, v.root_size);
    if (out) fprintf(out, "label=%s\n", v.label);
    struct iso_boot bi;
    int br = iso_boot_info(&v, &bi);
    if (out) {
        if (br) fprintf(out, "boot=none %d\n", br);
        for (int i = 0; br == 0 && i < bi.count; i++)
            fprintf(out, "boot=%d %d %d %u %u %u\n", bi.e[i].platform, bi.e[i].media, bi.e[i].sectors, bi.e[i].image_block, bi.e[i].bootable, bi.e[i].load_seg);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "list")) {
        if (load(argv[2])) return 2;
        return walk_volume(stdout, 0) ? 1 : 0;
    }
    if (argc >= 5 && !strcmp(argv[1], "fuzz")) {
        if (load(argv[2])) return 2;
        unsigned seed = (unsigned)atoi(argv[3]); int iters = atoi(argv[4]);
        uint8_t *orig = malloc(g_len);
        memcpy(orig, g_img, g_len);
        srand(seed);
        int mounted = 0;
        for (int i = 0; i < iters; i++) {
            memcpy(g_img, orig, g_len);
            int muts = 1 + rand() % 12;
            for (int m = 0; m < muts; m++) {
                size_t pos = (rand() % 3 == 0) ? (size_t)(16 * 2048 + rand() % 2048) : (size_t)(((unsigned)rand() << 8 ^ (unsigned)rand()) % g_len);
                if (rand() % 4 == 0 && g_len > 40000) pos = 18 * 2048 + (size_t)(rand() % 4096);          /* the root directory */
                g_img[pos] = (uint8_t)rand();
            }
            if (walk_volume(0, 1) == 0) mounted++;
        }
        printf("OK fuzz seed=%u iterations=%d mounted=%d\n", seed, iters, mounted);
        return 0;
    }
    fprintf(stderr, "usage: test_iso list|fuzz ...\n");
    return 2;
}
