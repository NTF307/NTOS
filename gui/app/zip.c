/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* ZIP extraction: reads the central directory (the end of the file), then each entry's local header. */
#include "zip.h"
#include <string.h>
#include "../image/inflate.h"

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
