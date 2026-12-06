/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Failure injection for fs/fat: one device write (or one device read) fails at every position inside each write call, the call returns, the volume is synced and
 * remounted (with the lost-cluster sweep, as the kernel does) and then checked:
 *   - the volume mounts, untouched files are intact byte for byte,
 *   - a call that returned success has really happened (nothing is silently lost),
 *   - a call that failed left the file either as it was or fully as asked, never something in between or someone else's data,
 *   - the dumped image passes tools/fatcheck.py (the Python driver runs it on every <prefix>.*.img).
 *   test_fat_inject <image> <out_prefix>
 * A failing READ must give an error or the right data (fat_read is checked against the known content) and must not lead to a write of garbage: the untouched files
 * and fatcheck after the run tell. */
#define _CRT_SECURE_NO_WARNINGS
#include "../fs/fat/fat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NL "\x0a"
static uint8_t *g_img, *g_orig; static size_t g_len;
static long g_writes, g_reads, g_fail_w = -1, g_fail_r = -1;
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
    for (uint32_t i = 0; i < n; i++) {
        if (g_fail_w >= 0 && g_writes >= g_fail_w) { g_fail_w = -1; g_writes++; return -1; }       /* exactly one sector write fails */
        memcpy(g_img + (lba + i) * 512, (const uint8_t *)buf + (size_t)i * 512, 512);
        g_writes++;
    }
    return 0;
}
static void *mio_alloc(size_t n) { return malloc(n); }
static void mio_free(void *p) { free(p); }
static uint64_t mio_now(void) { return 1767225600ull; }
static const struct fat_io IO = { 0, mio_read, mio_write, mio_alloc, mio_free, 0, mio_now };

static struct fat_vol V;
static uint32_t CS;
static int g_mode; static long g_k;
static void arm(void) { if (g_mode == 0) g_fail_w = g_writes + g_k; else g_fail_r = g_reads + g_k; }   /* after the lookups of the op, so they do not use the failure up */

static void fill(uint8_t *p, size_t n, unsigned seed) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(seed * 31u + i * 7u + (i >> 8)); }

struct find { const char *name; struct fat_ref ref; int found; };
static int find_cb(void *a, const struct fat_dirent *e)
{ struct find *f = a; if (fat_name_eq(e->name, f->name)) { f->ref = fat_ref_of(e); f->found = 1; return 1; } return 0; }

/* look up dir/name (dir NULL = root); 0 = found */
static int lookup(const char *dir, const char *name, struct fat_ref *out)
{
    uint32_t d = 0;
    if (dir) {
        struct find fd = { dir, {0}, 0 };
        if (fat_list(&V, 0, find_cb, &fd) < 0 || !fd.found) return -1;
        d = fd.ref.first;
    }
    struct find f = { name, {0}, 0 };
    if (fat_list(&V, d, find_cb, &f) < 0 || !f.found) return -1;
    *out = f.ref;
    return 0;
}

/* the file's bytes equal fill(seed) for the first n bytes (n <= size); returns 0 if so */
static int content_is(const struct fat_ref *r, size_t n, unsigned seed)
{
    if (n > r->size) return -1;
    if (!n) return 0;
    uint8_t *got = malloc(n), *want = malloc(n);
    fill(want, n, seed);
    int rd = fat_read(&V, r->first, r->size, 0, got, n);
    int bad = rd != (int)n || memcmp(got, want, n);
    free(got); free(want);
    return bad;
}

static int mount_sweep(void)
{
    int r = fat_mount(&V, &IO, 0, g_len / 512);
    if (!r) fat_sweep(&V);
    return r;
}

/* the standard content: KEEP.TXT, DIR/INNER.BIN, T.BIN (3 clusters), and a DIR2 to rename into */
static int setup(void)
{
    struct fat_ref a, d;
    static uint8_t buf[70000];
    fill(buf, sizeof buf, 1);
    if (fat_create(&V, 0, "KEEP.TXT", 0, &a) || fat_write(&V, &a, 0, buf, 3000) != 3000) return -1;
    if (fat_create(&V, 0, "DIR", 1, &d)) return -1;
    fill(buf, sizeof buf, 2);
    if (fat_create(&V, d.first, "INNER.BIN", 0, &a) || fat_write(&V, &a, 0, buf, 1500) != 1500) return -1;
    fill(buf, sizeof buf, 3);
    if (fat_create(&V, 0, "T.BIN", 0, &a) || fat_write(&V, &a, 0, buf, 3 * CS) != (int)(3 * CS)) return -1;
    return fat_sync(&V);
}

static const char *OPN[] = { "create+write", "grow", "mkdir+create", "rename", "remove", "truncate" };
#define NOPS 6
static int silent_total, odd_total;

