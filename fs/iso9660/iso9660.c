/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* ISO 9660 reader: see iso9660.h. Every length and extent read from the medium is checked against the volume before use. */
#include "iso9660.h"
#include <string.h>

#define BLK 2048u
#define SPB 4u                                  /* 512-byte sectors per block */

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }

static int rd_blocks(struct iso_vol *v, uint32_t block, uint32_t n, void *buf)
{
    return v->io.read(v->io.ctx, v->base + (uint64_t)block * SPB, n * SPB, buf) ? ISO_EIO : 0;
}

/* Does the directory at (extent, size) carry Rock Ridge? (the "." record's system use area holds an "SP" entry, or any "RR"/"NM") */
static int has_rock_ridge(struct iso_vol *v, uint32_t extent, uint8_t *b)
{
    if (rd_blocks(v, extent, 1, b)) return 0;
    uint32_t len = b[0];
    if (len < 34 || len > BLK || b[32] != 1) return 0;
    size_t su = 34;
    while (su + 4 <= len) {
        uint8_t l = b[su + 2];
        if (l < 4 || su + l > len) break;
        if ((b[su] == 'S' && b[su + 1] == 'P') || (b[su] == 'R' && b[su + 1] == 'R') || (b[su] == 'N' && b[su + 1] == 'M')) return 1;
        su += l;
    }
    return 0;
}

int iso_mount(struct iso_vol *v, const struct iso_io *io, uint64_t base, uint64_t nsect)
{
    memset(v, 0, sizeof *v);
    v->io = *io;
    v->base = base;
    uint8_t *b = io->alloc(BLK);
    if (!b) return ISO_ENOMEM;
    int r = ISO_EINVAL;
    uint32_t jext = 0, jsize = 0;                                 /* the Joliet root, if a valid supplementary descriptor was seen */
    for (uint32_t blk = 16; blk < 32 && (uint64_t)(blk + 1) * SPB <= nsect; blk++) {      /* volume descriptors start at block 16 */
        if (v->io.read(v->io.ctx, base + (uint64_t)blk * SPB, SPB, b)) { if (r) r = ISO_EIO; break; }
        if (memcmp(b + 1, "CD001", 5) != 0 || b[6] != 1) { if (b[0] == 255 && !memcmp(b + 1, "CD001", 5)) break; continue; }
        if (b[0] == 255) break;                                   /* terminator */
        if (b[0] == 2 && !jext && b[88] == '%' && b[89] == '/' && (b[90] == '@' || b[90] == 'C' || b[90] == 'E') && le16(b + 128) == BLK) {
            const uint8_t *root = b + 156;                        /* Joliet: only accepted with a sane root, else the primary tree stays */
            uint32_t blocks = le32(b + 80), e = le32(root + 2), s = le32(root + 10);
            if (root[0] >= 34 && blocks && (uint64_t)blocks * SPB <= nsect && e < blocks && s && (uint64_t)e + (s + BLK - 1) / BLK <= blocks) { jext = e; jsize = s; }
            continue;
        }
        if (b[0] != 1 || v->blocks) continue;                     /* the first primary volume descriptor */
        if (le16(b + 128) != BLK) { r = ISO_EINVAL; break; }       /* logical block size */
        uint32_t blocks = le32(b + 80);
        const uint8_t *root = b + 156;
        if (root[0] < 34) { r = ISO_ECORRUPT; break; }
        v->blocks = blocks;
        v->root_extent = le32(root + 2);
        v->root_size = le32(root + 10);
        if (!blocks || (uint64_t)blocks * SPB > nsect || v->root_extent >= blocks || v->root_size == 0 ||
            (uint64_t)v->root_extent + (v->root_size + BLK - 1) / BLK > blocks) { v->blocks = 0; r = ISO_ECORRUPT; break; }
        memcpy(v->label, b + 40, 32);
        v->label[32] = 0;
        for (int i = 31; i >= 0 && v->label[i] == ' '; i--) v->label[i] = 0;
        r = 0;
    }
    if (r == 0 && jext && !has_rock_ridge(v, v->root_extent, b)) {   /* Joliet unless the disc has Rock Ridge (its names can be longer) */
        v->root_extent = jext;
        v->root_size = jsize;
        v->joliet = 1;
    }
    io->release(b);
    return r;
}

