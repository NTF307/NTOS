/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* ZIP extraction: reads the central directory (the end of the file), then each entry's local header. */
#include "zip.h"
#include <string.h>
#include "../image/inflate.h"
#include "../image/image.h"

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | rd16(p + 2) << 16; }

uint32_t zip_crc32(uint32_t crc, const void *p, size_t n)
{
    static const uint32_t T[16] = { 0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
                                    0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C, 0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C };
    const uint8_t *b = p;
    crc = ~crc;
    for (size_t i = 0; i < n; i++) {
        crc ^= b[i];
        crc = (crc >> 4) ^ T[crc & 15];
        crc = (crc >> 4) ^ T[crc & 15];
    }
    return ~crc;
}

/* "a/b/c.txt" from the archive -> checked, '/'-separated, no empty / "." / ".." parts. 0 = safe. */
static int safe_name(const uint8_t *s, size_t n, char *out, size_t cap, int *is_dir)
{
    if (!n || n >= cap) return -1;
    size_t k = 0, part = 0;
    for (size_t i = 0; i < n; i++) {
        char c = (char)s[i];
        if (c == '\\') c = '/';                                  /* some Windows tools wrote backslashes */
        if ((unsigned char)c < 0x20 || c == ':' || c == 0x7F) return -1;   /* control characters, drive letters */
        if (c == '/') {
            if (k == 0) return -1;                               /* absolute path */
            if (part == 0) continue;                             /* "a//b" */
            part = 0;
        } else {
            if (part + 1 >= FS_NAME_MAX) return -1;
            part++;
        }
        out[k++] = c;
    }
    out[k] = 0;
    *is_dir = k > 0 && out[k - 1] == '/';
    if (*is_dir) out[--k] = 0;
    if (!k) return -1;
    for (char *p = out; *p; ) {                                  /* no "." or ".." component */
        char *e = strchr(p, '/');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if ((l == 1 && p[0] == '.') || (l == 2 && p[0] == '.' && p[1] == '.')) return -1;
        p += l + (e ? 1 : 0);
    }
    return 0;
}

/* create every folder of rel (all of it when whole, else all but the last part) under dst */
static int make_dirs(const struct app_fs *fs, const char *dst, const char *rel, int whole)
{
    char path[FS_PATH_MAX];
    size_t dl = strlen(dst), rl = strlen(rel);
    if (dl + 1 + rl + 1 > sizeof path) return -NTOS_EINVAL;
    memcpy(path, dst, dl);
    path[dl] = '/';
    for (size_t i = 0; i <= rl; i++) {
        if (rel[i] == '/' || (rel[i] == 0 && whole)) {
            memcpy(path + dl + 1, rel, i);
            path[dl + 1 + i] = 0;
            struct fs_stat st;
            if (fs->stat(fs->ctx, path, &st) == 0) { if (!st.is_dir) return -NTOS_ENOTDIR; continue; }
            int r = fs->mkdir(fs->ctx, path);
            if (r < 0) return r;
        }
    }
    return 0;
}

struct sink { uint8_t *out; size_t cap, n; int over; };
static int sink_fn(void *ctx, const uint8_t *buf, uint32_t n)
{
    struct sink *s = ctx;
    if (n > s->cap - s->n) { s->over = 1; return 1; }           /* more than the entry said: stop (zip bomb or corrupt) */
    memcpy(s->out + s->n, buf, n);
    s->n += n;
    return 0;
}

