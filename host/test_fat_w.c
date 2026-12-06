/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Hosted write test of fs/fat. Random operations (mkdir, create, write at any offset, truncate, rename,
 * unlink, rmdir) are applied to a FAT image in memory and mirrored in a model; after every operation the
 * volume is re-read through the reader and compared with the model, and every few operations it is
 * remounted from the raw bytes. The result is dumped for tools/fatcheck.py (independent checker).
 *   test_fat_w ops   <image> <seed> <nops> <out_image> <out_manifest>
 *   test_fat_w crash <image> <seed> <nops> <fail_after_write_N> <out_image>   (N < 0: just count writes)
 * crash mode simulates power loss: write number N and all later ones fail and the cache is dropped. */
#define _CRT_SECURE_NO_WARNINGS
#include "../fs/fat/fat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *g_img; static size_t g_len;
static long g_writes, g_fail_at = -1, g_fail_once = -1;
static int g_hit, g_inject;           /* g_hit: the one-shot failure was used; g_inject: injops mode arms it before fat calls */
static int mio_read(void *c, uint64_t lba, uint32_t n, void *buf)
{ (void)c; if ((lba + n) * 512 > g_len) return -1; memcpy(buf, g_img + lba * 512, (size_t)n * 512); return 0; }
static int mio_write(void *c, uint64_t lba, uint32_t n, const void *buf)
{
    (void)c;
    if ((lba + n) * 512 > g_len) return -1;
    for (uint32_t i = 0; i < n; i++) {
        if (g_fail_at >= 0 && g_writes >= g_fail_at) return -1;
        if (g_fail_once >= 0 && g_writes >= g_fail_once) { g_fail_once = -1; g_hit = 1; return -1; }       /* exactly one write fails, later ones work */
        memcpy(g_img + (lba + i) * 512, (const uint8_t *)buf + (size_t)i * 512, 512);
        g_writes++;
    }
    return 0;
}
static void *mio_alloc(size_t n) { return malloc(n); }
static void mio_free(void *p) { free(p); }
static uint64_t mio_now(void) { return 1767225600ull + (uint64_t)g_writes; }   /* 2026-01-01 + a little */
static const struct fat_io IO = { 0, mio_read, mio_write, mio_alloc, mio_free, 0, mio_now };

static uint64_t rs = 1;
static uint32_t rnd(void) { rs = rs * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(rs >> 33); }
static uint32_t crc32(uint32_t c, const uint8_t *p, size_t n)
{
    c = ~c;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1))); }
    return ~c;
}

/* ---- model ---- */
#define MAXN 96
struct node { int used, is_dir, parent; char name[64]; uint8_t *data; size_t size; };
static struct node M[MAXN];          /* M[0] = root */

static const char *POOL[] = { "a.txt", "B.TXT", "readme", "Long Name Here.txt", "claude.conf", "keyboard.conf", "caf\xC3\xA9.dat",
    "x", "data.bin", "UPPER.BIN", "lower.bin", "Mixed Case.Dat", "a really quite long file name number one.text", "n~1.txt",
    "sub", "Dir Two", "d3", "\xE2\x82\xAC.txt" };
#define NPOOL (int)(sizeof POOL / sizeof POOL[0])

static void path_of(int i, char *out)
{
    char tmp[512]; tmp[0] = 0;
    for (int k = i; k > 0; k = M[k].parent) { char t[512]; snprintf(t, sizeof t, "/%s%s", M[k].name, tmp); strcpy(tmp, t); }
    strcpy(out, tmp[0] ? tmp : "/");
}
static int model_find(int parent, const char *name)
{
    for (int i = 1; i < MAXN; i++) if (M[i].used && M[i].parent == parent && fat_name_eq(M[i].name, name)) return i;
    return -1;
}
static int model_children(int p) { int n = 0; for (int i = 1; i < MAXN; i++) if (M[i].used && M[i].parent == p) n++; return n; }

/* ---- volume lookups ---- */
static struct fat_vol V;
struct find { const char *name; struct fat_ref ref; int found; };
static int find_cb(void *a, const struct fat_dirent *e)
{ struct find *f = a; if (!strcmp(e->name, f->name)) { f->ref = fat_ref_of(e); f->found = 1; return 1; } return 0; }