/* UCS-2BE (surrogate pairs accepted) to UTF-8; stops before the buffer is full. Returns the length. */
static size_t ucs2_utf8(const uint8_t *p, size_t nbytes, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i + 1 < nbytes; i += 2) {
        uint32_t c = (uint32_t)p[i] << 8 | p[i + 1];
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < nbytes) {
            uint32_t lo = (uint32_t)p[i + 2] << 8 | p[i + 3];
            if (lo >= 0xDC00 && lo < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00); i += 2; }
        }
        if (c == 0 || (c >= 0xD800 && c < 0xE000)) c = '?';       /* NUL would end the name, a lone surrogate is not text */
        size_t n = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (o + n >= cap) break;
        if (n == 1) out[o++] = (char)c;
        else if (n == 2) { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 63)); }
        else if (n == 3) { out[o++] = (char)(0xE0 | c >> 12); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63)); }
        else { out[o++] = (char)(0xF0 | c >> 18); out[o++] = (char)(0x80 | (c >> 12 & 63)); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63)); }
    }
    out[o] = 0;
    return o;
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

static uint64_t rec_time(const uint8_t *t)                     /* 7-byte directory record date */
{
    unsigned mo = t[1], d = t[2];
    if (!mo || mo > 12 || !d || d > 31) return 0;
    uint64_t days = days_from_civil(1900 + t[0], mo, d);
    int tz = (int8_t)t[6] * 15 * 60;
    return days * 86400 + (uint64_t)t[3] * 3600 + t[4] * 60 + t[5] - (int64_t)tz;
}

/* Rock Ridge NM entries in the system use area [su, su + n): the alternate name, if any. Returns its length (0 = none). */
static size_t rr_name(const uint8_t *su, size_t n, char *out, size_t cap)
{
    size_t len = 0;
    for (size_t o = 0; o + 4 <= n; ) {
        uint8_t l = su[o + 2];
        if (l < 4 || o + l > n) break;
        if (su[o] == 'N' && su[o + 1] == 'M' && l > 5) {
            uint8_t flags = su[o + 4];
            if (flags & 6) { o += l; continue; }               /* "." / ".." markers */
            size_t c = (size_t)l - 5;
            if (len + c >= cap) c = cap - 1 - len;
            memcpy(out + len, su + o + 5, c);
            len += c;
        }
        o += l;
    }
    out[len] = 0;
    return len;
}

