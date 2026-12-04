/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* FAT12/16/32: mount, directory listing (8.3 + long names), file reads. See fat.h. */
#include "fat.h"
#include <string.h>

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* ---- sector cache (direct mapped) ---------------------------------------------------------- */
static uint8_t *sec_get(struct fat_vol *v, uint32_t rel)        /* volume-relative sector -> cached copy */
{
    uint64_t lba = v->base + rel;
    unsigned i = (unsigned)(lba % FAT_CACHE_SECTORS);
    uint8_t *p = v->cdata + (size_t)i * 512;
    if (v->ctag[i] != lba + 1) {
        v->ctag[i] = 0;
        if (v->io.read(v->io.ctx, lba, 1, p)) return 0;
        v->ctag[i] = lba + 1;
    }
    return p;
}

/* ---- FAT access ---------------------------------------------------------------------------- */
/* Next cluster after c: >= 2 a valid cluster, 0 = end of chain, negative = error. */
static int32_t fat_next(struct fat_vol *v, uint32_t c)
{
    if (c < 2 || c >= v->nclusters + 2) return FAT_ECORRUPT;
    uint32_t off = v->type == 12 ? c + c / 2 : v->type == 16 ? c * 2 : c * 4;
    uint32_t sec = v->reserved + off / 512, in = off % 512;
    if (sec >= v->reserved + v->fat_sectors) return FAT_ECORRUPT;
    uint8_t *p = sec_get(v, sec);
    if (!p) return FAT_EIO;
    uint32_t e;
    if (v->type == 12) {
        uint32_t lo = p[in], hi;
        if (in == 511) {
            uint8_t *q = sec_get(v, sec + 1);
            if (!q) return FAT_EIO;
            p = sec_get(v, sec);                       /* the second read may have evicted the first */
            if (!p) return FAT_EIO;
            hi = q[0];
        } else hi = p[in + 1];
        e = lo | hi << 8;
        e = (c & 1) ? e >> 4 : e & 0xFFF;
        if (e >= 0xFF8) return 0;
        if (e == 0xFF7) return FAT_ECORRUPT;
    } else if (v->type == 16) {
        e = le16(p + in);
        if (e >= 0xFFF8) return 0;
        if (e == 0xFFF7) return FAT_ECORRUPT;
    } else {
        e = le32(p + in) & 0x0FFFFFFF;
        if (e >= 0x0FFFFFF8) return 0;
        if (e == 0x0FFFFFF7) return FAT_ECORRUPT;
    }
    if (e < 2 || e >= v->nclusters + 2) return FAT_ECORRUPT;   /* 0 = free cluster inside a chain */
    return (int32_t)e;
}

static uint32_t clus_sector(const struct fat_vol *v, uint32_t c) { return v->data_start + (c - 2) * v->spc; }

/* cluster number of the idx-th cluster of the chain starting at first; negative on error/short chain */
static int32_t chain_at(struct fat_vol *v, uint32_t first, uint32_t idx)
{
    uint32_t c = first, i = 0;
    if (v->hint_first == first && v->hint_cl && v->hint_idx <= idx) { c = v->hint_cl; i = v->hint_idx; }
    for (; i < idx; i++) {
        int32_t n = fat_next(v, c);
        if (n < 0) return n;
        if (n == 0) return FAT_ECORRUPT;               /* chain shorter than the file size says */
        c = (uint32_t)n;
        if (i > v->nclusters) return FAT_ECORRUPT;     /* a chain can't be longer than the volume: loop */
    }
    v->hint_first = first; v->hint_idx = idx; v->hint_cl = c;
    return (int32_t)c;
}