static int vol_ref(int node, struct fat_ref *out)       /* resolve a model node on the volume */
{
    int chain[16], n = 0;
    for (int k = node; k > 0; k = M[k].parent) chain[n++] = k;
    uint32_t dir = 0;
    struct fat_ref r = {0};
    for (int i = n - 1; i >= 0; i--) {
        struct find f = { M[chain[i]].name, {0}, 0 };
        int rc = fat_list(&V, dir, find_cb, &f);
        if (rc < 0 || !f.found) return -1;
        r = f.ref;
        dir = r.first;
    }
    *out = r;
    return 0;
}

/* ---- verification ---- */
struct vctx { int dirnode; int seen[MAXN]; int bad; uint32_t depth; };
static void verify_dir(int dnode, uint32_t cluster, int *bad);
struct vcb { int dnode; int *bad; };
static int verify_cb(void *a, const struct fat_dirent *e)
{
    struct vcb *c = a;
    int m = -1;
    for (int i = 1; i < MAXN; i++) if (M[i].used && M[i].parent == c->dnode && !strcmp(M[i].name, e->name)) { m = i; break; }
    if (m < 0) { printf("VERIFY: unexpected entry '%s' on the volume\n", e->name); (*c->bad)++; return 0; }
    if (((e->attr & FAT_ATTR_DIR) != 0) != M[m].is_dir) { printf("VERIFY: '%s' dir flag\n", e->name); (*c->bad)++; return 0; }
    if (M[m].is_dir) { verify_dir(m, e->cluster, c->bad); return 0; }
    if (e->size != M[m].size) { printf("VERIFY: '%s' size %u want %zu\n", e->name, e->size, M[m].size); (*c->bad)++; return 0; }
    uint8_t *b = malloc(M[m].size + 1);
    size_t got = 0;
    while (got < M[m].size) {
        int r = fat_read(&V, e->cluster, e->size, got, b + got, 777);
        if (r <= 0) break;
        got += (size_t)r;
    }
    if (got != M[m].size || memcmp(b, M[m].data, M[m].size)) { printf("VERIFY: '%s' content differs\n", e->name); (*c->bad)++; }
    free(b);
    return 0;
}
static void verify_dir(int dnode, uint32_t cluster, int *bad)
{
    struct vcb c = { dnode, bad };
    int before = *bad;
    if (fat_list(&V, cluster, verify_cb, &c) < 0) { printf("VERIFY: list error\n"); (*bad)++; }
    int cnt = 0;                                    /* every model child must exist */
    for (int i = 1; i < MAXN; i++) if (M[i].used && M[i].parent == dnode) cnt++;
    struct cnt { int n; } k = {0};
    (void)k; (void)cnt; (void)before;
}
static int entry_count_cb(void *a, const struct fat_dirent *e) { (void)e; (*(int *)a)++; return 0; }
static int verify_all(void)
{
    int bad = 0;
    verify_dir(0, 0, &bad);
    for (int i = 0; i < MAXN; i++) {                 /* counts: the directory has as many entries as the model */
        if (!(i == 0 || (M[i].used && M[i].is_dir))) continue;
        struct fat_ref r;
        uint32_t cl = 0;
        if (i && vol_ref(i, &r)) { printf("VERIFY: dir model node %d missing\n", i); bad++; continue; }
        if (i) cl = r.first;
        int n = 0;
        fat_list(&V, cl, entry_count_cb, &n);
        if (n != model_children(i)) { char p[512]; path_of(i, p); printf("VERIFY: %s has %d entries, model %d\n", p, n, model_children(i)); bad++; }
    }
    return bad;
}

static int remount(void)
{
    fat_unmount(&V);
    return fat_mount(&V, &IO, 0, g_len / 512);
}

/* ---- one-shot write failure around a fat call (injops mode) ---- */
static uint32_t count_free(void);
static int arm(void)
{
    if (!g_inject || rnd() % 3) return 0;
    g_fail_once = g_writes + (long)(rnd() % 5);
    g_hit = 0;
    return 1;
}
static int disarm(void) { g_fail_once = -1; int h = g_hit; g_hit = 0; return h; }
/* after a failed call: finish the commit, the live free count must equal a recount of the FAT, and the volume must remount; 1 = problem */
static int settle(const char *what, int step)
{
    fat_sync(&V);
    uint32_t live = V.free_clusters, img = count_free();
    if (live != img) { printf("op%d %s: free count %u (live) vs %u (FAT)%s", step, what, live, img, "\n"); return 1; }
    if (remount()) { printf("op%d %s: remount failed\n", step, what); return 1; }
    return 0;
}
static int find_in(uint32_t dir, const char *name, struct fat_ref *out)
{
    struct find f = { name, {0}, 0 };
    if (fat_list(&V, dir, find_cb, &f) < 0 || !f.found) return 0;
    *out = f.ref;
    return 1;
}

