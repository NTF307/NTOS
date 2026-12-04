/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Disk volumes in the VFS: finds the FAT volume the system booted from on the registered block
 * devices (superfloppy, MBR or GPT; the one holding NTOS.SYS) and mounts it at /disk.
 * The FAT code itself is portable (fs/fat/); this file only binds it to blk.c and vfs.c. */
#include "vfs.h"
#include "blk.h"
#include "../fs/fat/fat.h"

struct diskvol {
    struct fat_vol fat;
    struct blkdev *dev;
};

static int io_read(void *ctx, uint64_t lba, uint32_t n, void *buf) { return blk_read(ctx, lba, n, buf); }
static int io_write(void *ctx, uint64_t lba, uint32_t n, const void *buf) { return blk_write(ctx, lba, n, buf); }
static void *io_alloc(size_t n) { return kmalloc(n); }
static void io_free(void *p) { kfree(p); }

static int has_ntos_cb(void *arg, const struct fat_dirent *e)
{
    if (!(e->attr & FAT_ATTR_DIR) && fat_name_eq(e->name, "NTOS.SYS")) { *(int *)arg = 1; return 1; }
    return 0;
}

/* try to mount [base, base+nsect) of dev; on success *out owns the volume */
static struct diskvol *try_volume(struct blkdev *dev, uint64_t base, uint64_t nsect, int need_ntos)
{
    struct diskvol *dv = kzalloc(sizeof *dv);
    if (!dv) return 0;
    struct fat_io io = { dev, io_read, dev->ro || !dev->write ? 0 : io_write, io_alloc, io_free };
    if (fat_mount(&dv->fat, &io, base, nsect) == 0) {
        int found = 0;
        if (need_ntos) fat_list(&dv->fat, 0, has_ntos_cb, &found);
        if (!need_ntos || found) { dv->dev = dev; return dv; }
        fat_unmount(&dv->fat);
    }
    kfree(dv);
    return 0;
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

static struct diskvol *scan_device(struct blkdev *dev)
{
    uint8_t s[512];
    struct diskvol *dv = try_volume(dev, 0, dev->nsect, 1);        /* superfloppy (the floppy image on a disk/stick) */
    if (dv) return dv;
    if (blk_read(dev, 0, 1, s) || s[510] != 0x55 || s[511] != 0xAA) return 0;
    for (int i = 0; i < 4; i++) {                                  /* MBR */
        const uint8_t *e = s + 446 + i * 16;
        uint32_t lba = le32(e + 8), cnt = le32(e + 12);
        if (e[4] == 0xEE) {                                        /* protective MBR: GPT */
            uint8_t h[512];
            if (blk_read(dev, 1, 1, h) || memcmp(h, "EFI PART", 8)) continue;
            uint64_t ent_lba = le64(h + 72);
            uint32_t n = le32(h + 80), sz = le32(h + 84);
            if (sz < 128 || sz > 512 || (sz & (sz - 1)) || n > 256) continue;
            for (uint32_t k = 0; k < n; k++) {
                uint64_t byte = (uint64_t)k * sz;
                uint8_t sec[512];
                if (blk_read(dev, ent_lba + byte / 512, 1, sec)) break;
                const uint8_t *g = sec + byte % 512;
                int used = 0;
                for (int j = 0; j < 16; j++) used |= g[j];
                if (!used) continue;
                uint64_t first = le64(g + 32), last = le64(g + 40);
                if (last < first || last >= dev->nsect) continue;
                dv = try_volume(dev, first, last - first + 1, 1);
                if (dv) return dv;
            }
            continue;
        }
        if (!cnt || !lba || (uint64_t)lba + cnt > dev->nsect) continue;
        if (e[4] != 0x01 && e[4] != 0x04 && e[4] != 0x06 && e[4] != 0x0B && e[4] != 0x0C && e[4] != 0x0E && e[4] != 0xEF) continue;
        dv = try_volume(dev, lba, cnt, 1);
        if (dv) return dv;
    }
    return 0;
}

void diskfs_mount_boot(void)
{
    for (int i = 0; i < blk_count(); i++) {
        struct blkdev *dev = blk_get(i);
        struct diskvol *dv = scan_device(dev);
        if (!dv) continue;
        if (!vfs_disk_mount("disk", dv, NTOS_FS_RO)) {             /* read-only until write support lands */
            fat_unmount(&dv->fat);
            kfree(dv);
            return;
        }
        kprintf("NTOS: disk: /disk = %s FAT%u label='%s' serial=%08x %llu KiB free\n", dev->name, dv->fat.type, dv->fat.label,
                dv->fat.serial, (unsigned long long)(fat_free_bytes(&dv->fat) >> 10));
        return;
    }
    kprintf("NTOS: disk: boot volume not found on any block device\n");
}

/* ---- VFS callbacks ---------------------------------------------------------------------- */
struct load_ctx { struct vnode *dir; };

static int load_cb(void *arg, const struct fat_dirent *e)
{
    struct load_ctx *c = arg;
    vfs_disk_add(c->dir, e->name, (e->attr & FAT_ATTR_DIR) ? VN_DIR : VN_FILE, e->size, e->mtime, e->cluster);
    return 0;
}

int diskfs_load_dir(struct vnode *dir)
{
    struct diskvol *dv = dir->fs;
    struct load_ctx c = { dir };
    int r = fat_list(&dv->fat, dir->fcl, load_cb, &c);
    if (r < 0) kprintf("NTOS: disk: directory read error %d\n", r);
    return r;
}

int diskfs_read(struct vnode *v, uint64_t off, void *buf, size_t n)
{
    struct diskvol *dv = v->fs;
    int r = fat_read(&dv->fat, v->fcl, (uint32_t)v->size, off, buf, n);
    return r < 0 ? -NTOS_EIO : r;
}

void diskfs_statfs(void *fs, uint64_t *total, uint64_t *free_bytes)
{
    struct diskvol *dv = fs;
    *total = fat_total_bytes(&dv->fat);
    *free_bytes = fat_free_bytes(&dv->fat);
}

/* ---- boot self-test (disktest=1 on the command line) -------------------------------------- */
static uint32_t crc32_upd(uint32_t c, const uint8_t *p, size_t n)
{
    c = ~c;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1))); }
    return ~c;
}