int iso_list(struct iso_vol *v, uint32_t extent, uint32_t size, int (*cb)(void *, const struct iso_dirent *), void *arg)
{
    if (!size || extent >= v->blocks || (uint64_t)extent + (size + BLK - 1) / BLK > v->blocks) return ISO_ECORRUPT;
    uint8_t *b = v->io.alloc(BLK);
    struct iso_dirent *e = v->io.alloc(sizeof *e), *pe = v->io.alloc(sizeof *pe);        /* pe: a multi-extent file being collected */
    if (!b || !e || !pe) { if (b) v->io.release(b); if (e) v->io.release(e); if (pe) v->io.release(pe); return ISO_ENOMEM; }
    int ret = 0, pend = 0, broken = 0;
    uint32_t nblk = (size + BLK - 1) / BLK;
    for (uint32_t k = 0; k < nblk && !ret; k++) {
        if (rd_blocks(v, extent + k, 1, b)) { ret = ISO_EIO; break; }
        uint32_t limit = size - k * BLK < BLK ? size - k * BLK : BLK;
        for (uint32_t o = 0; o < limit; ) {
            uint32_t len = b[o];
            if (len == 0) break;                                    /* records never cross a block: the rest of it is padding */
            if (len < 34 || o + len > BLK) { ret = ISO_ECORRUPT; break; }
            const uint8_t *r = b + o;
            uint32_t nl = r[32];
            if (33 + nl > len) { ret = ISO_ECORRUPT; break; }
            o += len;
            if (nl == 1 && (r[33] == 0 || r[33] == 1)) continue;    /* "." and ".." */
            memset(e, 0, sizeof *e);
            e->extent = le32(r + 2);
            e->size = le32(r + 10);
            e->is_dir = (r[25] & 2) != 0;
            e->mtime = rec_time(r + 18);
            if (r[25] & 1) continue;                                /* hidden */
            if (e->extent >= v->blocks || (!e->is_dir && e->size && (uint64_t)e->extent + (e->size + BLK - 1) / BLK > v->blocks)) { if (pend) broken = 1; continue; }
            size_t su_off = 33 + nl + ((nl & 1) ? 0 : 1);           /* the name field is padded to an even record length */
            size_t rn = 0;
            if (v->joliet) {                                        /* UCS-2BE name, ";version" and a trailing dot stripped */
                rn = ucs2_utf8(r + 33, nl, e->name, sizeof e->name);
                char *semi = strchr(e->name, ';');
                if (semi) *semi = 0;
                size_t l2 = strlen(e->name);
                if (l2 > 1 && e->name[l2 - 1] == '.') e->name[l2 - 1] = 0;
                if (!e->name[0]) continue;
                rn = 1;
            } else if (su_off < len) rn = rr_name(r + su_off, len - su_off, e->name, sizeof e->name);
            if (!rn) {                                              /* plain ISO name: strip ";version" and a trailing dot */
                size_t m = nl < sizeof e->name - 1 ? nl : sizeof e->name - 1;
                memcpy(e->name, r + 33, m);
                e->name[m] = 0;
                char *semi = strchr(e->name, ';');
                if (semi) *semi = 0;
                size_t l2 = strlen(e->name);
                if (l2 > 1 && e->name[l2 - 1] == '.') e->name[l2 - 1] = 0;
                if (!e->name[0]) continue;
            }
            if (strchr(e->name, '/')) continue;
            if (pend) {                                             /* a further part of a multi-extent file: it must follow the previous one on the disc */
                struct iso_extent *lx = &pe->ext[pe->next - 1];
                if (strcmp(pe->name, e->name)) broken = 1;
                else if (lx->size % BLK == 0 && (uint64_t)lx->extent + lx->size / BLK == e->extent && (uint64_t)lx->size + e->size <= 0xFFFFFFFFull) lx->size += e->size;   /* contiguous: one extent */
                else if (pe->next < ISO_MAXEXT) { pe->ext[pe->next].extent = e->extent; pe->ext[pe->next].size = e->size; pe->next++; }
                else broken = 1;                                    /* more scattered parts than the list holds */
                pe->size += e->size;
                if (r[25] & 0x80) continue;
                pend = 0;
                if (broken) continue;
                *e = *pe;
            } else if ((r[25] & 0x80) && !e->is_dir) { *pe = *e; pe->next = 1; pe->ext[0].extent = e->extent; pe->ext[0].size = (uint32_t)e->size; pend = 1; broken = 0; continue; }
            ret = cb(arg, e);
            if (ret) break;
        }
    }
    v->io.release(b);
    v->io.release(e);
    v->io.release(pe);
    return ret;
}

int iso_read(struct iso_vol *v, uint32_t extent, uint64_t size, uint64_t off, void *buf, size_t n)
{
    if (off >= size || !n) return 0;
    if (n > size - off) n = (size_t)(size - off);
    if (extent >= v->blocks || (uint64_t)extent + (size + BLK - 1) / BLK > v->blocks) return ISO_ECORRUPT;
    uint64_t byte0 = (uint64_t)extent * BLK + off;                  /* byte position on the volume */
    uint8_t *out = buf;
    size_t done = 0;
    uint8_t *sec = 0;
    while (done < n) {
        uint64_t pos = byte0 + done;
        uint32_t so = (uint32_t)(pos % 512);
        uint64_t s = pos / 512;
        size_t whole = so == 0 ? (n - done) / 512 : 0;
        if (whole) {                                                /* whole sectors straight into the caller's buffer */
            if (whole > 128) whole = 128;
            if (v->io.read(v->io.ctx, v->base + s, (uint32_t)whole, out + done)) { if (sec) v->io.release(sec); return ISO_EIO; }
            done += whole * 512;
        } else {
            if (!sec && !(sec = v->io.alloc(512))) return ISO_ENOMEM;
            if (v->io.read(v->io.ctx, v->base + s, 1, sec)) { v->io.release(sec); return ISO_EIO; }
            size_t c = 512 - so < n - done ? 512 - so : n - done;
            memcpy(out + done, sec + so, c);
            done += c;
        }
    }
    if (sec) v->io.release(sec);
    return (int)done;
}

