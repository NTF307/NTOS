/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* FAT12/16/32: mount, directory listing (8.3 + long names), file reads and writes. See fat.h.
 *
 * Write ordering (crash safety): every public write call ends in commit(), which writes
 *   1. data sectors (also zeroed new directory clusters),  2. FAT sectors: copy 1 for all, then copy 2,
 *   3. directory sectors,  with a device barrier between the phases. Creating/extending therefore
 *   never leaves a directory entry pointing at a cluster the FAT still calls free; deleting marks the
 *   directory entry first and frees the chain in a second commit, so a crash leaks clusters (harmless,
 *   a lost chain) instead of cross-linking them. A cache slot evicted early keeps this order.
 *   Inside the FAT phase a sector is written only after every dirty FAT sector holding a cluster it links to
 *   (flush_fat), and FAT12 clusters whose 12-bit entry straddles two sectors are never allocated (alloc_cluster):
 *   no write order makes a torn entry harmless. Bursts of whole clusters go to the device as one run. */
#include "fat.h"
#include <string.h>

enum { K_DATA, K_FAT, K_DIR };

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void st16(uint8_t *p, uint32_t x) { p[0] = (uint8_t)x; p[1] = (uint8_t)(x >> 8); }
static void st32(uint8_t *p, uint32_t x) { st16(p, x); st16(p + 2, x >> 16); }

/* ---- sector cache (direct mapped, write-back) ---------------------------------------------- */
static int write_sector(struct fat_vol *v, uint32_t rel, const uint8_t *p, int mirror)
{
    if (!v->io.write) return FAT_ERO;
    if (v->io.write(v->io.ctx, v->base + rel, 1, p)) return FAT_EIO;
    if (mirror && v->nfats == 2 && rel >= v->reserved && rel < v->reserved + v->fat_sectors)
        if (v->io.write(v->io.ctx, v->base + rel + v->fat_sectors, 1, p)) return FAT_EIO;
    return 0;
}

static void barrier(struct fat_vol *v) { if (v->io.flush) v->io.flush(v->io.ctx); }

/* FAT sectors are written so that no sector ever reaches the disk before the sector holding a cluster it links to:
 * a chain link c -> n must not be durable while n's own entry (which says "in use") is still the old "free" on disk.
 * Cache slot order knows nothing about that, so before writing a FAT sector we write first every dirty FAT sector
 * that contains a cluster this one points to (only a cycle of such dependencies, i.e. a chain that hops back and
 * forth between two FAT sectors, is written in slot order). */
static unsigned fat_deps(struct fat_vol *v, unsigned i, unsigned *dep)
{
    uint32_t sec = (uint32_t)(v->ctag[i] - 1 - v->base) - v->reserved;       /* index of this sector inside the FAT */
    const uint8_t *p = v->cdata + (size_t)i * 512;
    uint32_t lo, hi, step;                                                   /* clusters whose entry starts in this sector */
    unsigned nd = 0;
    if (v->type == 12) { lo = (sec * 512 * 2 + 2) / 3; hi = ((sec + 1) * 512 * 2 + 2) / 3; step = 1; if (lo) lo--; }
    else if (v->type == 16) { lo = sec * 256; hi = lo + 256; step = 1; }
    else { lo = sec * 128; hi = lo + 128; step = 1; }
    for (uint32_t c = lo; c < hi; c += step) {
        uint32_t val;
        if (v->type == 12) {
            uint32_t off = c + c / 2;
            int32_t b0 = -1, b1 = -1;
            for (int k = 0; k < 2; k++) {
                int64_t ro = (int64_t)off + k - (int64_t)sec * 512;          /* byte offset relative to this sector */
                int32_t val8 = -1;
                if (ro >= 0 && ro < 512) val8 = p[ro];
                else {                                                       /* neighbouring FAT sector, if it is cached */
                    int64_t ns = (int64_t)sec + (ro < 0 ? -1 : 1);
                    if (ns >= 0 && ns < (int64_t)v->fat_sectors) {
                        uint64_t lba = v->base + v->reserved + (uint64_t)ns;
                        unsigned j = (unsigned)(lba % FAT_CACHE_SECTORS);
                        if (v->ctag[j] == lba + 1) val8 = v->cdata[(size_t)j * 512 + (uint32_t)(ro < 0 ? ro + 512 : ro - 512)];
                    }
                }
                if (k) b1 = val8; else b0 = val8;
            }
            if (b0 < 0 || b1 < 0) continue;
            uint32_t e = (uint32_t)b0 | (uint32_t)b1 << 8;
            val = (c & 1) ? e >> 4 : e & 0xFFF;
        } else {
            uint32_t in = v->type == 16 ? (c - lo) * 2 : (c - lo) * 4;
            val = v->type == 16 ? le16(p + in) : le32(p + in) & 0x0FFFFFFF;
        }
        if (val < 2 || val >= v->nclusters + 2) continue;
        uint32_t off = v->type == 12 ? val + val / 2 : v->type == 16 ? val * 2 : val * 4;
        uint32_t ts_last = v->type == 12 ? (off + 1) / 512 : off / 512;
        for (uint32_t ts = off / 512; ts <= ts_last; ts++) {                                 /* a FAT12 entry can straddle two sectors */
            if (ts == sec) continue;
            uint64_t lba = v->base + v->reserved + ts;
            unsigned j = (unsigned)(lba % FAT_CACHE_SECTORS);
            if (v->ctag[j] != lba + 1 || v->cdirty[j] != K_FAT + 1) continue;
            unsigned k = 0;
            while (k < nd && dep[k] != j) k++;
            if (k == nd && nd < FAT_CACHE_SECTORS) dep[nd++] = j;
        }
    }
    return nd;
}

static int fat_flush_slot(struct fat_vol *v, unsigned i, uint32_t *seen, int copy2)
{
    unsigned dep[FAT_CACHE_SECTORS];
    int r = 0, e;
    *seen |= 1u << i;
    unsigned nd = fat_deps(v, i, dep);
    for (unsigned k = 0; k < nd; k++)
        if (!(*seen & (1u << dep[k]))) { e = fat_flush_slot(v, dep[k], seen, copy2); if (e) r = e; }
    if (r) return r;                                               /* a sector this one links to is not on the disk: writing the link would make a chain run into a free cluster */
    uint32_t rel = (uint32_t)(v->ctag[i] - 1 - v->base);
    if (copy2) e = v->io.write(v->io.ctx, v->base + rel + v->fat_sectors, 1, v->cdata + (size_t)i * 512) ? FAT_EIO : 0;
    else e = write_sector(v, rel, v->cdata + (size_t)i * 512, 0);
    return e ? e : r;
}

static int flush_fat(struct fat_vol *v)
{
    int r = 0;
    for (int copy2 = 0; copy2 < (v->nfats == 2 ? 2 : 1); copy2++) {   /* copy 2 only after all of copy 1 */
        uint32_t seen = 0;
        for (unsigned i = 0; i < FAT_CACHE_SECTORS; i++) {
            if (v->cdirty[i] != K_FAT + 1 || (seen & (1u << i))) continue;
            int e = fat_flush_slot(v, i, &seen, copy2);
            if (e) {
                r = e;
                if (!copy2) for (unsigned j = 0; j < FAT_CACHE_SECTORS; j++) if ((seen & (1u << j)) && v->cdirty[j] == K_FAT + 1) { v->cdirty[j] = 0; v->ctag[j] = 0; }
            }
        }
    }
    for (unsigned i = 0; i < FAT_CACHE_SECTORS; i++) if (v->cdirty[i] == K_FAT + 1) v->cdirty[i] = 0;
    return r;
}

static int flush_kind(struct fat_vol *v, int kind)
{
    if (kind == K_FAT) return flush_fat(v);
    int r = 0;
    for (unsigned i = 0; i < FAT_CACHE_SECTORS; i++) {
        if (v->cdirty[i] != kind + 1) continue;
        uint32_t rel = (uint32_t)(v->ctag[i] - 1 - v->base);
        int e = write_sector(v, rel, v->cdata + (size_t)i * 512, 0);
        if (e) { r = e; v->cdirty[i] = 0; v->ctag[i] = 0; continue; }
    }
    for (unsigned i = 0; i < FAT_CACHE_SECTORS; i++) if (v->cdirty[i] == kind + 1) v->cdirty[i] = 0;
    return r;
}