int zip_extract_mem(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const uint8_t *d, size_t n,
                    const char *dst, struct zip_result *res)
{
    struct zip_result dummy;
    if (!res) res = &dummy;
    memset(res, 0, sizeof *res);
    if (n < 22) return -NTOS_EINVAL;
    size_t eocd = (size_t)-1, lo = n > 22 + 65535 ? n - 22 - 65535 : 0;
    for (size_t i = n - 22 + 1; i-- > lo; )
        if (rd32(d + i) == 0x06054b50 && i + 22 + rd16(d + i + 20) <= n) { eocd = i; break; }
    if (eocd == (size_t)-1) return -NTOS_EINVAL;
    uint32_t count = rd16(d + eocd + 10), cdsize = rd32(d + eocd + 12), cdoff = rd32(d + eocd + 16);
    if (count == 0xFFFF || cdoff == 0xFFFFFFFFu || cdsize == 0xFFFFFFFFu) return -NTOS_ENOSYS;   /* ZIP64 */
    if (count > ZIP_MAX_ENTRIES || (uint64_t)cdoff + cdsize > eocd) return -NTOS_EINVAL;
    uint64_t total = 0;
    size_t p = cdoff;
    struct ntos_inflate *z = NULL;
    int r = 0;
    for (uint32_t e = 0; e < count; e++) {
        if (p + 46 > eocd || rd32(d + p) != 0x02014b50) { r = -NTOS_EINVAL; break; }
        uint32_t flags = rd16(d + p + 8), method = rd16(d + p + 10), crc = rd32(d + p + 16);
        uint32_t csize = rd32(d + p + 20), usize = rd32(d + p + 24), nlen = rd16(d + p + 28);
        uint32_t xlen = rd16(d + p + 30), clen = rd16(d + p + 32), loff = rd32(d + p + 42);
        if (p + 46 + nlen + xlen + clen > eocd) { r = -NTOS_EINVAL; break; }
        char name[FS_PATH_MAX];
        int is_dir = 0;
        size_t keep = nlen < sizeof res->bad - 1 ? nlen : sizeof res->bad - 1;
        memcpy(res->bad, d + p + 46, keep); res->bad[keep] = 0;
        for (size_t i = 0; i < keep; i++) if ((unsigned char)res->bad[i] < 0x20) res->bad[i] = '?';
        if (safe_name(d + p + 46, nlen, name, sizeof name - 1 - strlen(dst), &is_dir)) { r = -NTOS_EINVAL; break; }
        p += 46 + nlen + xlen + clen;
        if (is_dir) {
            if ((r = make_dirs(fs, dst, name, 1)) < 0) break;
            res->dirs++;
            continue;
        }
        if (flags & 1) { r = -NTOS_ENOSYS; break; }              /* encrypted */
        if (method != 0 && method != 8) { r = -NTOS_ENOSYS; break; }
        if (csize == 0xFFFFFFFFu || usize == 0xFFFFFFFFu || loff == 0xFFFFFFFFu) { r = -NTOS_ENOSYS; break; }
        if (usize > ZIP_MAX_FILE || (total += usize) > ZIP_MAX_TOTAL) { r = -NTOS_ENOSPC; break; }
        if ((uint64_t)loff + 30 > cdoff || rd32(d + loff) != 0x04034b50) { r = -NTOS_EINVAL; break; }
        uint64_t data = (uint64_t)loff + 30 + rd16(d + loff + 26) + rd16(d + loff + 28);
        if (data + csize > cdoff) { r = -NTOS_EINVAL; break; }
        if (method == 0 && csize != usize) { r = -NTOS_EINVAL; break; }
        uint8_t *buf = usize ? ra(rctx, NULL, usize) : NULL;
        if (usize && !buf) { r = -NTOS_ENOMEM; break; }
        if (method == 0) memcpy(buf, d + data, usize);
        else {
            if (!z && !(z = ra(rctx, NULL, sizeof *z))) { if (buf) ra(rctx, buf, 0); r = -NTOS_ENOMEM; break; }
            struct sink s = { buf, usize, 0, 0 };
            ntos_inflate_init(z, d + data, csize, NULL, sink_fn, &s);
            int ir = ntos_inflate(z);
            if (ir < 0 || s.over || s.n != usize) { if (buf) ra(rctx, buf, 0); r = -NTOS_EINVAL; break; }
        }
        if (zip_crc32(0, buf, usize) != crc) { if (buf) ra(rctx, buf, 0); r = -NTOS_EINVAL; break; }
        char path[FS_PATH_MAX];
        r = make_dirs(fs, dst, name, 0);
        if (r >= 0) r = fs_join(path, sizeof path, dst, name) ? -NTOS_EINVAL : 0;
        if (r >= 0) r = fs_write_file(fs, path, buf, usize);
        if (buf) ra(rctx, buf, 0);
        if (r < 0) break;
        res->files++;
    }
    if (z) ra(rctx, z, 0);
    if (r >= 0) res->bad[0] = 0;
    return r < 0 ? r : 0;
}