void diskfs_selftest(void)
{
    static const char *const files[] = { "/disk/NTOS.SYS", "/disk/ramdisk.img", "/disk/EFI/BOOT/BOOTX64.EFI" };
    int bad = 0;
    for (unsigned i = 0; i < sizeof files / sizeof files[0]; i++) {
        size_t n = 0;
        uint8_t *b = vfs_read_all(0, files[i], &n);
        if (!b) { kprintf("NTOS: disktest FAIL cannot read %s\n", files[i]); bad = 1; continue; }
        kprintf("NTOS: disktest file %s size=%llu crc=%08x\n", files[i], (unsigned long long)n, crc32_upd(0, b, n));
        struct file *f;                                           /* odd-sized reads at odd offsets must agree */
        if (vfs_open(0, files[i], NTOS_O_READ, &f) == 0) {
            uint8_t t[333];
            for (uint64_t off = 1; off + sizeof t < n && off < 200000; off += 40009) {
                file_seek(f, (int64_t)off, 0);
                if (file_read(f, t, sizeof t, 0) != (ssize_t)sizeof t || memcmp(t, b + off, sizeof t)) { kprintf("NTOS: disktest FAIL read at %llu in %s\n", (unsigned long long)off, files[i]); bad = 1; break; }
            }
            file_unref(f);
        }
        kfree(b);
    }
    kprintf(bad ? "NTOS: disktest FAIL\n" : "NTOS: disktest ok\n");
}