/* run op; r[] gets the results of its calls */
static void do_op(int op, int *r)
{
    static uint8_t buf[70000];
    struct fat_ref a, d;
    r[0] = r[1] = 0;
    if (op == 1 || op >= 3) { if (lookup(0, "T.BIN", &a) || (op == 3 && lookup(0, "DIR", &d))) { r[0] = -99; return; } }
    arm();
    switch (op) {
    case 0:
        fill(buf, sizeof buf, 4);
        r[0] = fat_create(&V, 0, "NEW.TXT", 0, &a);
        if (!r[0]) r[1] = fat_write(&V, &a, 0, buf, 2 * CS + 7);
        break;
    case 1:
        fill(buf, sizeof buf, 3);
        r[0] = fat_write(&V, &a, 3 * CS, buf + 3 * CS, CS + 9);
        break;
    case 2:
        r[0] = fat_create(&V, 0, "NEWD", 1, &d);
        if (!r[0]) { fill(buf, sizeof buf, 5); r[1] = fat_create(&V, d.first, "F.TXT", 0, &a); if (!r[1]) r[1] = fat_write(&V, &a, 0, buf, 700) == 700 ? 0 : -1; }
        break;
    case 3:
        r[0] = fat_rename(&V, &a, d.first, "RENAMED.BIN");
        break;
    case 4:
        r[0] = fat_remove(&V, &a);
        break;
    case 5:
        r[0] = fat_truncate(&V, &a, CS + 5);
        break;
    }
}

/* after the remount: what must hold. Returns the number of problems (printed) */
static int check_after(int op, const int *r, const char *tag)
{
    int bad = 0;
    struct fat_ref a, b;
    if (lookup(0, "KEEP.TXT", &a) || a.size != 3000 || content_is(&a, 3000, 1)) { printf("FAIL %s: KEEP.TXT damaged" NL, tag); bad++; }
    if (lookup("DIR", "INNER.BIN", &a) || a.size != 1500 || content_is(&a, 1500, 2)) { printf("FAIL %s: DIR/INNER.BIN damaged" NL, tag); bad++; }
    int has_t = !lookup(0, "T.BIN", &a), has_r = !lookup("DIR", "RENAMED.BIN", &b);
    switch (op) {
    case 0: {
        int has = !lookup(0, "NEW.TXT", &a);
        if (r[0] == 0 && !has) { printf("FAIL %s: create returned 0 and the entry is gone (silently lost)" NL, tag); bad++; silent_total++; }
        if (has && r[1] == (int)(2 * CS + 7)) {
            if (a.size != 2 * CS + 7 || content_is(&a, 2 * CS + 7, 4)) { printf("FAIL %s: write returned full count but the file is %u bytes or wrong (silently lost)" NL, tag, a.size); bad++; silent_total++; }
        } else if (has && a.size && content_is(&a, a.size > 2 * CS + 7 ? 2 * CS + 7 : a.size, 4)) {
            printf("FAIL %s: failed write left wrong data in NEW.TXT (%u bytes)" NL, tag, a.size); bad++; odd_total++;
        }
        break; }
    case 1:
        if (!has_t) { printf("FAIL %s: T.BIN vanished" NL, tag); bad++; break; }
        if (a.size != 3 * CS && a.size != 4 * CS + 9) {
            if (a.size > 3 * CS && a.size < 4 * CS + 9 && !content_is(&a, a.size, 3)) { /* a partial grow with the right bytes: legal after a failed write */ }
            else { printf("FAIL %s: T.BIN is %u bytes (odd)" NL, tag, a.size); bad++; odd_total++; }
        }
        if (content_is(&a, a.size < 3 * CS ? a.size : (a.size > 4 * CS + 9 ? 4 * CS + 9 : a.size), 3)) { printf("FAIL %s: T.BIN content wrong" NL, tag); bad++; odd_total++; }
        if (r[0] == (int)(CS + 9) && a.size != 4 * CS + 9) { printf("FAIL %s: grow returned success but size is %u (silently lost)" NL, tag, a.size); bad++; silent_total++; }
        break;
    case 2: {
        int hasd = !lookup(0, "NEWD", &a);
        if (r[0] == 0 && !hasd) { printf("FAIL %s: mkdir returned 0 and the directory is gone (silently lost)" NL, tag); bad++; silent_total++; }
        if (hasd && r[1] == 0 && lookup("NEWD", "F.TXT", &b)) { printf("FAIL %s: file in the new directory returned 0 and is gone (silently lost)" NL, tag); bad++; silent_total++; }
        else if (hasd && r[1] == 0 && (b.size != 700 || content_is(&b, 700, 5))) { printf("FAIL %s: F.TXT wrong (%u bytes)" NL, tag, b.size); bad++; silent_total++; }
        break; }
    case 3:
        if (has_t == has_r) { printf("FAIL %s: rename: T.BIN %s, RENAMED.BIN %s" NL, tag, has_t ? "present" : "gone", has_r ? "present" : "gone"); bad++; odd_total++; break; }
        if (r[0] == 0 && !has_r) { printf("FAIL %s: rename returned 0 but the file did not move (silently lost)" NL, tag); bad++; silent_total++; }
        { struct fat_ref *f = has_t ? &a : &b; if (f->size != 3 * CS || content_is(f, 3 * CS, 3)) { printf("FAIL %s: renamed file damaged" NL, tag); bad++; odd_total++; } }
        break;
    case 4:
        if (r[0] == 0 && has_t) { printf("FAIL %s: remove returned 0 and the file is still there" NL, tag); bad++; silent_total++; }
        if (has_t && (a.size != 3 * CS || content_is(&a, 3 * CS, 3))) { printf("FAIL %s: a failed remove left T.BIN damaged" NL, tag); bad++; odd_total++; }
        break;
    case 5:
        if (!has_t) { printf("FAIL %s: T.BIN vanished" NL, tag); bad++; break; }
        if (a.size != 3 * CS && a.size != CS + 5) { printf("FAIL %s: T.BIN is %u bytes (odd)" NL, tag, a.size); bad++; odd_total++; }
        if (r[0] == 0 && a.size != CS + 5) { printf("FAIL %s: truncate returned 0 but size is %u (silently lost)" NL, tag, a.size); bad++; silent_total++; }
        if (content_is(&a, a.size < CS + 5 ? a.size : CS + 5, 3)) { printf("FAIL %s: T.BIN content wrong" NL, tag); bad++; odd_total++; }
        break;
    }
    return bad;
}