int fat_read(struct fat_vol *v, uint32_t first, uint32_t size, uint64_t off, void *buf, size_t n)
{
    if (off >= size || !n) return 0;
    if (n > size - off) n = (size_t)(size - off);
    if (first < 2) return FAT_ECORRUPT;
    uint32_t csz = (uint32_t)v->spc * 512;
    uint8_t *out = buf;
    size_t done = 0;
    uint32_t idx = (uint32_t)(off / csz);
    int32_t c = chain_at(v, first, idx);
    if (c < 0) return c;
    while (done < n) {
        uint32_t co = (uint32_t)((off + done) % csz);
        size_t chunk = csz - co;
        if (chunk > n - done) chunk = n - done;
        uint32_t csec = clus_sector(v, (uint32_t)c);
        size_t k = 0;
        while (k < chunk) {
            uint32_t cur = co + (uint32_t)k, so = cur % 512;
            size_t m = 512 - so;
            if (m > chunk - k) m = chunk - k;
            if (so == 0 && m == 512) {                 /* whole sectors: straight into the caller's buffer */
                uint32_t ns = (uint32_t)((chunk - k) / 512);
                if (v->io.read(v->io.ctx, v->base + csec + cur / 512, ns, out + done + k)) return FAT_EIO;
                m = (size_t)ns * 512;
            } else {
                uint8_t *p = sec_get(v, csec + cur / 512);
                if (!p) return FAT_EIO;
                memcpy(out + done + k, p + so, m);
            }
            k += m;
        }
        done += chunk;
        if (done < n) {
            int32_t nx = fat_next(v, (uint32_t)c);
            if (nx < 0) return nx;
            if (nx == 0) return FAT_ECORRUPT;
            c = nx;
            idx++;
            v->hint_first = first; v->hint_idx = idx; v->hint_cl = (uint32_t)c;
        }
    }
    return (int)done;
}

/* ---- directories --------------------------------------------------------------------------- */
static unsigned lfn_sum(const uint8_t *sn)
{
    unsigned s = 0;
    for (int i = 0; i < 11; i++) s = ((((s & 1) << 7) | (s >> 1)) + sn[i]) & 0xFF;
    return s & 0xFF;
}

static uint64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    int era = y / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (uint64_t)((int64_t)era * 146097 + (int64_t)doe - 719468);
}

static uint64_t fat_time(uint16_t date, uint16_t tm)
{
    unsigned d = date & 31, mo = (date >> 5) & 15, y = 1980 + (date >> 9);
    unsigned h = tm >> 11, mi = (tm >> 5) & 63, s = (tm & 31) * 2;
    if (!d || !mo || mo > 12 || d > 31 || h > 23 || mi > 59 || s > 59) return 0;
    return days_from_civil((int)y, mo, d) * 86400 + h * 3600 + mi * 60 + s;
}

static size_t put_utf8(char *o, size_t pos, uint32_t cp)
{
    if (cp < 0x80) { o[pos++] = (char)cp; }
    else if (cp < 0x800) { o[pos++] = (char)(0xC0 | cp >> 6); o[pos++] = (char)(0x80 | (cp & 63)); }
    else { o[pos++] = (char)(0xE0 | cp >> 12); o[pos++] = (char)(0x80 | ((cp >> 6) & 63)); o[pos++] = (char)(0x80 | (cp & 63)); }
    return pos;
}

static void short_name(const uint8_t *e, char *out)
{
    size_t n = 0;
    int lc_base = e[12] & 0x08, lc_ext = e[12] & 0x10;
    for (int i = 0; i < 8 && e[i] != ' '; i++) {
        uint8_t c = e[i];
        if (i == 0 && c == 0x05) c = 0xE5;
        if (c >= 0x80) c = '?';
        else if (lc_base && c >= 'A' && c <= 'Z') c = (uint8_t)(c + 32);
        out[n++] = (char)c;
    }
    if (e[8] != ' ') {
        out[n++] = '.';
        for (int i = 8; i < 11 && e[i] != ' '; i++) {
            uint8_t c = e[i];
            if (c >= 0x80) c = '?';
            else if (lc_ext && c >= 'A' && c <= 'Z') c = (uint8_t)(c + 32);
            out[n++] = (char)c;
        }
    }
    out[n] = 0;
}