/* ---- operations ---- */
static int pick(int want_dir, int allow_root)
{
    int c[MAXN], n = 0;
    if (allow_root && want_dir) c[n++] = 0;
    for (int i = 1; i < MAXN; i++) if (M[i].used && M[i].is_dir == want_dir) c[n++] = i;
    return n ? c[rnd() % (unsigned)n] : -1;
}
static int depth(int i) { int d = 0; for (; i > 0; i = M[i].parent) d++; return d; }
static int free_slot(void) { for (int i = 1; i < MAXN; i++) if (!M[i].used) return i; return -1; }
static void gen(uint8_t *b, size_t n) { for (size_t i = 0; i < n; i++) b[i] = (uint8_t)rnd(); }

/* returns 0 ok, 1 model/volume mismatch (printed), -1 a volume error in crash mode (stop) */
static int do_op(int crash, int step)
{
    int k = (int)(rnd() % 100);
    char desc[200] = "";
    if (k < 12) {                                        /* mkdir */
        int p = pick(1, 1), s = free_slot();
        if (p < 0 || s < 0 || depth(p) >= 3) return 0;
        const char *nm = POOL[rnd() % NPOOL];
        int exists = model_find(p, nm) >= 0;
        struct fat_ref pr = {0}, nr;
        if (p && vol_ref(p, &pr)) { printf("op%d: parent lost\n", step); return 1; }
        snprintf(desc, sizeof desc, "mkdir %d/%s", p, nm);
        int inj = exists ? 0 : arm();
        int r = fat_create(&V, p ? pr.first : 0, nm, 1, &nr);
        if (inj && disarm() && r < 0) {                 /* failed: the entry may or may not exist; either way remove it and check the books */
            struct fat_ref fr;
            if (find_in(p ? pr.first : 0, nm, &fr)) fat_remove(&V, &fr);
            return settle("mkdir", step);
        }
        if (inj) disarm();
        if (crash && r) return -1;
        if (exists ? r != FAT_EEXIST : r != 0) { printf("op%d %s: rc %d exists=%d\n", step, desc, r, exists); return 1; }
        if (!exists) { M[s] = (struct node){ 1, 1, p, "", 0, 0 }; strcpy(M[s].name, nm); }
    } else if (k < 40) {                                 /* create file with data */
        int p = pick(1, 1), s = free_slot();
        if (p < 0 || s < 0) return 0;
        const char *nm = POOL[rnd() % NPOOL];
        static const size_t SZ[] = { 0, 1, 100, 511, 512, 513, 1024, 4000, 5000, 20000, 70000 };
        size_t sz = SZ[rnd() % (sizeof SZ / sizeof SZ[0])];
        int exists = model_find(p, nm) >= 0;
        struct fat_ref pr = {0}, nr;
        if (p && vol_ref(p, &pr)) { printf("op%d: parent lost\n", step); return 1; }
        snprintf(desc, sizeof desc, "create %d/%s %zu", p, nm, sz);
        int inj = exists ? 0 : arm();
        int r = fat_create(&V, p ? pr.first : 0, nm, 0, &nr);
        if (inj && disarm() && r < 0) {
            struct fat_ref fr;
            if (find_in(p ? pr.first : 0, nm, &fr)) fat_remove(&V, &fr);
            return settle("create", step);
        }
        if (crash && r) return -1;
        if (exists ? r != FAT_EEXIST : r != 0) { printf("op%d %s: rc %d exists=%d\n", step, desc, r, exists); return 1; }
        if (exists) return 0;
        uint8_t *d = malloc(sz + 1);
        gen(d, sz);
        if (sz) {
            int inw = inj ? 0 : arm();
            r = fat_write(&V, &nr, 0, d, sz);
            if (inw && disarm() && r != (int)sz) {      /* short or failed write: remove the new file, check the books */
                struct fat_ref fr;
                free(d);
                if (find_in(p ? pr.first : 0, nm, &fr)) fat_remove(&V, &fr);
                return settle("create+write", step);
            }
            if (inw) disarm();
            if (inj) disarm();
            if (crash && r != (int)sz) return -1;
            if (r == FAT_ENOSPC) { fat_remove(&V, &nr); free(d); return 0; }
            if (r != (int)sz) { printf("op%d %s: write rc %d\n", step, desc, r); return 1; }
        }
        M[s] = (struct node){ 1, 0, p, "", d, sz };
        strcpy(M[s].name, nm);
    } else if (k < 62) {                                 /* write at an offset */
        int f = pick(0, 0);
        if (f < 0) return 0;
        static const size_t SZ[] = { 1, 7, 300, 512, 600, 3000, 9000 };
        size_t n = SZ[rnd() % (sizeof SZ / sizeof SZ[0])];
        size_t off = (rnd() % 3 == 0) ? M[f].size : rnd() % (M[f].size + 1);
        if (rnd() % 8 == 0) off = M[f].size + rnd() % 1500;    /* with a gap */
        struct fat_ref r0;
        if (vol_ref(f, &r0)) { printf("op%d: file lost\n", step); return 1; }
        uint8_t *d = malloc(n);
        gen(d, n);
        snprintf(desc, sizeof desc, "write %d off %zu n %zu", f, off, n);
        int inj = arm();
        int r = fat_write(&V, &r0, off, d, n);
        if (inj && disarm() && r != (int)n) {           /* short write or an error: whatever the volume holds must be old bytes, new bytes (in the written range) or the zero gap */
            if (settle("write", step)) { free(d); return 1; }
            struct fat_ref nr;
            if (vol_ref(f, &nr)) { printf("op%d %s: file lost\n", step, desc); free(d); return 1; }
            size_t S0 = M[f].size, S1 = nr.size, hi = off + n > S0 ? off + n : S0;
            uint8_t *c1 = malloc(S1 + 1);
            size_t got = 0;
            while (got < S1) { int rr = fat_read(&V, nr.first, nr.size, got, c1 + got, 777); if (rr <= 0) break; got += (size_t)rr; }
            int badw = got != S1 || S1 < S0 || S1 > hi;
            for (size_t x = 0; !badw && x < S1; x++) {
                int inr = x >= off && x < off + n;
                uint8_t o = x < S0 ? M[f].data[x] : 0;
                if (c1[x] != o && !(inr && c1[x] == d[x - off])) badw = 1;
            }
            if (badw) { printf("op%d %s: rc %d leaves size %zu (was %zu), content not old/new\n", step, desc, r, S1, S0); free(c1); free(d); return 1; }
            M[f].data = realloc(M[f].data, S1 ? S1 : 1);
            memcpy(M[f].data, c1, S1);
            M[f].size = S1;
            free(c1);
            free(d);
            return 0;
        }
        if (inj) disarm();
        if (crash && r != (int)n) { free(d); return -1; }
        if (r == FAT_ENOSPC) { free(d); return crash ? -1 : 2; }
        if (r != (int)n) { printf("op%d %s: rc %d\n", step, desc, r); free(d); return 1; }
        if (off + n > M[f].size) { M[f].data = realloc(M[f].data, off + n); if (off > M[f].size) memset(M[f].data + M[f].size, 0, off - M[f].size); M[f].size = off + n; }
        memcpy(M[f].data + off, d, n);
        free(d);
    } else if (k < 72) {                                 /* truncate */
        int f = pick(0, 0);
        if (f < 0) return 0;
        size_t ns = (rnd() % 4 == 0) ? M[f].size + rnd() % 3000 : rnd() % (M[f].size + 1);
        struct fat_ref r0;
        if (vol_ref(f, &r0)) { printf("op%d: file lost\n", step); return 1; }
        snprintf(desc, sizeof desc, "truncate %d to %zu", f, ns);
        int inj = arm();
        int r = fat_truncate(&V, &r0, ns);
        if (inj && disarm() && r < 0) {                 /* the size is the old or the new one, or (growing) something zero-filled in between; a shrink may leak its tail */
            if (settle("truncate", step)) return 1;
            struct fat_ref nr;
            if (vol_ref(f, &nr)) { printf("op%d %s: file lost" "\n", step, desc); return 1; }
            size_t lo = ns < M[f].size ? ns : M[f].size, hi = ns < M[f].size ? M[f].size : ns;
            if (nr.size < lo || nr.size > hi) { printf("op%d %s: error rc %d but size %u" "\n", step, desc, r, nr.size); return 1; }
            if (nr.size > M[f].size) { M[f].data = realloc(M[f].data, nr.size); memset(M[f].data + M[f].size, 0, nr.size - M[f].size); }
            M[f].size = nr.size;
            return 0;
        }
        if (inj) disarm();
        if (crash && r) return -1;
        if (r == FAT_ENOSPC) return crash ? -1 : 2;
        if (r) { printf("op%d %s: rc %d\n", step, desc, r); return 1; }
        if (ns > M[f].size) { M[f].data = realloc(M[f].data, ns); memset(M[f].data + M[f].size, 0, ns - M[f].size); }
        M[f].size = ns;
    } else if (k < 86) {                                 /* rename */
        int i = (rnd() % 2) ? pick(0, 0) : pick(1, 0);
        int p = pick(1, 1);
        if (i < 0 || p < 0) return 0;
        for (int q = p; q > 0; q = M[q].parent) if (q == i) return 0;       /* into itself */
        if (depth(p) >= 3) return 0;
        const char *nm = POOL[rnd() % NPOOL];
        int ex = model_find(p, nm);
        struct fat_ref r0, pr = {0};
        if (vol_ref(i, &r0) || (p && vol_ref(p, &pr))) { printf("op%d: lookup lost\n", step); return 1; }
        snprintf(desc, sizeof desc, "rename %d -> %d/%s", i, p, nm);
        int inj = ex >= 0 ? 0 : arm();
        int r = fat_rename(&V, &r0, p ? pr.first : 0, nm);
        if (inj && disarm() && r < 0) {                 /* it is in the old place or the new one, never both, never neither */
            if (settle("rename", step)) return 1;
            struct fat_ref a, b;
            int old = vol_ref(i, &a) == 0, nw = find_in(p ? pr.first : 0, nm, &b);
            if (old == nw) { printf("op%d %s: error rc %d, old place %d new place %d" "\n", step, desc, r, old, nw); return 1; }
            if (nw) { M[i].parent = p; strcpy(M[i].name, nm); }
            return 0;
        }
        if (inj) disarm();
        if (crash && r) return -1;
        if (ex >= 0 ? r != FAT_EEXIST : r != 0) { printf("op%d %s: rc %d ex=%d\n", step, desc, r, ex); return 1; }
        if (ex < 0) { M[i].parent = p; strcpy(M[i].name, nm); }
    } else {                                             /* unlink / rmdir */
        int i = (rnd() % 3) ? pick(0, 0) : pick(1, 0);
        if (i < 0) return 0;
        struct fat_ref r0;
        if (vol_ref(i, &r0)) { printf("op%d: lookup lost\n", step); return 1; }
        int nonempty = M[i].is_dir && model_children(i);
        snprintf(desc, sizeof desc, "remove %d", i);
        int r = fat_remove(&V, &r0);
        if (crash && r && r != FAT_ENOTEMPTY) return -1;
        if (nonempty ? r != FAT_ENOTEMPTY : r != 0) { printf("op%d %s: rc %d nonempty=%d\n", step, desc, r, nonempty); return 1; }
        if (!nonempty) { free(M[i].data); M[i].used = 0; M[i].data = 0; }
    }
    return 0;
}