int iso_read_ext(struct iso_vol *v, const struct iso_extent *x, unsigned nx, uint64_t size, uint64_t off, void *buf, size_t n)
{
    if (nx <= 1) return nx ? iso_read(v, x[0].extent, size, off, buf, n) : 0;
    if (off >= size || !n) return 0;
    if (n > size - off) n = (size_t)(size - off);
    uint64_t base = 0;
    size_t done = 0;
    for (unsigned i = 0; i < nx && done < n; i++) {
        uint64_t end = base + x[i].size;
        if (off + done < end) {
            uint64_t o = off + done - base;
            size_t c = (size_t)(x[i].size - o) < n - done ? (size_t)(x[i].size - o) : n - done;
            int r = iso_read(v, x[i].extent, x[i].size, o, (uint8_t *)buf + done, c);
            if (r < 0) return r;
            if (r == 0) break;
            done += (size_t)r;
        }
        base = end;
    }
    return (int)done;
}

/* ---- El Torito ---------------------------------------------------------------------------- */
int iso_boot_info(struct iso_vol *v, struct iso_boot *out)
{
    memset(out, 0, sizeof *out);
    uint8_t *b = v->io.alloc(BLK);
    if (!b) return ISO_ENOMEM;
    uint32_t cat = 0;
    int r = 1;
    for (uint32_t blk = 16; blk < 32 && (uint64_t)(blk + 1) * SPB <= (uint64_t)v->blocks * SPB; blk++) {
        if (rd_blocks(v, blk, 1, b)) { r = ISO_EIO; break; }
        if (memcmp(b + 1, "CD001", 5) != 0 || b[6] != 1 || b[0] == 255) { if (b[0] == 255) break; continue; }
        if (b[0] == 0 && !memcmp(b + 7, "EL TORITO SPECIFICATION", 23)) { cat = le32(b + 71); r = 0; break; }
    }
    if (r == 0) {
        if (cat == 0 || cat >= v->blocks || rd_blocks(v, cat, 1, b)) r = cat == 0 || cat >= v->blocks ? ISO_ECORRUPT : ISO_EIO;
        else {
            uint32_t sum = 0;
            for (int i = 0; i < 32; i += 2) sum += le16(b + i);
            if (b[0] != 1 || b[30] != 0x55 || b[31] != 0xAA || (sum & 0xFFFF) != 0) r = ISO_ECORRUPT;      /* validation entry */
            else {
                uint8_t plat = b[1];
                for (int o = 32; o + 32 <= (int)BLK && out->count < ISO_BOOT_MAX; o += 32) {
                    const uint8_t *x = b + o;
                    if (x[0] == 0x91 || x[0] == 0x90) { plat = x[1]; continue; }   /* section header: new platform */
                    if (x[0] == 0x44) continue;                                                        /* extension record of the entry before */
                    if (x[0] != 0x88 && x[0] != 0x00) break;
                    if (x[0] == 0x00 && o > 32) continue;                                              /* a non-bootable section entry */
                    struct iso_boot_entry *e = &out->e[out->count++];
                    e->bootable = x[0];
                    e->platform = plat;
                    e->media = x[1] & 15;
                    e->load_seg = (uint16_t)le16(x + 2);
                    e->sectors = (uint16_t)le16(x + 6);
                    e->image_block = le32(x + 8);
                }
                if (!out->count) r = 1;
            }
        }
    }
    v->io.release(b);
    return r;
}