static void recount_free(struct fat_vol *v);

static int commit(struct fat_vol *v)
{
    int r = flush_kind(v, K_DATA), e;
    if (v->evict_err) { if (!r) r = v->evict_err; v->evict_err = 0; }   /* a write that failed when its sector was evicted */
    if (r) {                                     /* data (or an evicted sector) did not reach the disk: neither the table nor the entries that would promise it may follow; forget them, the disk stays as it was */
        for (unsigned i = 0; i < FAT_CACHE_SECTORS; i++) if (v->cdirty[i] == K_FAT + 1 || v->cdirty[i] == K_DIR + 1) { v->cdirty[i] = 0; v->ctag[i] = 0; }
        v->hint_cl = 0;
        recount_free(v);
        return r;
    }
    e = flush_kind(v, K_FAT); if (e) r = e;
    barrier(v);
    if (e) {                                     /* the table could not be written: directory entries must not point at clusters it does not show as taken; forget them */
        for (unsigned i = 0; i < FAT_CACHE_SECTORS; i++) if (v->cdirty[i] == K_DIR + 1) { v->cdirty[i] = 0; v->ctag[i] = 0; }
    } else {
        e = flush_kind(v, K_DIR); if (e) r = e;
        barrier(v);
    }
    if (r) recount_free(v);          /* a failed flush drops the sectors it could not write: the running free count no longer matches the table on the disk */
    return r;
}

static void evict(struct fat_vol *v, unsigned i)
{
    int k = v->cdirty[i] - 1, e = 0, x;
    if (k < 0) return;
    if (k >= K_FAT && (x = flush_kind(v, K_DATA))) e = x;
    if (k >= K_DIR && (x = flush_kind(v, K_FAT))) e = x;
    if (k == K_FAT && (x = flush_fat(v))) e = x;                  /* ordered, together with everything it depends on */
    if (v->cdirty[i]) {
        if ((x = write_sector(v, (uint32_t)(v->ctag[i] - 1 - v->base), v->cdata + (size_t)i * 512, 0))) e = x;
        v->cdirty[i] = 0;
    }
    if (e && !v->evict_err) v->evict_err = e;                     /* the sector is gone from the cache: the next commit must say so */
}

static uint8_t *sec_get(struct fat_vol *v, uint32_t rel)        /* volume-relative sector -> cached copy */
{
    uint64_t lba = v->base + rel;
    unsigned i = (unsigned)(lba % FAT_CACHE_SECTORS);
    uint8_t *p = v->cdata + (size_t)i * 512;
    if (v->ctag[i] != lba + 1) {
        evict(v, i);
        v->ctag[i] = 0;
        if (v->io.read(v->io.ctx, lba, 1, p)) return 0;
        v->ctag[i] = lba + 1;
    }
    return p;
}

static void sec_dirty(struct fat_vol *v, uint32_t rel, int kind)   /* call right after sec_get + modification */
{
    unsigned i = (unsigned)((v->base + rel) % FAT_CACHE_SECTORS);
    if (v->ctag[i] == v->base + rel + 1 && v->cdirty[i] < kind + 1) v->cdirty[i] = (uint8_t)(kind + 1);
}

/* whole sectors straight to the device; drops any cached copy */
static int write_data(struct fat_vol *v, uint32_t rel, uint32_t n, const uint8_t *buf)
{
    if (!v->io.write) return FAT_ERO;
    for (uint32_t k = 0; k < n; k++) {
        unsigned i = (unsigned)((v->base + rel + k) % FAT_CACHE_SECTORS);
        if (v->ctag[i] == v->base + rel + k + 1) { v->ctag[i] = 0; v->cdirty[i] = 0; }
    }
    return v->io.write(v->io.ctx, v->base + rel, n, buf) ? FAT_EIO : 0;
}

/* ---- FAT access ---------------------------------------------------------------------------- */
#define RAW_ERR 0xFFFFFFFFu
static uint32_t fat_raw(struct fat_vol *v, uint32_t c)         /* masked table entry of cluster c */
{
    uint32_t off = v->type == 12 ? c + c / 2 : v->type == 16 ? c * 2 : c * 4;
    uint32_t sec = v->reserved + off / 512, in = off % 512;
    if (sec >= v->reserved + v->fat_sectors) return RAW_ERR;
    uint8_t *p = sec_get(v, sec);
    if (!p) return RAW_ERR;
    if (v->type == 12) {
        uint32_t lo = p[in], hi;
        if (in == 511) {
            uint8_t *q = sec_get(v, sec + 1);
            if (!q) return RAW_ERR;
            hi = q[0];
        } else hi = p[in + 1];
        uint32_t e = lo | hi << 8;
        return (c & 1) ? e >> 4 : e & 0xFFF;
    }
    return v->type == 16 ? le16(p + in) : le32(p + in) & 0x0FFFFFFF;
}

static uint32_t eoc(const struct fat_vol *v) { return v->type == 12 ? 0xFFF : v->type == 16 ? 0xFFFF : 0x0FFFFFFF; }

static void mark_dirty(struct fat_vol *v);
static int fat_put(struct fat_vol *v, uint32_t c, uint32_t val)
{
    if (v->ro) return FAT_ERO;
    if (v->evict_err) return FAT_EIO;                      /* a table sector was lost when it was evicted: the cache is behind what we did, stop before two files get one cluster */
    mark_dirty(v);
    uint32_t off = v->type == 12 ? c + c / 2 : v->type == 16 ? c * 2 : c * 4;
    uint32_t sec = v->reserved + off / 512, in = off % 512;
    if (sec >= v->reserved + v->fat_sectors) return FAT_ECORRUPT;
    uint8_t *p = sec_get(v, sec);
    if (!p) return FAT_EIO;
    if (v->type == 12) {
        if (c & 1) p[in] = (uint8_t)((p[in] & 0x0F) | ((val & 0xF) << 4));
        else p[in] = (uint8_t)val;
        sec_dirty(v, sec, K_FAT);
        uint8_t *q = p + in + 1;
        uint32_t qs = sec;
        if (in == 511) { q = sec_get(v, sec + 1); qs = sec + 1; if (!q) return FAT_EIO; }
        if (c & 1) *q = (uint8_t)(val >> 4);
        else *q = (uint8_t)((*q & 0xF0) | ((val >> 8) & 0xF));
        sec_dirty(v, qs, K_FAT);
    } else if (v->type == 16) {
        st16(p + in, val);
        sec_dirty(v, sec, K_FAT);
    } else {
        st32(p + in, (le32(p + in) & 0xF0000000u) | (val & 0x0FFFFFFF));
        sec_dirty(v, sec, K_FAT);
    }
    return 0;
}