int fat_list(struct fat_vol *v, uint32_t dir, int (*cb)(void *, const struct fat_dirent *), void *arg)
{
    static const uint8_t lfn_pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    struct fat_dirent *de = v->io.alloc(sizeof *de);
    if (!de) return FAT_ENOMEM;
    uint16_t lname[20 * 13];
    int lfn_n = 0, lfn_ok = 0, lfn_next = 0;
    unsigned lfn_crc = 0;
    int r = 0;
    int fixed = dir == 0 && v->type != 32;
    uint32_t cl = dir ? dir : v->root_cluster;
    uint32_t steps = 0;
    if (!fixed && (cl < 2 || cl >= v->nclusters + 2)) { r = FAT_ECORRUPT; goto out; }
    uint32_t nsec_chunk = fixed ? v->root_sectors : v->spc;
    uint32_t sec = fixed ? v->reserved + v->nfats * v->fat_sectors : clus_sector(v, cl);
    for (;;) {
        for (uint32_t s = 0; s < nsec_chunk; s++) {
            uint8_t *p = sec_get(v, sec + s);
            if (!p) { r = FAT_EIO; goto out; }
            for (int k = 0; k < 512; k += 32) {
                uint8_t e[32];
                memcpy(e, p + k, 32);
                if (e[0] == 0x00) goto out;                      /* end of directory */
                if (e[0] == 0xE5) { lfn_ok = 0; continue; }
                if ((e[11] & 0x3F) == 0x0F) {                    /* long-name fragment */
                    unsigned ord = e[0] & 0x3F;
                    if (e[0] & 0x40) { lfn_n = (int)ord; lfn_ok = ord >= 1 && ord <= 20; lfn_next = (int)ord; lfn_crc = e[13]; }
                    else if (!lfn_ok || (int)ord != lfn_next - 1 || e[13] != lfn_crc) { lfn_ok = 0; continue; }
                    else lfn_next = (int)ord;
                    if (lfn_ok)
                        for (int i = 0; i < 13; i++) lname[(ord - 1) * 13 + (unsigned)i] = le16(e + lfn_pos[i]);
                    continue;
                }
                if (e[11] & 0x08) { lfn_ok = 0; continue; }       /* volume label */
                if (e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '))) { lfn_ok = 0; continue; }
                memset(de, 0, sizeof *de);
                if (lfn_ok && lfn_next == 1 && lfn_sum(e) == lfn_crc) {
                    size_t pos = 0;
                    for (int i = 0; i < lfn_n * 13 && lname[i] != 0 && lname[i] != 0xFFFF; i++) {
                        uint32_t cp = lname[i];
                        if (cp >= 0xD800 && cp < 0xE000) cp = '?';
                        if (pos + 3 > FAT_NAME_MAX) break;
                        pos = put_utf8(de->name, pos, cp);
                    }
                    de->name[pos] = 0;
                    if (!pos) short_name(e, de->name);
                } else short_name(e, de->name);
                lfn_ok = 0;
                de->attr = e[11];
                de->cluster = (uint32_t)le16(e + 26) | (v->type == 32 ? (uint32_t)le16(e + 20) << 16 : 0);
                de->size = (de->attr & FAT_ATTR_DIR) ? 0 : le32(e + 28);
                de->mtime = fat_time(le16(e + 24), le16(e + 22));
                if (de->cluster && (de->cluster < 2 || de->cluster >= v->nclusters + 2)) continue;   /* bogus entry: skip */
                if (de->attr & FAT_ATTR_DIR && !de->cluster) continue;
                r = cb(arg, de);
                if (r) goto out;
                p = sec_get(v, sec + s);                          /* cb may have used the cache (re-entrant walks) */
                if (!p) { r = FAT_EIO; goto out; }
            }
        }
        if (fixed) break;
        int32_t nx = fat_next(v, cl);
        if (nx < 0) { r = nx; goto out; }
        if (nx == 0) break;
        if (++steps > v->nclusters) { r = FAT_ECORRUPT; goto out; }
        cl = (uint32_t)nx;
        sec = clus_sector(v, cl);
    }
out:
    v->io.release(de);
    return r;
}

/* ---- mount --------------------------------------------------------------------------------- */
int fat_mount(struct fat_vol *v, const struct fat_io *io, uint64_t base, uint64_t nsect)
{
    uint8_t b[512];
    memset(v, 0, sizeof *v);
    v->io = *io;
    v->base = base;
    v->free_clusters = 0xFFFFFFFFu;
    if (!io->read || !io->alloc || !io->release) return FAT_EINVAL;
    if (io->read(io->ctx, base, 1, b)) return FAT_EIO;
    if (b[510] != 0x55 || b[511] != 0xAA) return FAT_EINVAL;
    if (le16(b + 11) != 512) return FAT_EINVAL;
    uint32_t spc = b[13], rsv = le16(b + 14), nf = b[16], rootent = le16(b + 17);
    uint32_t tot = le16(b + 19) ? le16(b + 19) : le32(b + 32);
    uint32_t fsz = le16(b + 22) ? le16(b + 22) : le32(b + 36);
    if (!spc || (spc & (spc - 1)) || spc > 128 || !rsv || (nf != 1 && nf != 2) || !fsz || !tot) return FAT_EINVAL;
    if (nsect && tot > nsect) return FAT_EINVAL;
    uint32_t rootsec = (rootent * 32 + 511) / 512;
    uint64_t meta = (uint64_t)rsv + (uint64_t)nf * fsz + rootsec;
    if (meta >= tot) return FAT_EINVAL;
    uint32_t ncl = (uint32_t)((tot - meta) / spc);
    v->type = ncl < 4085 ? 12 : ncl < 65525 ? 16 : 32;
    if ((v->type == 32) != (le16(b + 22) == 0)) return FAT_EINVAL;          /* FAT32 has 32-bit FAT size, others 16-bit */
    if (v->type == 32 && (rootent || le16(b + 42))) return FAT_EINVAL;      /* root entries must be 0; version 0.0 */
    if (v->type != 32 && !rootent) return FAT_EINVAL;
    uint64_t need = (uint64_t)(ncl + 2) * (v->type == 12 ? 3 : v->type == 16 ? 4 : 8) / 2;   /* bytes of FAT used */
    if ((uint64_t)fsz * 512 < need) return FAT_EINVAL;
    v->spc = (uint8_t)spc; v->nfats = (uint8_t)nf; v->reserved = rsv; v->fat_sectors = fsz;
    v->root_entries = rootent; v->root_sectors = rootsec; v->nclusters = ncl;
    v->data_start = (uint32_t)meta;
    if (v->type == 32) {
        v->root_cluster = le32(b + 44);
        if (v->root_cluster < 2 || v->root_cluster >= ncl + 2) return FAT_EINVAL;
        v->serial = le32(b + 67);
        memcpy(v->label, b + 71, 11);
    } else {
        v->serial = le32(b + 39);
        memcpy(v->label, b + 43, 11);
    }
    int ll = 11;
    while (ll > 0 && v->label[ll - 1] == ' ') ll--;
    v->label[ll] = 0;
    v->ro = io->write ? 0 : 1;
    v->cdata = io->alloc(FAT_CACHE_SECTORS * 512);
    if (!v->cdata) return FAT_ENOMEM;
    /* free-space count: one pass over the FAT (cheap for FAT12/16 and typical FAT32 sizes) */
    if (ncl <= (1u << 20)) {
        uint32_t fr = 0;
        for (uint32_t c = 2; c < ncl + 2; c++) {
            uint32_t off = v->type == 12 ? c + c / 2 : v->type == 16 ? c * 2 : c * 4;
            uint8_t *p = sec_get(v, rsv + off / 512);
            if (!p) { fr = 0xFFFFFFFFu; break; }
            uint32_t in = off % 512, e;
            if (v->type == 12) {
                uint32_t hi;
                if (in == 511) { uint8_t *q = sec_get(v, rsv + off / 512 + 1); if (!q) { fr = 0xFFFFFFFFu; break; } p = sec_get(v, rsv + off / 512); hi = q[0]; }
                else hi = p[in + 1];
                e = p[in] | hi << 8;
                e = (c & 1) ? e >> 4 : e & 0xFFF;
            } else if (v->type == 16) e = le16(p + in);
            else e = le32(p + in) & 0x0FFFFFFF;
            if (e == 0) fr++;
        }
        v->free_clusters = fr;
    }
    return 0;
}

void fat_unmount(struct fat_vol *v)
{
    if (v->cdata) v->io.release(v->cdata);
    v->cdata = 0;
}

uint64_t fat_total_bytes(const struct fat_vol *v) { return (uint64_t)v->nclusters * v->spc * 512; }
uint64_t fat_free_bytes(const struct fat_vol *v)
{
    return v->free_clusters == 0xFFFFFFFFu ? 0 : (uint64_t)v->free_clusters * v->spc * 512;
}

int fat_name_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return *a == *b;
}