int zip_extract(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *src, const char *dst,
                struct zip_result *res)
{
    char *data = NULL; size_t n = 0;
    int r = fs_read_file(fs, ra, rctx, src, &data, &n);
    if (r < 0) { if (res) memset(res, 0, sizeof *res); return r; }
    r = zip_extract_mem(fs, ra, rctx, (const uint8_t *)data, n, dst, res);
    ra(rctx, data, 0);
    return r;
}

/* ---- writing: Files > Compress to ZIP ---- */
static void app_copy_bad(struct zip_result *r, const char *name)
{
    size_t l = strlen(name);
    if (l > sizeof r->bad - 1) l = sizeof r->bad - 1;
    memcpy(r->bad, name, l); r->bad[l] = 0;
}
struct zbuf { uint8_t *p; size_t n, cap; };
struct zw { const struct app_fs *fs; fs_realloc_fn ra; void *rctx; struct zbuf o, cd; uint32_t count; uint64_t total; struct zip_result *res; };

static int zput(struct zw *w, struct zbuf *b, const void *d, size_t n)
{
    if (b->n + n > b->cap) {
        size_t nc = b->cap ? b->cap : 4096;
        while (nc < b->n + n) nc *= 2;
        uint8_t *q = w->ra(w->rctx, b->p, nc);
        if (!q) return -NTOS_ENOMEM;
        b->p = q; b->cap = nc;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
    return 0;
}
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v); wr16(p + 2, v >> 16); }

static uint32_t dos_time(uint32_t t)                            /* MS-DOS date << 16 | time, UTC */
{
    int64_t days = t / 86400 + 719468, era = days / 146097, doe = days - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int d = (int)(doy - (153 * mp + 2) / 5 + 1), m = (int)(mp < 10 ? mp + 3 : mp - 9);
    if (m <= 2) y++;
    if (y < 1980) return (1u << 5 | 1u) << 16;                   /* 1980-01-01, the format's first day */
    uint32_t sod = t % 86400;
    return (uint32_t)((y - 1980) << 9 | m << 5 | d) << 16 | (sod / 3600) << 11 | (sod / 60 % 60) << 5 | (sod % 60) / 2;
}

static int zadd(struct zw *w, const char *name, const uint8_t *data, size_t n, uint32_t mtime)
{
    size_t nl = strlen(name);
    if (w->count >= ZIP_MAX_ENTRIES || nl > 0xFFFF) return -NTOS_ENOSPC;
    if (n > ZIP_MAX_FILE || (w->total += n) > ZIP_MAX_TOTAL || w->o.n > 0xF0000000u) return -NTOS_ENOSPC;
    uint8_t *packed = NULL; size_t pn = 0;
    int method = 0;
    if (n >= 64 && ntos_deflate(data, n, w->ra, w->rctx, &packed, &pn) == 0 && pn < n) method = 8;
    const uint8_t *body = method ? packed : data;
    size_t bn = method ? pn : n;
    uint32_t crc = zip_crc32(0, data, n), dt = dos_time(mtime), off = (uint32_t)w->o.n;
    uint8_t lh[30], ch[46];
    memset(lh, 0, sizeof lh); memset(ch, 0, sizeof ch);
    wr32(lh, 0x04034b50); wr16(lh + 4, 20); wr16(lh + 8, (uint32_t)method); wr32(lh + 10, dt);
    wr32(lh + 14, crc); wr32(lh + 18, (uint32_t)bn); wr32(lh + 22, (uint32_t)n); wr16(lh + 26, (uint32_t)nl);
    wr32(ch, 0x02014b50); wr16(ch + 4, 20); wr16(ch + 6, 20); wr16(ch + 10, (uint32_t)method); wr32(ch + 12, dt);
    wr32(ch + 16, crc); wr32(ch + 20, (uint32_t)bn); wr32(ch + 24, (uint32_t)n); wr16(ch + 28, (uint32_t)nl);
    if (nl && name[nl - 1] == '/') wr32(ch + 38, 0x10);          /* MS-DOS directory attribute */
    wr32(ch + 42, off);
    int r = zput(w, &w->o, lh, 30);
    if (!r) r = zput(w, &w->o, name, nl);
    if (!r && bn) r = zput(w, &w->o, body, bn);
    if (!r) r = zput(w, &w->cd, ch, 46);
    if (!r) r = zput(w, &w->cd, name, nl);
    if (packed) w->ra(w->rctx, packed, 0);
    if (!r) w->count++;
    return r;
}