/* Next cluster after c: >= 2 a valid cluster, 0 = end of chain, negative = error. */
static int32_t fat_next(struct fat_vol *v, uint32_t c)
{
    if (c < 2 || c >= v->nclusters + 2) return FAT_ECORRUPT;
    uint32_t e = fat_raw(v, c);
    if (e == RAW_ERR) return FAT_EIO;
    if (v->type == 12 ? e >= 0xFF8 : v->type == 16 ? e >= 0xFFF8 : e >= 0x0FFFFFF8) return 0;
    if (v->type == 12 ? e == 0xFF7 : v->type == 16 ? e == 0xFFF7 : e == 0x0FFFFFF7) return FAT_ECORRUPT;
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
        if (co == 0 && chunk == csz) {                   /* whole clusters: read a run of adjacent ones with one device call */
            uint32_t run = 1;
            size_t rem = n - done - csz;
            while (rem >= csz && run * csz < 65536) {
                int32_t nx = fat_next(v, (uint32_t)c + run - 1);
                if (nx != c + (int32_t)run) break;       /* also stops on errors/EOC: the normal path reports them */
                run++; rem -= csz;
            }
            if (run > 1) chunk = (size_t)run * csz;
        }
        size_t k = 0;
        while (k < chunk) {
            uint32_t cur = co + (uint32_t)k, so = cur % 512;
            size_t m = 512 - so;
            if (m > chunk - k) m = chunk - k;
            if (so == 0 && m == 512) {                 /* whole sectors: straight into the caller's buffer */
                uint32_t ns = (uint32_t)((chunk - k) / 512);
                if (v->io.read(v->io.ctx, v->base + csec + cur / 512, ns, out + done + k)) return FAT_EIO;
                for (uint32_t s = 0; s < ns; s++) {    /* dirty cached copies (none outside a write call) win */
                    unsigned ci = (unsigned)((v->base + csec + cur / 512 + s) % FAT_CACHE_SECTORS);
                    if (v->cdirty[ci] && v->ctag[ci] == v->base + csec + cur / 512 + s + 1) memcpy(out + done + k + (size_t)s * 512, v->cdata + (size_t)ci * 512, 512);
                }
                m = (size_t)ns * 512;
            } else {
                uint8_t *p = sec_get(v, csec + cur / 512);
                if (!p) return FAT_EIO;
                memcpy(out + done + k, p + so, m);
            }
            k += m;
        }
        done += chunk;
        if (chunk > csz) { uint32_t extra = (uint32_t)(chunk / csz) - 1; c += (int32_t)extra; idx += extra; }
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

/* ---- directories (read) -------------------------------------------------------------------- */
static unsigned lfn_sum(const uint8_t *sn)
{
    unsigned s = 0;
    for (int i = 0; i < 11; i++) s = ((((s & 1) << 7) | (s >> 1)) + sn[i]) & 0xFF;
    return s;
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

static void unix_to_fat(uint64_t t, uint16_t *date, uint16_t *tm)
{
    if (t < 315532800) t = 315532800;                      /* 1980-01-01 */
    uint64_t days = t / 86400, sec = t % 86400;
    int64_t z = (int64_t)days + 719468;
    int64_t era = z / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int y = (int)yoe + (int)(era * 400);
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    if (y > 2107) y = 2107;
    *date = (uint16_t)(((y - 1980) << 9) | (m << 5) | d);
    *tm = (uint16_t)(((sec / 3600) << 11) | (((sec / 60) % 60) << 5) | ((sec % 60) / 2));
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

/* Sequential access to directory entries by index. */
struct dwalk { uint32_t first; int fixed; uint32_t cl, cl_idx; };

static void dw_init(struct fat_vol *v, struct dwalk *w, uint32_t dir)
{
    w->fixed = dir == 0 && v->type != 32;
    w->first = dir ? dir : v->root_cluster;
    w->cl = w->first; w->cl_idx = 0;
}

static int zero_cluster(struct fat_vol *v, uint32_t c);
static int alloc_cluster(struct fat_vol *v, uint32_t after, uint32_t *out);

/* Pointer to entry idx (valid until the next sec_get), its sector. extend: grow the directory by zeroed clusters. */
static int dw_get(struct fat_vol *v, struct dwalk *w, uint32_t idx, int extend, uint8_t **ent, uint32_t *secp)
{
    uint32_t sec;
    if (w->fixed) {
        if (idx >= v->root_entries) return FAT_EEND;
        sec = v->reserved + v->nfats * v->fat_sectors + idx / 16;
    } else {
        if (idx >= 65536) return extend ? FAT_ENOSPC : FAT_EEND;   /* FAT directories hold at most 65536 entries */
        uint32_t per = 16u * v->spc, ci = idx / per;
        if (ci < w->cl_idx) { w->cl = w->first; w->cl_idx = 0; }
        while (w->cl_idx < ci) {
            int32_t n = fat_next(v, w->cl);
            if (n < 0) return n;
            if (n == 0) {
                if (!extend) return FAT_EEND;
                uint32_t nc;
                int r = alloc_cluster(v, w->cl, &nc);
                if (r) return r;
                if ((r = zero_cluster(v, nc))) return r;
                if ((r = fat_put(v, w->cl, nc))) return r;
                n = (int32_t)nc;
            }
            w->cl = (uint32_t)n; w->cl_idx++;
        }
        sec = clus_sector(v, w->cl) + (idx % per) / 16;
    }
    uint8_t *p = sec_get(v, sec);
    if (!p) return FAT_EIO;
    *ent = p + (idx % 16) * 32;
    if (secp) *secp = sec;
    return 0;
}

int fat_list(struct fat_vol *v, uint32_t dir, int (*cb)(void *, const struct fat_dirent *), void *arg)
{
    static const uint8_t lfn_pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    struct fat_dirent *de = v->io.alloc(sizeof *de);
    if (!de) return FAT_ENOMEM;
    uint16_t lname[20 * 13];
    int lfn_n = 0, lfn_ok = 0, lfn_next = 0, lfn_cnt = 0;
    unsigned lfn_crc = 0;
    int r = 0;
    struct dwalk w;
    dw_init(v, &w, dir);
    if (!w.fixed && (w.first < 2 || w.first >= v->nclusters + 2)) { r = FAT_ECORRUPT; goto out; }
    for (uint32_t idx = 0;; idx++) {
        uint8_t *pe, e[32];
        r = dw_get(v, &w, idx, 0, &pe, 0);
        if (r == FAT_EEND) { r = 0; break; }
        if (r) break;
        memcpy(e, pe, 32);
        if (e[0] == 0x00) break;                             /* end of directory */
        if (e[0] == 0xE5) { lfn_ok = 0; continue; }
        if ((e[11] & 0x3F) == 0x0F) {                        /* long-name fragment */
            unsigned ord = e[0] & 0x3F;
            if (e[0] & 0x40) { lfn_n = (int)ord; lfn_ok = ord >= 1 && ord <= 20; lfn_next = (int)ord; lfn_crc = e[13]; lfn_cnt = 1; }
            else if (!lfn_ok || (int)ord != lfn_next - 1 || e[13] != lfn_crc) { lfn_ok = 0; continue; }
            else { lfn_next = (int)ord; lfn_cnt++; }
            if (lfn_ok)
                for (int i = 0; i < 13; i++) lname[(ord - 1) * 13 + (unsigned)i] = le16(e + lfn_pos[i]);
            continue;
        }
        if (e[11] & 0x08) { lfn_ok = 0; continue; }           /* volume label */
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
            else de->nlfn = (uint8_t)lfn_cnt;
        } else short_name(e, de->name);
        lfn_ok = 0;
        de->dir = dir;
        de->eidx = idx;
        de->attr = e[11];
        de->cluster = (uint32_t)le16(e + 26) | (v->type == 32 ? (uint32_t)le16(e + 20) << 16 : 0);
        de->size = (de->attr & FAT_ATTR_DIR) ? 0 : le32(e + 28);
        de->mtime = fat_time(le16(e + 24), le16(e + 22));
        if (de->cluster && (de->cluster < 2 || de->cluster >= v->nclusters + 2)) continue;   /* bogus entry: skip */
        if (de->attr & FAT_ATTR_DIR && !de->cluster) continue;
        r = cb(arg, de);
        if (r) break;
    }
out:
    v->io.release(de);
    return r;
}

/* ---- lost-cluster sweep (fsck-lite) ------------------------------------------------------------
 * A failed truncate/remove/rename, or a power cut, can leave clusters marked in use that no directory entry reaches. They
 * waste space until a full fsck. On a writable mount of a small volume (<= 64K clusters) the tree is walked once from the
 * root, every reachable cluster is marked in a bitmap, and allocated clusters nobody reaches are freed (bad-cluster marks are kept).
 * Afterwards the second FAT copy is made equal to the first (a write that failed between the two copies leaves them different).
 * Any inconsistency met on the way (I/O error, loop, chain into a free or out-of-range cluster) abandons the sweep before
 * anything is freed from that point on: a sweep must never free a cluster that might still be in use. */
#define SWEEP_MAX_CLUSTERS 262144u       /* FAT12/16 (< 65525 clusters) always, FAT32 up to ~1 MiB of FAT to read */
#define SWEEP_MAX_DEPTH 40
struct sweep { struct fat_vol *v; uint8_t *bits; int bad; uint32_t depth, zero_files; };

static int sw_test(const struct sweep *s, uint32_t c) { uint32_t i = c - 2; return (s->bits[i >> 3] >> (i & 7)) & 1; }

/* Marks the chain starting at first. Returns 1 when first was already marked (a directory reached twice). */
static int sw_mark(struct sweep *s, uint32_t first)
{
    uint32_t c = first, n = 0;
    while (c) {
        if (c < 2 || c >= s->v->nclusters + 2) { s->bad = 1; return 0; }
        if (sw_test(s, c)) return n == 0;
        s->bits[(c - 2) >> 3] |= (uint8_t)(1u << ((c - 2) & 7));
        int32_t nx = fat_next(s->v, c);
        if (nx < 0) { s->bad = 1; return 0; }
        c = (uint32_t)nx;
        if (++n > s->v->nclusters) { s->bad = 1; return 0; }
    }
    return 0;
}

/* Marks everything the directory `dir` (0 = root) reaches, from its raw entries (not through fat_list, which hides some): long-name fragments and
 * deleted entries are skipped, "." and ".." too; every other entry with a first cluster owns its chain, whatever its attribute bits (hidden, system,
 * read-only, even a volume-label bit). A directory whose cluster is invalid can't be walked, so its contents are unknown: the sweep is abandoned. */
static void sw_dir(struct sweep *s, uint32_t dir)
{
    struct fat_vol *v = s->v;
    struct dwalk w;
    dw_init(v, &w, dir);
    for (uint32_t idx = 0; !s->bad; idx++) {
        uint8_t *pe, e[32];
        int r = dw_get(v, &w, idx, 0, &pe, 0);
        if (r == FAT_EEND) return;
        if (r) { s->bad = 1; return; }
        memcpy(e, pe, 32);
        if (e[0] == 0x00) return;                                        /* end of directory */
        if (e[0] == 0xE5 || (e[11] & 0x3F) == 0x0F) continue;             /* deleted, long-name fragment */
        if (e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '))) continue;
        uint8_t attr = e[11];
        int isdir = (attr & FAT_ATTR_DIR) && !(attr & 0x08);
        uint32_t cl = ((uint32_t)le16(e + 26) | (v->type == 32 ? (uint32_t)le16(e + 20) << 16 : 0)) & 0x0FFFFFFFu;
        if (!cl) continue;                                               /* empty file, volume label */
        if (cl < 2 || cl >= v->nclusters + 2) { if (isdir) s->bad = 1; continue; }   /* a file with a garbage cluster owns nothing we could free */
        if (!isdir && !(attr & 0x08) && le32(e + 28) == 0) s->zero_files++;          /* size 0 yet a chain: kept, counted for the log */
        int seen = sw_mark(s, cl);
        if (s->bad) return;
        if (isdir && !seen) {
            if (s->depth >= SWEEP_MAX_DEPTH) { s->bad = 1; return; }
            s->depth++;
            sw_dir(s, cl);
            s->depth--;
        }
    }
}

/* Copy 1 is the authority (it is written first, and mounted from): sectors of copy 2 that differ get copy 1's contents. Returns sectors repaired. */
static uint32_t fat_resync(struct fat_vol *v)
{
    uint8_t a[512], b[512];
    uint32_t fixed = 0;
    if (v->nfats != 2 || !v->io.write) return 0;
    for (uint32_t i = 0; i < v->fat_sectors; i++) {
        uint64_t l1 = v->base + v->reserved + i, l2 = l1 + v->fat_sectors;
        if (v->io.read(v->io.ctx, l1, 1, a) || v->io.read(v->io.ctx, l2, 1, b)) break;
        if (!memcmp(a, b, 512)) continue;
        if (v->io.write(v->io.ctx, l2, 1, a)) break;
        fixed++;
    }
    if (fixed) barrier(v);
    return fixed;
}

/* Frees allocated clusters that no entry reaches. Call it once, on a volume the system keeps (never on a probing mount: it writes), before
 * anything else uses it. Sets v->lost_freed / fat2_fixed / sweep_err. Returns how many were freed (>= 0), or a negative FAT_E* when the sweep was
 * skipped or abandoned (nothing is freed after the problem). 0 and untouched on a read-only or large volume. */
int fat_sweep(struct fat_vol *v)
{
    if (v->ro || v->nclusters > SWEEP_MAX_CLUSTERS) return 0;
    struct sweep s = { v, 0, 0, 0, 0 };
    size_t nb = (v->nclusters + 7) / 8;
    s.bits = v->io.alloc(nb);
    if (!s.bits) return FAT_ENOMEM;
    memset(s.bits, 0, nb);
    int r = 0;
    if (v->type == 32) sw_mark(&s, v->root_cluster);
    if (!s.bad) sw_dir(&s, 0);
    v->sweep_zero = s.zero_files;
    if (s.bad) { r = FAT_ECORRUPT; goto out; }
    uint32_t bad_mark = v->type == 12 ? 0xFF7 : v->type == 16 ? 0xFFF7 : 0x0FFFFFF7, freed = 0;
    for (uint32_t c = 2; c < v->nclusters + 2; c++) {
        uint32_t e = fat_raw(v, c);
        if (e == RAW_ERR) { r = FAT_EIO; break; }
        if (!e || e == bad_mark || sw_test(&s, c)) continue;
        int pr = fat_put(v, c, 0);
        if (pr) { r = pr; break; }
        freed++;
    }
    if (freed) {
        if (v->free_clusters != 0xFFFFFFFFu) v->free_clusters += freed;
        int sr = fat_sync(v);
        if (sr && !r) r = sr;
    }
    if (!r) r = (int)freed;
    if (freed) v->lost_freed = freed;
    if (r < 0) v->sweep_err = (int8_t)r;
out:
    if (r != FAT_EIO) v->fat2_fixed = fat_resync(v);
    v->io.release(s.bits);
    return r;
}

/* ---- read-only check (fsck, never writes) ---------------------------------------------------------
 * The same walk as the sweep, but it only counts: every entry's chain is followed and marked in a bitmap; a cluster met twice is a cross-link
 * (or, inside its own chain, a loop = a bad chain); a chain that leaves the volume, hits a bad mark or runs into a free cluster is a bad chain;
 * a file whose chain length does not match its size is a size mismatch; allocated clusters nobody reached are lost; FAT copy 2 is compared with copy 1.
 * The volume's cache is what is checked, so saves not yet synced count as done. Any I/O error, a too deep tree or a dirty cache slot (a failed earlier write)
 * makes the report incomplete: the counters so far are right, "lost" is not reported then. */
struct fck { struct fat_vol *v; struct fat_report *rp; uint8_t *bits; uint32_t depth; int incomplete; };

static int fck_test(const struct fck *k, uint32_t c) { uint32_t i = c - 2; return (k->bits[i >> 3] >> (i & 7)) & 1; }

/* is cluster x one of the first n clusters of the chain that starts at first? (only used once a cluster was met twice) */
static int fck_in_chain(struct fck *k, uint32_t first, uint32_t n, uint32_t x)
{
    uint32_t c = first;
    for (uint32_t i = 0; i < n && c; i++) {
        if (c == x) return 1;
        int32_t nx = fat_next(k->v, c);
        if (nx <= 0) return 0;
        c = (uint32_t)nx;
    }
    return 0;
}

/* Walks and marks one chain. 0 = ok (*len = its length), 1 = a problem was counted (chain not usable), -1 = I/O error (incomplete). */
static int fck_chain(struct fck *k, uint32_t first, uint32_t *len)
{
    struct fat_vol *v = k->v;
    uint32_t c = first, n = 0;
    for (;;) {
        if (c < 2 || c >= v->nclusters + 2) { k->rp->bad_chains++; return 1; }
        if (fck_test(k, c)) {
            if (fck_in_chain(k, first, n, c)) k->rp->bad_chains++;       /* a loop */
            else k->rp->cross_links++;                                   /* already part of another entry's chain */
            return 1;
        }
        k->bits[(c - 2) >> 3] |= (uint8_t)(1u << ((c - 2) & 7));
        k->rp->used++;
        n++;
        int32_t nx = fat_next(v, c);
        if (nx == FAT_EIO) return -1;
        if (nx < 0) { k->rp->bad_chains++; return 1; }                   /* bad mark, free cluster inside, number out of range */
        if (nx == 0) break;
        c = (uint32_t)nx;
    }
    *len = n;
    return 0;
}

static void fck_dir(struct fck *k, uint32_t dir)
{
    struct fat_vol *v = k->v;
    struct dwalk w;
    uint32_t csz = (uint32_t)v->spc * 512;
    dw_init(v, &w, dir);
    for (uint32_t idx = 0; !k->incomplete; idx++) {
        uint8_t *pe, e[32];
        int r = dw_get(v, &w, idx, 0, &pe, 0);
        if (r == FAT_EEND) return;
        if (r) { k->incomplete = 1; return; }
        memcpy(e, pe, 32);
        if (e[0] == 0x00) return;
        if (e[0] == 0xE5 || (e[11] & 0x3F) == 0x0F) continue;
        if (e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '))) continue;
        uint8_t attr = e[11];
        if ((attr & 0x08) && !(attr & FAT_ATTR_DIR)) continue;             /* volume label */
        int isdir = (attr & FAT_ATTR_DIR) != 0;
        uint32_t cl = ((uint32_t)le16(e + 26) | (v->type == 32 ? (uint32_t)le16(e + 20) << 16 : 0)) & 0x0FFFFFFFu;
        uint32_t size = le32(e + 28);
        if (isdir) k->rp->dirs++; else k->rp->files++;
        if (!cl) {
            if (!isdir && size) k->rp->size_mismatch++;                  /* data the entry claims but nothing holds */
            continue;
        }
        uint32_t len = 0;
        int cr = fck_chain(k, cl, &len);
        if (cr < 0) { k->incomplete = 1; return; }
        if (cr) continue;
        if (isdir) {
            if (k->depth >= SWEEP_MAX_DEPTH) { k->incomplete = 1; return; }
            k->depth++;
            fck_dir(k, cl);
            k->depth--;
        } else {
            uint64_t need = ((uint64_t)size + csz - 1) / csz;
            if (need != len) k->rp->size_mismatch++;                     /* too short: data lost; too long: space wasted */
        }
    }
}

/* Fills *rp. Returns 0 (also when problems were found), FAT_EIO when the check could not finish (rp->incomplete is set too), FAT_ENOMEM. */
int fat_check(struct fat_vol *v, struct fat_report *rp)
{
    memset(rp, 0, sizeof *rp);
    rp->type = v->type; rp->clusters = v->nclusters; rp->dirty = v->marked_dirty; rp->ro = v->ro;
    struct fck k = { v, rp, 0, 0, 0 };
    size_t nb = ((size_t)v->nclusters + 7) / 8;
    k.bits = v->io.alloc(nb ? nb : 1);
    if (!k.bits) return FAT_ENOMEM;
    memset(k.bits, 0, nb ? nb : 1);
    for (unsigned i = 0; i < FAT_CACHE_SECTORS; i++) if (v->cdirty[i] || v->evict_err) k.incomplete = 1;   /* the cache is ahead of the disk: do not trust a comparison */
    if (!k.incomplete) {
        uint32_t len;
        if (v->type == 32) { int cr = fck_chain(&k, v->root_cluster, &len); if (cr < 0) k.incomplete = 1; }
        if (!k.incomplete) fck_dir(&k, 0);
    }
    if (!k.incomplete) {
        uint32_t bad_mark = v->type == 12 ? 0xFF7 : v->type == 16 ? 0xFFF7 : 0x0FFFFFF7;
        for (uint32_t c = 2; c < v->nclusters + 2; c++) {
            uint32_t e = fat_raw(v, c);
            if (e == RAW_ERR) { k.incomplete = 1; break; }
            if (!e) continue;
            if (e == bad_mark) { rp->bad_marked++; continue; }
            if (!fck_test(&k, c)) rp->lost++;
        }
    }
    if (!k.incomplete && v->nfats == 2) {
        uint8_t a[512], b[512];
        for (uint32_t i = 0; i < v->fat_sectors; i++) {
            uint64_t l1 = v->base + v->reserved + i, l2 = l1 + v->fat_sectors;
            if (v->io.read(v->io.ctx, l1, 1, a) || v->io.read(v->io.ctx, l2, 1, b)) { k.incomplete = 1; break; }
            if (memcmp(a, b, 512)) rp->fat_diff++;
        }
    }
    v->io.release(k.bits);
    rp->incomplete = (uint8_t)k.incomplete;
    rp->problems = rp->lost + rp->cross_links + rp->bad_chains + rp->size_mismatch + rp->fat_diff;
    return k.incomplete ? FAT_EIO : 0;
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
    v->next_free = 2;
    if (v->type == 32) {
        v->root_cluster = le32(b + 44);
        if (v->root_cluster < 2 || v->root_cluster >= ncl + 2) return FAT_EINVAL;
        v->serial = le32(b + 67);
        memcpy(v->label, b + 71, 11);
        uint32_t fi = le16(b + 48);
        if (fi > 0 && fi < rsv) v->fsinfo = fi;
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
    recount_free(v);
    return 0;
}

void fat_unmount(struct fat_vol *v)
{
    if (v->cdata) {
        if (!v->ro && v->marked_dirty) fat_sync(v);
        v->io.release(v->cdata);
    }
    v->cdata = 0;
}

/* The first run of `want` consecutive free clusters (FAT12 clusters whose entry straddles two FAT sectors are never allocated, so they end a run). */
static int find_run(struct fat_vol *v, uint32_t want, uint32_t *start)
{
    uint32_t run = 0;
    for (uint32_t c = 2; c < v->nclusters + 2; c++) {
        uint32_t e = fat_raw(v, c);
        if (e == RAW_ERR) return FAT_EIO;
        if (e || (v->type == 12 && (c + c / 2) % 512 == 511)) { run = 0; continue; }
        if (++run == want) { *start = c - want + 1; return 0; }
    }
    return FAT_ENOSPC;
}

int fat_contig(struct fat_vol *v, uint32_t first, uint32_t size, uint64_t *lba)
{
    if (!first || !size) return FAT_EINVAL;
    uint32_t csz = v->spc * 512u, n = (size + csz - 1) / csz, c = first;
    for (uint32_t i = 1; i < n; i++) {
        int32_t nx = fat_next(v, c);
        if (nx < 0) return nx;
        if ((uint32_t)nx != c + 1) return FAT_EINVAL;
        c = (uint32_t)nx;
    }
    *lba = v->base + clus_sector(v, first);
    return 0;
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

/* ==== writing ================================================================================ */

/* "volume in use" bit (FAT16: FAT[1] bit 15, FAT32: bit 27): cleared before the first change, set again by fat_sync */
static void mark_dirty(struct fat_vol *v)
{
    if (v->marked_dirty || v->ro) return;
    v->marked_dirty = 1;
    if (v->type != 12) {
        uint32_t e = fat_raw(v, 1);
        uint32_t bit = v->type == 16 ? 0x8000u : 0x08000000u;
        if (e != RAW_ERR && (e & bit) && fat_put(v, 1, e & ~bit) == 0) { flush_kind(v, K_FAT); barrier(v); }
    }
}

static void wr_begin(struct fat_vol *v) { v->hint_cl = 0; mark_dirty(v); }

int fat_sync(struct fat_vol *v)
{
    if (v->ro) return 0;
    int r = commit(v);
    if (v->marked_dirty && v->type != 12) {
        uint32_t e = fat_raw(v, 1);
        uint32_t bit = v->type == 16 ? 0x8000u : 0x08000000u;
        if (e != RAW_ERR && !(e & bit)) fat_put(v, 1, e | bit);
    }
    v->marked_dirty = 0;
    if (v->fsinfo && v->free_clusters != 0xFFFFFFFFu) {
        uint8_t *p = sec_get(v, v->fsinfo);
        if (p && le32(p) == 0x41615252 && le32(p + 484) == 0x61417272) {
            st32(p + 488, v->free_clusters);
            st32(p + 492, v->next_free);
            sec_dirty(v, v->fsinfo, K_DIR);
        }
    }
    int e = commit(v);
    return r ? r : e;
}

static uint64_t now_unix(struct fat_vol *v) { return v->io.now ? v->io.now() : 0; }

static int alloc_cluster(struct fat_vol *v, uint32_t after, uint32_t *out)
{
    if (v->ro) return FAT_ERO;
    if (v->evict_err) return FAT_EIO;                      /* see fat_put */
    uint32_t n = v->nclusters, start = after >= 2 && after + 1 < n + 2 ? after + 1 : v->next_free;
    if (start < 2 || start >= n + 2) start = 2;
    for (uint32_t i = 0, c = start; i < n; i++, c++) {
        if (c >= n + 2) c = 2;
        uint32_t e = fat_raw(v, c);
        if (e == RAW_ERR) return FAT_EIO;
        if (e) continue;
        if (v->type == 12 && (c + c / 2) % 512 == 511) continue;   /* its 12-bit entry straddles two FAT sectors: one cut between the two writes
                                                                      leaves a torn value (an arbitrary cluster), so we never create such entries */
        int r = fat_put(v, c, eoc(v));
        if (r) return r;
        if (v->free_clusters != 0xFFFFFFFFu && v->free_clusters) v->free_clusters--;
        v->next_free = c + 1 < n + 2 ? c + 1 : 2;
        *out = c;
        return 0;
    }
    return FAT_ENOSPC;
}

static int free_chain(struct fat_vol *v, uint32_t first)
{
    uint32_t c = first;
    for (uint32_t i = 0; c >= 2 && i <= v->nclusters; i++) {
        int32_t nx = fat_next(v, c);
        int r = fat_put(v, c, 0);
        if (r) return r;
        if (v->free_clusters != 0xFFFFFFFFu) v->free_clusters++;
        if (c < v->next_free) v->next_free = c;
        if (nx <= 0) return nx < 0 ? nx : 0;
        c = (uint32_t)nx;
    }
    return 0;
}

static int zero_cluster(struct fat_vol *v, uint32_t c)
{
    uint8_t z[512];
    memset(z, 0, sizeof z);
    for (uint32_t s = 0; s < v->spc; s++) {
        int r = write_data(v, clus_sector(v, c) + s, 1, z);
        if (r) return r;
    }
    return 0;
}

/* free-space count: one pass over the FAT (cheap for FAT12/16 and typical FAT32 sizes); 0xFFFFFFFF = unknown */
static void recount_free(struct fat_vol *v)
{
    if (v->nclusters > (1u << 20)) return;
    uint32_t fr = 0;
    for (uint32_t c = 2; c < v->nclusters + 2; c++) {
        uint32_t e = fat_raw(v, c);
        if (e == RAW_ERR) { fr = 0xFFFFFFFFu; break; }
        if (e == 0) fr++;
    }
    v->free_clusters = fr;
}

/* ---- names ---------------------------------------------------------------------------------- */
static int utf8_to_16(const char *s, uint16_t *out, int max)
{
    int n = 0;
    while (*s) {
        uint32_t cp;
        uint8_t c = (uint8_t)*s++;
        if (c < 0x80) cp = c;
        else if ((c & 0xE0) == 0xC0 && (*s & 0xC0) == 0x80) { cp = (uint32_t)(c & 0x1F) << 6 | (uint8_t)(*s++ & 0x3F); if (cp < 0x80) return -1; }
        else if ((c & 0xF0) == 0xE0 && (s[0] & 0xC0) == 0x80 && (s[1] & 0xC0) == 0x80) {
            cp = (uint32_t)(c & 0x0F) << 12 | (uint32_t)(s[0] & 0x3F) << 6 | (uint8_t)(s[1] & 0x3F); s += 2;
            if (cp < 0x800 || (cp >= 0xD800 && cp < 0xE000)) return -1;
        } else return -1;                                          /* 4-byte sequences / garbage: not representable */
        if (cp < 0x20 || cp == '"' || cp == '*' || cp == '/' || cp == ':' || cp == '<' || cp == '>' || cp == '?' || cp == '\\' || cp == '|' || cp == 0x7F) return -1;
        if (n >= max) return -1;
        out[n++] = (uint16_t)cp;
    }
    if (!n || out[n - 1] == ' ' || out[n - 1] == '.') return -1;
    return n;
}

static int is_sn_char(uint32_t c)
{
    if (c >= 'A' && c <= 'Z') return 1;
    if (c >= '0' && c <= '9') return 1;
    return c && c < 0x80 && strchr("!#$%&'()-@^_`{}~", (int)c) != 0;
}

/* name fits 8.3 exactly (modulo one case per part)? fills sn[11] and the NT case byte */
static int fits_83(const uint16_t *nm, int n, uint8_t *sn, uint8_t *nt)
{
    int dot = -1;
    for (int i = 0; i < n; i++) if (nm[i] == '.') { if (dot >= 0) return 0; dot = i; }
    int bl = dot >= 0 ? dot : n, el = dot >= 0 ? n - dot - 1 : 0;
    if (!bl || bl > 8 || el > 3 || (dot >= 0 && !el)) return 0;
    memset(sn, ' ', 11);
    int lo_b = 0, up_b = 0, lo_e = 0, up_e = 0;
    for (int i = 0; i < n; i++) {
        if (i == dot) continue;
        uint32_t c = nm[i];
        int ext = dot >= 0 && i > dot;
        if (c >= 'a' && c <= 'z') { if (ext) lo_e = 1; else lo_b = 1; c -= 32; }
        else if (c >= 'A' && c <= 'Z') { if (ext) up_e = 1; else up_b = 1; }
        if (!is_sn_char(c)) return 0;
        if (ext) sn[8 + (i - dot - 1)] = (uint8_t)c; else sn[i] = (uint8_t)c;
    }
    if ((lo_b && up_b) || (lo_e && up_e)) return 0;
    *nt = (uint8_t)((lo_b ? 0x08 : 0) | (lo_e ? 0x10 : 0));
    if (sn[0] == 0xE5) sn[0] = 0x05;
    return 1;
}

static void alias_parts(const uint16_t *nm, int n, uint8_t *base6, int *bl, uint8_t *ext3, int *el)
{
    int dot = -1;
    for (int i = 0; i < n; i++) if (nm[i] == '.') dot = i;           /* last dot */
    int b = 0, e = 0;
    for (int i = 0; i < n; i++) {
        uint32_t c = nm[i];
        if (c == ' ' || c == '.') continue;
        if (c >= 'a' && c <= 'z') c -= 32;
        if (!is_sn_char(c)) c = '_';
        if (dot >= 0 && i > dot) { if (e < 3) ext3[e++] = (uint8_t)c; }
        else if (b < 6) base6[b++] = (uint8_t)c;
    }
    if (!b) base6[b++] = '_';
    *bl = b; *el = e;
}

/* ---- creating directory entries --------------------------------------------------------------- */
struct nm_scan { const char *name; int clash; };

static int nm_scan_cb(void *arg, const struct fat_dirent *e)
{
    struct nm_scan *s = arg;
    if (fat_name_eq(e->name, s->name)) s->clash = 1;
    return 0;
}

/* Writes the LFN + short entries for `name` into `dir` (cache only: the caller commits). */
static int put_entry(struct fat_vol *v, uint32_t dir, const char *name, uint8_t attr, uint32_t first, uint32_t size,
                     struct fat_ref *out)
{
    uint16_t nm[256];
    int n = utf8_to_16(name, nm, 255);
    if (n < 0) return FAT_ENAME;
    uint8_t sn[11], nt = 0, alias[11];
    int lfn = !fits_83(nm, n, sn, &nt);
    struct nm_scan sc = { name, 0 };
    int r = fat_list(v, dir, nm_scan_cb, &sc);                      /* same name (case-insensitive) already there? */
    if (r < 0) return r;
    if (sc.clash) return FAT_EEXIST;
    int need = 1 + (lfn ? (n + 12) / 13 : 0);
    struct dwalk w;
    dw_init(v, &w, dir);
    uint32_t start = 0;
    for (int tail = 1;; tail++) {                                   /* alias numbers until the short name is unique */
        if (lfn) {
            uint8_t b6[6], e3[3];
            int bl, el, sl = 0;
            char digits[8];
            alias_parts(nm, n, b6, &bl, e3, &el);
            for (int t = tail; t; t /= 10) digits[sl++] = (char)('0' + t % 10);
            if (bl > 7 - sl) bl = 7 - sl;
            memset(alias, ' ', 11);
            memcpy(alias, b6, (size_t)bl);
            alias[bl] = '~';
            for (int i = 0; i < sl; i++) alias[bl + 1 + i] = (uint8_t)digits[sl - 1 - i];
            memcpy(alias + 8, e3, (size_t)el);
        } else memcpy(alias, sn, 11);
        uint32_t run = 0, run_len = 0, best = 0xFFFFFFFFu, end;
        int clash = 0;
        for (uint32_t i = 0;; i++) {
            uint8_t *pe;
            r = dw_get(v, &w, i, 0, &pe, 0);
            if (r == FAT_EEND) { end = i; break; }
            if (r) return r;
            if (pe[0] == 0x00) { end = i; break; }
            if (pe[0] == 0xE5) {
                if (!run_len) run = i;
                if (++run_len >= (uint32_t)need && best == 0xFFFFFFFFu) best = run;
                continue;
            }
            run_len = 0;
            if ((pe[11] & 0x3F) != 0x0F && !(pe[11] & 0x08) && !memcmp(pe, alias, 11)) clash = 1;
        }
        if (!clash) { start = best != 0xFFFFFFFFu ? best : run_len ? run : end; break; }
        if (!lfn) return FAT_EEXIST;
        if (tail >= 999999) return FAT_ENOSPC;
    }
    uint8_t ents[22][32];
    memset(ents, 0, sizeof ents);
    int nl = need - 1;
    unsigned crc = lfn_sum(alias);
    static const uint8_t lfn_pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    for (int k = 0; k < nl; k++) {                                   /* chunk k = name units [13k, 13k+13), stored last-first */
        uint8_t *e = ents[nl - 1 - k];
        e[0] = (uint8_t)((k + 1) | (k == nl - 1 ? 0x40 : 0));
        e[11] = 0x0F; e[13] = (uint8_t)crc;
        for (int i = 0; i < 13; i++) {
            int ui = k * 13 + i;
            st16(e + lfn_pos[i], ui < n ? nm[ui] : ui == n ? 0 : 0xFFFF);
        }
    }
    uint8_t *se = ents[nl];
    memcpy(se, alias, 11);
    se[11] = attr;
    se[12] = lfn ? 0 : nt;
    uint16_t d, t;
    unix_to_fat(now_unix(v), &d, &t);
    st16(se + 14, t); st16(se + 16, d); st16(se + 18, d);
    st16(se + 20, v->type == 32 ? first >> 16 : 0);
    st16(se + 22, t); st16(se + 24, d); st16(se + 26, first & 0xFFFF);
    st32(se + 28, size);
    for (int k = 0; k < need; k++) {
        uint8_t *pe;
        uint32_t sec;
        r = dw_get(v, &w, start + (uint32_t)k, 1, &pe, &sec);
        if (r) return r == FAT_EEND ? FAT_ENOSPC : r;
        memcpy(pe, ents[k], 32);
        sec_dirty(v, sec, K_DIR);
    }
    if (out) { out->dir = dir; out->eidx = start + (uint32_t)nl; out->nlfn = (uint8_t)nl; out->attr = attr; out->first = first; out->size = size; }
    return 0;
}

static int kill_entries(struct fat_vol *v, uint32_t dir, uint32_t eidx, uint8_t nlfn)
{
    struct dwalk w;
    dw_init(v, &w, dir);
    for (uint32_t i = eidx - nlfn; i <= eidx; i++) {
        uint8_t *pe;
        uint32_t sec;
        int r = dw_get(v, &w, i, 0, &pe, &sec);
        if (r) return r;
        pe[0] = 0xE5;
        sec_dirty(v, sec, K_DIR);
    }
    return 0;
}

/* rewrite first cluster / size / time of an existing short entry */
static int update_entry(struct fat_vol *v, const struct fat_ref *f)
{
    struct dwalk w;
    dw_init(v, &w, f->dir);
    uint8_t *pe;
    uint32_t sec;
    int r = dw_get(v, &w, f->eidx, 0, &pe, &sec);
    if (r) return r;
    if (v->type == 32) st16(pe + 20, f->first >> 16);
    st16(pe + 26, f->first & 0xFFFF);
    st32(pe + 28, (f->attr & FAT_ATTR_DIR) ? 0 : f->size);
    if (now_unix(v)) {
        uint16_t d, t;
        unix_to_fat(now_unix(v), &d, &t);
        st16(pe + 22, t); st16(pe + 24, d); st16(pe + 18, d);
    }
    sec_dirty(v, sec, K_DIR);
    return 0;
}

static int make_dir_cluster(struct fat_vol *v, uint32_t parent, uint32_t *first)
{
    int r = alloc_cluster(v, 0, first);
    if (r) return r;
    if ((r = zero_cluster(v, *first))) return r;
    uint8_t *sec0 = v->io.alloc(512);
    if (!sec0) return FAT_ENOMEM;
    memset(sec0, 0, 512);
    uint16_t d, t;
    unix_to_fat(now_unix(v), &d, &t);
    for (int k = 0; k < 2; k++) {                                    /* "." and ".." */
        uint8_t *e = sec0 + k * 32;
        memset(e, ' ', 11);
        e[0] = '.'; if (k) e[1] = '.';
        e[11] = FAT_ATTR_DIR;
        uint32_t c = k ? parent : *first;
        if (v->type == 32) st16(e + 20, c >> 16);
        st16(e + 14, t); st16(e + 16, d); st16(e + 18, d); st16(e + 22, t); st16(e + 24, d); st16(e + 26, c & 0xFFFF);
    }
    r = write_data(v, clus_sector(v, *first), 1, sec0);
    v->io.release(sec0);
    return r;
}

int fat_create(struct fat_vol *v, uint32_t dir, const char *name, int is_dir, struct fat_ref *out)
{
    if (v->ro) return FAT_ERO;
    wr_begin(v);
    uint32_t first = 0;
    int r = is_dir ? make_dir_cluster(v, dir, &first) : 0;
    if (!r) r = put_entry(v, dir, name, is_dir ? FAT_ATTR_DIR : 0x20, first, 0, out);
    if (r) {
        if (first) free_chain(v, first);
        commit(v);
        return r;
    }
    return commit(v);
}

/* Creates a zero-filled file of `bytes` on a run of consecutive clusters, in one step (the caller holds the volume lock): nothing can take the run in between. */
int fat_create_contig(struct fat_vol *v, uint32_t dir, const char *name, uint32_t bytes, struct fat_ref *out)
{
    if (v->ro) return FAT_ERO;
    uint32_t csz = v->spc * 512u, want = (bytes + csz - 1) / csz, first = 0, done = 0;
    if (!want) return FAT_EINVAL;
    struct nm_scan sc = { name, 0 };
    int r = fat_list(v, dir, nm_scan_cb, &sc);                       /* an existing name is refused before anything is allocated (put_entry checks again) */
    if (r < 0) return r;
    if (sc.clash) return FAT_EEXIST;
    wr_begin(v);
    r = find_run(v, want, &first);
    while (!r && done < want) {                                      /* done = clusters taken (entry written, counted); each is the end of the chain so far */
        uint32_t c = first + done;
        if ((r = fat_put(v, c, eoc(v)))) break;
        if (done && (r = fat_put(v, c - 1, c))) { fat_put(v, c, 0); break; }
        done++;
        if (v->free_clusters != 0xFFFFFFFFu && v->free_clusters) v->free_clusters--;
        r = zero_cluster(v, c);
    }
    if (!r) r = put_entry(v, dir, name, 0x20, first, bytes, out);
    if (r) {
        if (done) free_chain(v, first);                              /* exactly the clusters taken: the last one still ends the chain */
        commit(v);
        return r;
    }
    v->next_free = first + want < v->nclusters + 2 ? first + want : 2;
    return commit(v);
}

/* ---- file data ------------------------------------------------------------------------------ */
/* Writes n bytes (src == NULL: zeros) at pos, growing the chain as needed. Cache/device only: the
 * caller commits and updates the directory entry. *written = bytes that made it. */
static int span(struct fat_vol *v, struct fat_ref *w, uint64_t pos, const uint8_t *src, uint64_t n, uint64_t *written)
{
    static const uint8_t zeros[512];
    uint32_t csz = (uint32_t)v->spc * 512, c = 0, ci = 0;
    *written = 0;
    while (*written < n) {
        uint64_t p = pos + *written;
        uint32_t want = (uint32_t)(p / csz);
        if (!c || want < ci) {
            if (!w->first) {
                uint32_t nc;
                int r = alloc_cluster(v, 0, &nc);
                if (r) return r;
                w->first = nc;
            }
            c = w->first; ci = 0;
        }
        while (ci < want) {
            int32_t nx = fat_next(v, c);
            if (nx < 0) return nx;
            if (nx == 0) {
                uint32_t nc;
                int r = alloc_cluster(v, c, &nc);
                if (r) return r;
                if ((r = fat_put(v, c, nc))) return r;
                nx = (int32_t)nc;
            }
            c = (uint32_t)nx; ci++;
        }
        uint32_t co = (uint32_t)(p % csz);
        uint64_t chunk = csz - co;
        if (chunk > n - *written) chunk = n - *written;
        uint32_t csec = clus_sector(v, c);
        if (src && co == 0 && chunk == csz) {            /* whole clusters: one device write for a run of adjacent ones (a floppy has 1 sector per cluster) */
            uint32_t run = 1, last = c, nextc = 0;
            uint64_t rem = n - *written - csz;
            while (rem >= csz && run * csz < 65536) {
                int32_t nx = fat_next(v, last);
                if (nx < 0) return nx;
                if (nx == 0) {
                    uint32_t nc;
                    int r = alloc_cluster(v, last, &nc);
                    if (r) return r;
                    if ((r = fat_put(v, last, nc))) return r;
                    nx = (int32_t)nc;
                }
                if ((uint32_t)nx != last + 1) { nextc = (uint32_t)nx; break; }
                last = (uint32_t)nx; run++; rem -= csz;
            }
            int r = write_data(v, csec, run * v->spc, src + *written);
            if (r) return r;
            *written += (uint64_t)run * csz;
            c = nextc ? nextc : last;                    /* nextc: already allocated, it is the cluster after the run */
            ci += run - 1 + (nextc ? 1 : 0);
            continue;
        }
        uint32_t k = 0;
        while (k < chunk) {
            uint32_t cur = co + k, so = cur % 512, m = 512 - so;
            if (m > chunk - k) m = (uint32_t)(chunk - k);
            int r;
            if (so == 0 && m == 512 && src) {
                uint32_t ns = (uint32_t)((chunk - k) / 512);
                r = write_data(v, csec + cur / 512, ns, src + *written + k);
                m = ns * 512;
            } else if (so == 0 && m == 512) {
                r = write_data(v, csec + cur / 512, 1, zeros);
            } else {
                uint8_t *sp = sec_get(v, csec + cur / 512);
                r = sp ? 0 : FAT_EIO;
                if (!r) {
                    if (src) memcpy(sp + so, src + *written + k, m); else memset(sp + so, 0, m);
                    sec_dirty(v, csec + cur / 512, K_DATA);
                }
            }
            if (r) { *written += k; return r; }
            k += m;
        }
        *written += chunk;
    }
    return 0;
}

int fat_write(struct fat_vol *v, struct fat_ref *f, uint64_t off, const void *buf, size_t n)
{
    if (v->ro) return FAT_ERO;
    if (f->attr & FAT_ATTR_DIR) return FAT_EINVAL;
    if (!n) return 0;
    if (off + n > 0xFFFFFFFFull) return FAT_ENOSPC;
    wr_begin(v);
    struct fat_ref w = *f;
    uint64_t wr = 0, gapw = 0;
    int err = 0;
    if (off > w.size) {                                  /* zero-fill the gap between the old end and off */
        err = span(v, &w, w.size, 0, off - w.size, &gapw);
        w.size += (uint32_t)gapw;
    }
    if (!err) {
        err = span(v, &w, off, buf, n, &wr);
        if (off + wr > w.size) w.size = (uint32_t)(off + wr);
    }
    int r1 = commit(v);                                  /* data + FAT first ... */
    if (r1) return r1;                                   /* a failed flush dropped sectors: the entry must not claim data or clusters that are not on the disk, and *f stays as it was */
    int r2 = update_entry(v, &w);                        /* ... then size / first cluster in the directory */
    int r3 = commit(v);
    *f = w;
    if (r1 || r2 || r3) return r1 ? r1 : r2 ? r2 : r3;
    return wr ? (int)wr : err;
}

int fat_truncate(struct fat_vol *v, struct fat_ref *f, uint64_t size)
{
    if (v->ro) return FAT_ERO;
    if (f->attr & FAT_ATTR_DIR) return FAT_EINVAL;
    if (size > 0xFFFFFFFFull) return FAT_ENOSPC;
    if (size > f->size) {                                  /* grow: zero-filled */
        uint8_t z = 0;
        struct fat_ref w = *f;
        int r = fat_write(v, &w, size - 1, &z, 1);
        *f = w;
        return r < 0 ? r : 0;
    }
    if (size == f->size) return 0;
    wr_begin(v);
    struct fat_ref w = *f;
    uint32_t csz = (uint32_t)v->spc * 512, tail = 0, keep = 0;
    int r = 0;
    if (size == 0) {
        tail = w.first; w.first = 0;
    } else if (w.first) {
        int32_t k = chain_at(v, w.first, (uint32_t)((size - 1) / csz));
        if (k < 0) return k;
        int32_t nx = fat_next(v, (uint32_t)k);
        if (nx < 0) return nx;
        keep = (uint32_t)k;
        if (nx > 0) tail = (uint32_t)nx;
    }
    w.size = (uint32_t)size;
    r = update_entry(v, &w);                               /* 1: the entry says "shorter" (chain still long enough) ... */
    int e = commit(v);
    if (r || e) return r ? r : e;
    if (tail && keep) {                                    /* 2: ... then the chain ends at the new last cluster ... */
        r = fat_put(v, keep, eoc(v));
        e = commit(v);
        if (r || e) return r ? r : e;
    }
    if (tail) { r = free_chain(v, tail); e = commit(v); if (!r) r = e; }   /* 3: ... then the tail is released */
    v->hint_cl = 0;
    *f = w;
    return r;
}

int fat_remove(struct fat_vol *v, const struct fat_ref *f)
{
    if (v->ro) return FAT_ERO;
    wr_begin(v);
    if (f->attr & FAT_ATTR_DIR) {                          /* must be empty */
        struct dwalk w;
        dw_init(v, &w, f->first);
        for (uint32_t i = 2;; i++) {
            uint8_t *pe;
            int r = dw_get(v, &w, i, 0, &pe, 0);
            if (r == FAT_EEND) break;
            if (r) return r;
            if (pe[0] == 0x00) break;
            if (pe[0] != 0xE5 && (pe[11] & 0x3F) != 0x0F) return FAT_ENOTEMPTY;
        }
    }
    int r = kill_entries(v, f->dir, f->eidx, f->nlfn);
    int e = commit(v);                                     /* entry gone before the clusters are freed */
    if (r || e) return r ? r : e;
    if (f->first) { r = free_chain(v, f->first); e = commit(v); if (!r) r = e; }
    return r;
}

/* ".." of a moved directory */
static void set_dotdot(struct fat_vol *v, uint32_t dircl, uint32_t parent)
{
    uint8_t *pe;
    uint32_t sec;
    struct dwalk w;
    dw_init(v, &w, dircl);
    if (dw_get(v, &w, 1, 0, &pe, &sec) == 0) {
        if (v->type == 32) st16(pe + 20, parent >> 16);
        st16(pe + 26, parent & 0xFFFF);
        sec_dirty(v, sec, K_DIR);
    }
}

/* is the short entry idx of dir live on the disk? (a failed flush drops the cached sector, so this reads the truth) 1 yes, 0 no, -1 unreadable */
static int entry_alive(struct fat_vol *v, uint32_t dir, uint32_t idx)
{
    uint8_t *pe;
    uint32_t sec;
    struct dwalk w;
    dw_init(v, &w, dir);
    if (dw_get(v, &w, idx, 0, &pe, &sec)) return -1;
    return pe[0] != 0 && pe[0] != 0xE5;
}

int fat_rename(struct fat_vol *v, struct fat_ref *f, uint32_t newdir, const char *newname)
{
    if (v->ro) return FAT_ERO;
    wr_begin(v);
    struct fat_ref nw;
    int moved_dir = (f->attr & FAT_ATTR_DIR) && newdir != f->dir && f->first;
    int r = put_entry(v, newdir, newname, f->attr, f->first, (f->attr & FAT_ATTR_DIR) ? 0 : f->size, &nw);
    if (r) { commit(v); return r; }
    if (moved_dir) set_dotdot(v, f->first, newdir);
    r = commit(v);                                         /* the new name exists ... */
    int e = 0;
    if (!r) {
        r = kill_entries(v, f->dir, f->eidx, f->nlfn);    /* ... before the old one goes (a crash can leave both) */
        e = commit(v);
    }
    if (r || e) {                                          /* an I/O error, not a crash: never leave both names (they would share one chain) */
        if (entry_alive(v, f->dir, f->eidx) == 1) {        /* the old name survived: the move did not happen, take the new one back */
            if (moved_dir) set_dotdot(v, f->first, f->dir);
            kill_entries(v, nw.dir, nw.eidx, nw.nlfn);
            commit(v);
        }
        return r ? r : e;
    }
    *f = nw;
    return 0;
}