static void dump(const char *prefix, const char *tag)
{
    char name[700];
    snprintf(name, sizeof name, "%s.%s.img", prefix, tag);
    FILE *o = fopen(name, "wb");
    if (o) { fwrite(g_img, 1, g_len, o); fclose(o); }
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: test_fat_inject <image> <out_prefix>" NL); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END); g_len = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    g_orig = malloc(g_len); g_img = malloc(g_len);
    if (fread(g_orig, 1, g_len, f) < 512) { fclose(f); return 2; }
    fclose(f);
    int bad = 0, wruns = 0, rruns = 0, rerr = 0;
    for (int mode = 0; mode < 2; mode++) {                       /* 0: a write fails, 1: a read fails */
        for (int op = 0; op < NOPS; op++) {
            for (long k = 0; k < 400; k++) {
                memcpy(g_img, g_orig, g_len);
                g_fail_w = g_fail_r = -1;
                if (mount_sweep()) { printf("mount failed" NL); return 1; }
                CS = V.spc * 512u;
                if (setup()) { printf("setup failed" NL); return 1; }
                if (mode) { fat_unmount(&V); if (mount_sweep()) return 1; }     /* cold cache: the op has to read */
                g_mode = mode; g_k = k;
                int r[2];
                do_op(op, r);
                int fired = mode == 0 ? g_fail_w < 0 : g_fail_r < 0;
                g_fail_w = g_fail_r = -1;
                if (r[0] == -99) { printf("FAIL: setup of op %s not found (k=%ld)" NL, OPN[op], k); bad++; break; }
                int s = fat_sync(&V);
                if (mode == 0 && fired && !r[0] && !r[1] && !s) { /* the failed write was not needed by any result: e.g. a retry or a barrier-less path; checked below like all others */ }
                fat_unmount(&V);
                if (mount_sweep()) { printf("FAIL %s k=%ld mode %d: the volume does not mount" NL, OPN[op], k, mode); bad++; break; }
                char tag[64];
                snprintf(tag, sizeof tag, "%s.%s.%ld", mode ? "rd" : "wr", OPN[op], k);
                for (char *p = tag; *p; p++) if (*p == '+') *p = '_';
                bad += check_after(op, r, tag);
                if (mode == 1 && fired && (r[0] < 0 || r[1] < 0)) rerr++;
                fat_unmount(&V);
                dump(argv[2], tag);
                if (mode) rruns++; else wruns++;
                if (!fired) break;                               /* past the last read / write of the call */
            }
        }
    }
    /* a failing read of a file's data or chain: an error or the right bytes, never short wrong data */
    int rdbad = 0, rdruns = 0;
    memcpy(g_img, g_orig, g_len);
    g_fail_w = g_fail_r = -1;
    if (mount_sweep() || setup()) return 1;
    fat_unmount(&V);
    for (long k = 0; k < 60; k++) {
        if (mount_sweep()) return 1;
        struct fat_ref a;
        g_fail_r = -1;
        if (lookup(0, "T.BIN", &a)) return 1;
        uint8_t *got = malloc(3 * CS), *want = malloc(3 * CS);
        fill(want, 3 * CS, 3);
        g_fail_r = g_reads + k;
        int rd = fat_read(&V, a.first, a.size, 0, got, 3 * CS);
        int fired = g_fail_r < 0;
        g_fail_r = -1;
        rdruns++;
        if (rd >= 0 && (rd != (int)(3 * CS) || memcmp(got, want, 3 * CS))) { printf("FAIL: read k=%ld returned %d bytes of wrong data" NL, k, rd); rdbad++; }
        free(got); free(want);
        fat_unmount(&V);
        if (!fired) break;
    }
    bad += rdbad;
    printf("%s inject: %d write-failure runs, %d read-failure runs (%d surfaced an error), %d read-data runs; silently lost %d, odd %d" NL,
           bad ? "FAIL" : "OK", wruns, rruns, rerr, rdruns, silent_total, odd_total);
    return bad ? 1 : 0;
}