static int zwalk(struct zw *w, const char *path, const char *rel, int depth)
{
    struct fs_stat st;
    int r = w->fs->stat(w->fs->ctx, path, &st);
    if (r < 0) return r;
    char name[FS_PATH_MAX + 1];
    size_t rl = strlen(rel);
    if (rl + 2 > sizeof name) return -NTOS_EINVAL;
    memcpy(name, rel, rl + 1);
    if (!st.is_dir) {
        char *d = NULL; size_t n = 0;
        if ((r = fs_read_file(w->fs, w->ra, w->rctx, path, &d, &n)) < 0) { app_copy_bad(w->res, rel); return r; }
        r = zadd(w, name, (const uint8_t *)d, n, st.mtime);
        w->ra(w->rctx, d, 0);
        if (r == 0) w->res->files++;
        else app_copy_bad(w->res, rel);
        return r;
    }
    if (depth > 32) return -NTOS_EINVAL;
    name[rl] = '/'; name[rl + 1] = 0;
    if ((r = zadd(w, name, NULL, 0, st.mtime)) < 0) return r;
    w->res->dirs++;
    struct fs_dirent *v = NULL; int cnt = 0;
    if ((r = fs_list_dir(w->fs, w->ra, w->rctx, path, &v, &cnt)) < 0) return r;
    for (int i = 0; i < cnt && r >= 0; i++) {
        char cp[FS_PATH_MAX], cr[FS_PATH_MAX];
        if (fs_join(cp, sizeof cp, path, v[i].name) || fs_join(cr, sizeof cr, rel, v[i].name)) { r = -NTOS_EINVAL; break; }
        r = zwalk(w, cp, cr, depth + 1);
    }
    if (v) w->ra(w->rctx, v, 0);
    return r;
}

int zip_create(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *src, const char *out, struct zip_result *res)
{
    struct zip_result dummy;
    if (!res) res = &dummy;
    memset(res, 0, sizeof *res);
    struct zw w = { fs, ra, rctx, { 0, 0, 0 }, { 0, 0, 0 }, 0, 0, res };
    int r = zwalk(&w, src, fs_base(src), 0);
    if (r >= 0) {
        uint8_t e[22];
        memset(e, 0, sizeof e);
        wr32(e, 0x06054b50); wr16(e + 8, w.count); wr16(e + 10, w.count);
        wr32(e + 12, (uint32_t)w.cd.n); wr32(e + 16, (uint32_t)w.o.n);
        r = zput(&w, &w.o, w.cd.p, w.cd.n);
        if (!r) r = zput(&w, &w.o, e, sizeof e);
        if (!r) r = fs_write_file(fs, out, w.o.p, w.o.n);
    }
    if (w.o.p) ra(rctx, w.o.p, 0);
    if (w.cd.p) ra(rctx, w.cd.p, 0);
    if (r >= 0) res->bad[0] = 0;
    return r < 0 ? r : 0;
}