static uint32_t count_free(void)
{
    struct fat_vol t;
    if (fat_mount(&t, &IO, 0, g_len / 512)) return 0xFFFFFFFFu;
    uint32_t n = t.free_clusters;
    fat_unmount(&t);
    return n;
}

static int run(const char *img, unsigned seed, int nops, int crash, const char *out_img, const char *out_man)
{
    FILE *f = fopen(img, "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END); g_len = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    g_img = malloc(g_len);
    if (fread(g_img, 1, g_len, f) != g_len) return 2;
    fclose(f);
    rs = seed;
    memset(M, 0, sizeof M);
    M[0].used = 1; M[0].is_dir = 1;
    if (fat_mount(&V, &IO, 0, g_len / 512)) { printf("mount failed\n"); return 1; }
    int bad = 0, skipped = 0;
    for (int step = 0; step < nops; step++) {
        int r = do_op(crash, step);
        if (r < 0) break;
        if (r == 1) { bad++; break; }
        if (r == 2) { skipped++; if (!crash && verify_all()) { bad++; break; } continue; }
        if (!crash) {
            if (verify_all()) { printf("verify failed after op %d\n", step); bad++; break; }
            if (step % 9 == 8 && remount()) { printf("remount failed after op %d\n", step); bad++; break; }
        }
    }
    if (!crash && !bad) { fat_sync(&V); if (remount() || verify_all()) { printf("final remount/verify failed\n"); bad++; } }
    if (crash) { if (g_fail_at < 0) printf("WRITES %ld\n", g_writes); }
    else fat_sync(&V);
    if (!crash) fat_unmount(&V);
    FILE *o = fopen(out_img, "wb");
    fwrite(g_img, 1, g_len, o);
    fclose(o);
    if (out_man && !crash) {
        FILE *m = fopen(out_man, "wb");
        for (int i = 1; i < MAXN; i++) {
            if (!M[i].used) continue;
            char p[512];
            path_of(i, p);
            if (M[i].is_dir) fprintf(m, "%s - -\n", p + 1);
            else fprintf(m, "%s %zu %08x\n", p + 1, M[i].size, crc32(0, M[i].data, M[i].size));
        }
        fclose(m);
    }
    if (!crash) printf("%s ops=%d skipped(no space)=%d writes=%ld\n", bad ? "FAIL" : "OK", nops, skipped, g_writes);
    return bad ? 1 : 0;
}

/* contig <fat12 image>: the first free run is cut by a cluster whose entry straddles two FAT sectors (cluster 341); a plain 100-sector file written there is
 * not contiguous, one written made by fat_create_contig is, and it skips the straddler. */
static int contig_test(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 2;
    g_len = 1474560; g_img = calloc(1, g_len);
    if (fread(g_img, 1, g_len, f) < 512) { fclose(f); return 2; }
    fclose(f);
    if (fat_mount(&V, &IO, 0, g_len / 512)) { printf("mount failed\n"); return 1; }
    static uint8_t buf[100 * 512];
    struct fat_ref pr, fl, a, b;
    uint32_t S = 341;
    int bad = 0;
    if (fat_create(&V, 0, "PROBE", 0, &pr) || fat_write(&V, &pr, 0, buf, 512) != (int)(512)) { printf("probe failed\n"); return 1; }
    uint32_t P = pr.first;
    fat_remove(&V, &pr);
    if (P + 60 >= S) { printf("image too full for the test (first free %u)\n", P); return 1; }
    uint32_t fill = S - 50 - P;                                    /* the free run starts 50 clusters before the straddler */
    static uint8_t big[400 * 512];
    if (fat_create(&V, 0, "FILL", 0, &fl) || fat_write(&V, &fl, 0, big, (size_t)fill * 512) != (int)((size_t)fill * 512)) { printf("fill failed\n"); return 1; }
    uint64_t lba;
    if (fat_create(&V, 0, "PLAIN", 0, &a) || fat_write(&V, &a, 0, buf, sizeof buf) != (int)(sizeof buf)) { printf("plain failed\n"); return 1; }
    if (fat_contig(&V, a.first, sizeof buf, &lba) == 0) { printf("FAIL: the plain file is contiguous, the test would prove nothing\n"); bad = 1; }
    fat_remove(&V, &a);
    if (fat_create_contig(&V, 0, "PANIC.LOG", sizeof buf, &b)) { printf("FAIL: no run found\n"); return 1; }
    if (fat_contig(&V, b.first, sizeof buf, &lba)) { printf("FAIL: the reserved file is not contiguous\n"); bad = 1; }
    if (b.first <= S) { printf("FAIL: it starts at %u, not after the straddler %u\n", b.first, S); bad = 1; }
    struct fat_ref nb;
    if (fat_create_contig(&V, 0, "NOPE.LOG", 5000 * 512, &nb) != FAT_ENOSPC) { printf("FAIL: a run that cannot exist was found\n"); bad = 1; }
    printf("%s contig first=%u\n", bad ? "FAIL" : "OK", b.first);
    return bad;
}

/* contig2 <image> <out_image>: fat_create_contig on any FAT type. A name that exists is refused (FAT_EEXIST, any case) and no second entry appears; a single failing
 * device write (zero_cluster, or whatever write comes first) at every position in and around the call must leave the volume as it was: the free count is back, the
 * file is not there, a retry works and is contiguous, a remount counts the same free clusters (FSInfo on FAT32), and the dumped image passes fatcheck. */
static int contig2_test(const char *path, const char *outp)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 2;
    g_len = 1474560;
    { long sz; fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET); g_len = (size_t)sz; }
    g_img = calloc(1, g_len);
    if (fread(g_img, 1, g_len, f) < 512) { fclose(f); return 2; }
    fclose(f);
    if (fat_mount(&V, &IO, 0, g_len / 512)) { printf("mount failed%s", "\n"); return 1; }
    static uint8_t buf[40 * 512];
    int bad = 0;
    struct fat_ref a, b;
    uint32_t want = sizeof buf / (V.spc * 512u);
    if (fat_create(&V, 0, "DUP.LOG", 0, &a) || fat_write(&V, &a, 0, buf, 3 * 512) != 3 * 512) { printf("dup failed\n"); return 1; }
    fat_sync(&V);
    uint32_t free0 = V.free_clusters;
    int n0 = 0, n1 = 0;
    fat_list(&V, 0, entry_count_cb, &n0);
    if (fat_create_contig(&V, 0, "dup.log", sizeof buf, &b) != FAT_EEXIST) { printf("FAIL: an existing name was not refused\n"); bad = 1; }
    fat_list(&V, 0, entry_count_cb, &n1);
    if (V.free_clusters != free0 || n1 != n0) { printf("FAIL: EEXIST changed the volume (free %u -> %u, entries %d -> %d)\n", free0, V.free_clusters, n0, n1); bad = 1; }
    int fails = 0;
    for (long k = 0; k < (long)want; k++) {                      /* the zeroing writes; a failing commit leaves the state undecided, as for every other FAT call */
        long base = g_writes;
        g_fail_once = base + k;
        int r = fat_create_contig(&V, 0, "PANIC.LOG", sizeof buf, &b);
        g_fail_once = -1;
        if (r == 0) {                                              /* the failing write was not reached (or was a cache write that can be redone): fine, remove it */
            if (V.free_clusters != free0 - want) { printf("FAIL: k=%ld created, free %u, wanted %u\n", k, V.free_clusters, free0 - want); bad = 1; }
            fat_remove(&V, &b);
            fat_sync(&V);
        } else {
            fails++;
            fat_sync(&V);
        }
        if (V.free_clusters != free0 || count_free() != free0) { printf("FAIL: k=%ld rc=%d free %u (live) %u (remount), expected %u\n", k, r, V.free_clusters, count_free(), free0); bad = 1; }
        int n = 0;
        fat_list(&V, 0, entry_count_cb, &n);
        if (n != n0) { printf("FAIL: k=%ld left %d entries, expected %d\n", k, n, n0); bad = 1; }
    }
    uint64_t lba;
    if (fat_create_contig(&V, 0, "PANIC.LOG", sizeof buf, &b) || fat_contig(&V, b.first, sizeof buf, &lba)) { printf("FAIL: the retry did not give a contiguous file\n"); bad = 1; }
    fat_sync(&V);
    if (V.type == 32) {                                             /* the FSInfo count written to the disk is the exact one */
        uint32_t fs = g_img[48] | g_img[49] << 8, v = g_img[fs * 512 + 488] | g_img[fs * 512 + 489] << 8 | g_img[fs * 512 + 490] << 16 | (uint32_t)g_img[fs * 512 + 491] << 24;
        if (v != free0 - want || count_free() != v) { printf("FAIL: FSInfo says %u free, the FAT has %u, expected %u\n", v, count_free(), free0 - want); bad = 1; }
    }
    FILE *o = fopen(outp, "wb");
    if (o) { fwrite(g_img, 1, g_len, o); fclose(o); }
    printf("%s contig2 fails=%d free=%u\n", bad ? "FAIL" : "OK", fails, free0);
    return bad;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "contig")) return contig_test(argv[2]);
    if (argc >= 4 && !strcmp(argv[1], "contig2")) return contig2_test(argv[2], argv[3]);
    if (argc >= 7 && !strcmp(argv[1], "injops")) { g_inject = 1; return run(argv[2], (unsigned)atoi(argv[3]), atoi(argv[4]), 0, argv[5], argv[6]); }
    if (argc >= 7 && !strcmp(argv[1], "ops")) return run(argv[2], (unsigned)atoi(argv[3]), atoi(argv[4]), 0, argv[5], argv[6]);
    if (argc >= 7 && !strcmp(argv[1], "crash")) { g_fail_at = atol(argv[5]); return run(argv[2], (unsigned)atoi(argv[3]), atoi(argv[4]), 1, argv[6], 0); }
    fprintf(stderr, "usage: test_fat_w ops|crash ...\n");
    return 2;
}
