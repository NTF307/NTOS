/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Disk volumes in the VFS: finds the FAT volume the system booted from on the registered block
 * devices (superfloppy, MBR or GPT; the one holding NTOS.SYS) and mounts it at /disk.
 * The FAT code itself is portable (fs/fat/); this file only binds it to blk.c and vfs.c. */
#include "vfs.h"
#include "blk.h"
#include "../fs/fat/fat.h"
#include "../fs/iso9660/iso9660.h"

struct diskvol {
    int iso;                            /* 1: an ISO 9660 volume (CD-ROM), read only; else FAT */
    struct iso_vol isov;
    struct fat_vol fat;
    struct blkdev *dev;
    struct mutex mx;                    /* the FAT code and its sector cache are single-threaded */
    volatile int gone;                  /* the medium was pulled / ejected: every operation fails with EIO */
    volatile int checking;              /* SYS_FSCK is running on this volume */
    char mnt[16];                       /* removable media: mount name ("usb", "usb2", ...) */
    struct iso_xlist *xl;               /* ISO: extent lists of the scattered files (vnode fidx = index + 1) */
    unsigned nxl, xlcap;
};

struct iso_xlist { uint8_t n; struct iso_extent e[ISO_MAXEXT]; };
#define XL_MAX 1024                     /* scattered files per volume; more are left out */

static struct diskvol *boot_vol;                 /* the volume mounted at /disk */
static struct blkdev *boot_dev;                  /* the floppy the boot volume lives on, if it is removable (swap detection) */
static uint32_t boot_serial;
static char boot_label[16];
static volatile int boot_away;                   /* the boot floppy was taken out: /disk is unmounted until it comes back */
static struct diskvol *prescan;                  /* a floppy volume already scanned by diskfs_disk_changed */
static struct blkdev *prescan_dev;
uint64_t rtc_unix_time(void);
static uint64_t t_base, t_ms0;
static uint64_t io_now(void) { return t_base + (time_ms() - t_ms0) / 1000; }
static int io_flush(void *ctx) { return blk_flush(ctx); }

static int ferr(int r)                  /* FAT_E* -> -NTOS_E* */
{
    if (r >= 0) return r;
    switch (r) {
    case FAT_ENOSPC: return -NTOS_ENOSPC;
    case FAT_EEXIST: return -NTOS_EEXIST;
    case FAT_ENOTEMPTY: return -NTOS_ENOTEMPTY;
    case FAT_ENAME: return -NTOS_EINVAL;
    case FAT_ERO: return -NTOS_EPERM;
    case FAT_ENOMEM: return -NTOS_ENOMEM;
    default: return -NTOS_EIO;
    }
}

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
    dv->mx = (struct mutex)MUTEX_INIT;
    struct fat_io io = { dev, io_read, dev->ro || !dev->write ? 0 : io_write, io_alloc, io_free, io_flush, io_now };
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

static struct diskvol *scan_device(struct blkdev *dev, int need_ntos)
{
    uint8_t s[512];
    struct diskvol *dv = try_volume(dev, 0, dev->nsect, need_ntos);        /* superfloppy (the floppy image on a disk/stick) */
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
                dv = try_volume(dev, first, last - first + 1, need_ntos);
                if (dv) return dv;
            }
            continue;
        }
        if (!cnt || !lba || (uint64_t)lba + cnt > dev->nsect) continue;
        if (e[4] != 0x01 && e[4] != 0x04 && e[4] != 0x06 && e[4] != 0x0B && e[4] != 0x0C && e[4] != 0x0E && e[4] != 0xEF) continue;
        dv = try_volume(dev, lba, cnt, need_ntos);
        if (dv) return dv;
    }
    return 0;
}

/* the loader (bootinfo v2) tells which FAT volume NTOS.SYS came from: serial + label from its BPB */
static int is_loader_volume(const struct diskvol *dv)
{
    char l[12];
    size_t n = 11;
    memcpy(l, g_bi.vol_label, 11);
    while (n && l[n - 1] == ' ') n--;
    l[n] = 0;
    return dv->fat.serial == g_bi.vol_serial && strcmp(dv->fat.label, l) == 0;
}

/* The volume we keep as /disk: free clusters an interrupted write left behind, resync the FAT copies (fat_sweep); one log line each. Read-only and big volumes: nothing. */
static void sweep_volume(struct diskvol *dv)
{
    if (dv->fat.ro) return;
    fat_sweep(&dv->fat);
    if (dv->fat.lost_freed) kprintf("NTOS: fat: freed %u lost cluster(s) (%u KiB) at mount\n", dv->fat.lost_freed, dv->fat.lost_freed * dv->fat.spc / 2);
    if (dv->fat.fat2_fixed) kprintf("NTOS: fat: second FAT copy differed in %u sector(s), rewritten from the first\n", dv->fat.fat2_fixed);
    if (dv->fat.sweep_zero) kprintf("NTOS: fat: %u empty file(s) still own a cluster chain (kept)\n", dv->fat.sweep_zero);
    if (dv->fat.sweep_err) kprintf("NTOS: fat: lost-cluster sweep abandoned (%d), nothing more was freed\n", dv->fat.sweep_err);
}

/* mounts the first volume (from block device index `from` on) that holds NTOS.SYS; match_only: it must also be the volume the loader booted from */
static int mount_pass(int match_only, int from)
{
    for (int i = from; i < blk_count(); i++) {
        struct blkdev *dev = blk_get(i);
        if (!dev || dev->nomedia || blk_pin(dev)) continue;
        struct diskvol *dv = scan_device(dev, 1);
        if (!dv) { blk_unpin(dev); continue; }
        if (match_only && !is_loader_volume(dv)) { fat_unmount(&dv->fat); kfree(dv); blk_unpin(dev); continue; }
        sweep_volume(dv);
        if (!vfs_disk_mount("disk", dv, dv->fat.ro ? NTOS_FS_RO : 0)) {
            fat_unmount(&dv->fat);
            kfree(dv);
            blk_unpin(dev);
            return 1;
        }
        boot_vol = dv;
        if (dev->removable) { boot_dev = dev; boot_serial = dv->fat.serial; strncpy(boot_label, dv->fat.label, sizeof boot_label - 1); }
        kprintf("NTOS: disk: /disk = %s FAT%u label='%s' serial=%08x %llu KiB free\n", dev->name, dv->fat.type, dv->fat.label,
                dv->fat.serial, (unsigned long long)(fat_free_bytes(&dv->fat) >> 10));
        return 1;
    }
    return 0;
}

/* ---- booting from a CD: the El Torito image (ntos.img as an emulated floppy, or the UEFI image) is a block device of its own ("cdb0"), read-only,
 * a window into the disc; the boot volume search below then finds NTOS.SYS on it like on any floppy. /config and /home cannot be saved. ---- */
struct cdboot { struct blkdev blk; struct blkdev *cd; uint64_t base; };
static struct cdboot cdboots[2];
static int ncdboot;

static int cb_read(struct blkdev *b, uint64_t lba, uint32_t n, void *buf)      /* blk.c's mutex is held: call the drive's own read */
{
    struct cdboot *c = b->drv;
    if (c->cd->nomedia || c->base + lba + n > c->cd->nsect) return -1;
    return c->cd->read(c->cd, c->base + lba, n, buf);
}

static void cdboot_probe(void)
{
    for (int i = 0; i < blk_count(); i++) {
        struct blkdev *cd = blk_get(i);
        if (!cd || !cd->optical || cd->nomedia || !cd->nsect || ncdboot >= 2) continue;
        struct iso_vol v;
        struct iso_io io = { cd, io_read, io_alloc, io_free };
        struct iso_boot ib;
        if (iso_mount(&v, &io, 0, cd->nsect) || iso_boot_info(&v, &ib)) continue;
        for (int k = 0; k < ib.count && ncdboot < 2; k++) {
            const struct iso_boot_entry *e = &ib.e[k];
            uint32_t sectors = e->media == ISO_BOOT_FD12 ? 2400 : e->media == ISO_BOOT_FD144 ? 2880 : e->media == ISO_BOOT_FD288 ? 5760
                             : (e->media == ISO_BOOT_NOEMU && e->platform == 0xEF && e->sectors >= 64) ? e->sectors : 0;      /* floppy emulation, or a UEFI system image */
            uint64_t base = (uint64_t)e->image_block * 4;
            int dup = 0;
            for (int j = 0; j < ncdboot; j++) dup |= cdboots[j].base == base;                      /* the BIOS and UEFI entries may share one image */
            if (!sectors || dup || base + sectors > cd->nsect) continue;
            struct cdboot *c = &cdboots[ncdboot];
            memset(c, 0, sizeof *c);
            c->cd = cd; c->base = base;
            c->blk.drv = c;
            c->blk.nsect = sectors;
            c->blk.ro = 1;
            c->blk.read = cb_read;
            strcpy(c->blk.name, "cdb0"); c->blk.name[3] = (char)('0' + ncdboot);
            if (blk_register(&c->blk) == 0) ncdboot++;
        }
    }
}

/* the boot volume lives on this CD (its image): the disc cannot be ejected */
int diskfs_cd_is_boot(struct blkdev *cd)
{
    for (int i = 0; i < ncdboot; i++)
        if (cdboots[i].cd == cd && boot_vol && boot_vol->dev == &cdboots[i].blk) return 1;
    return 0;
}

void diskfs_mount_boot(void)
{
    cdboot_probe();
    t_base = rtc_unix_time();
    t_ms0 = time_ms();
    int known = g_bi.vol_serial != 0;                  /* loader identified the volume: look for exactly that one first */
    int scanned = 0;
    uint64_t t0 = time_ms();
    for (;;) {
        int n = blk_count();
        if (mount_pass(known, scanned)) return;
        scanned = n;
        /* Booted from a medium we cannot see yet? USB sticks enumerate in the background: give them a few seconds. */
        if (g_bi.boot_media == NTOS_BOOTMEDIA_FLOPPY || !usb_probing() || time_ms() - t0 > 8000) break;
        sleep_ms(100);
    }
    if (known && mount_pass(0, 0)) return;             /* not found by identity: the first volume with NTOS.SYS */
    kprintf("NTOS: disk: boot volume not found on any block device\n");
}

/* ---- VFS callbacks ---------------------------------------------------------------------- */
struct load_ctx { struct vnode *dir; };

/* NTOS.SYS, RAMDISK.IMG, EFI/BOOT/BOOTX64.EFI and the directories that lead to it (stage 2 lives in reserved
 * sectors outside the file system). Only on the boot volume's root tree. */
static int is_boot_file(const struct vnode *dir, const char *name)
{
    if (dir->volroot)
        return fat_name_eq(name, "NTOS.SYS") || fat_name_eq(name, "RAMDISK.IMG") || fat_name_eq(name, "EFI");
    if (dir->parent && dir->parent->volroot && fat_name_eq(dir->name, "EFI")) return fat_name_eq(name, "BOOT");
    if (dir->parent && dir->parent->parent && dir->parent->parent->volroot && fat_name_eq(dir->name, "BOOT") &&
        fat_name_eq(dir->parent->name, "EFI")) return fat_name_eq(name, "BOOTX64.EFI");
    return 0;
}

static int load_cb(void *arg, const struct fat_dirent *e)
{
    struct load_ctx *c = arg;
    struct vnode *n = vfs_disk_add(c->dir, e->name, (e->attr & FAT_ATTR_DIR) ? VN_DIR : VN_FILE, e->size, e->mtime, e->cluster, e->eidx, e->nlfn);
    if (n && is_boot_file(c->dir, e->name)) n->ro = 1;      /* the VFS then refuses write/unlink/rename: the medium stays bootable */
    return 0;
}

static struct fat_ref ref_of(const struct vnode *v)
{
    struct fat_ref r = { v->parent ? v->parent->fcl : 0, v->fidx, v->fcl, (uint32_t)v->size, v->fnl,
                         v->type == VN_DIR ? FAT_ATTR_DIR : 0x20 };
    return r;
}

static int iso_load_cb(void *arg, const struct iso_dirent *e)
{
    struct load_ctx *c = arg;
    struct diskvol *dv = c->dir->fs;                                 /* dv->mx is held by diskfs_load_dir */
    uint32_t xi = 0;
    if (e->next > 1) {                                              /* scattered file: its extent list lives in the volume */
        if (dv->nxl == dv->xlcap) {
            unsigned nc = dv->xlcap ? dv->xlcap * 2 : 16;
            if (nc > XL_MAX || dv->nxl >= XL_MAX) return 0;
            struct iso_xlist *nl = kmalloc(nc * sizeof *nl);
            if (!nl) return 0;
            if (dv->xl) { memcpy(nl, dv->xl, dv->nxl * sizeof *nl); kfree(dv->xl); }
            dv->xl = nl; dv->xlcap = nc;
        }
        dv->xl[dv->nxl].n = e->next;
        memcpy(dv->xl[dv->nxl].e, e->ext, sizeof e->ext);
        xi = ++dv->nxl;
    }
    vfs_disk_add(c->dir, e->name, e->is_dir ? VN_DIR : VN_FILE, e->size, e->mtime, e->extent, xi, 0);
    return 0;
}

int diskfs_load_dir(struct vnode *dir)
{
    struct diskvol *dv = dir->fs;
    struct load_ctx c = { dir };
    if (dv->gone) return -NTOS_EIO;
    mutex_lock(&dv->mx);
    int r = dv->iso ? iso_list(&dv->isov, dir->fcl, (uint32_t)dir->size, iso_load_cb, &c) : fat_list(&dv->fat, dir->fcl, load_cb, &c);
    mutex_unlock(&dv->mx);
    if (r < 0) kprintf("NTOS: disk: directory read error %d\n", r);
    return r;
}

int diskfs_read(struct vnode *v, uint64_t off, void *buf, size_t n)
{
    struct diskvol *dv = v->fs;
    if (dv->gone) return -NTOS_EIO;
    mutex_lock(&dv->mx);
    int r = dv->iso ? (v->fidx && v->fidx <= dv->nxl ? iso_read_ext(&dv->isov, dv->xl[v->fidx - 1].e, dv->xl[v->fidx - 1].n, (uint64_t)v->size, off, buf, n)
                                 : iso_read(&dv->isov, v->fcl, (uint64_t)v->size, off, buf, n)) : fat_read(&dv->fat, v->fcl, (uint32_t)v->size, off, buf, n);
    mutex_unlock(&dv->mx);
    return r < 0 ? -NTOS_EIO : r;
}

void diskfs_statfs(void *fs, uint64_t *total, uint64_t *free_bytes)
{
    struct diskvol *dv = fs;
    if (dv->gone) { *total = *free_bytes = 0; return; }
    mutex_lock(&dv->mx);
    if (dv->iso) { *total = (uint64_t)dv->isov.blocks * 2048; *free_bytes = 0; }
    else { *total = fat_total_bytes(&dv->fat); *free_bytes = fat_free_bytes(&dv->fat); }
    mutex_unlock(&dv->mx);
}

int diskfs_create(struct vnode *dir, struct vnode *v, const char *name, int is_dir)
{
    struct diskvol *dv = dir->fs;
    struct fat_ref r;
    if (dv->gone) return -NTOS_EIO;
    mutex_lock(&dv->mx);
    int e = fat_create(&dv->fat, dir->fcl, name, is_dir, &r);
    mutex_unlock(&dv->mx);
    if (e) return ferr(e);
    v->fcl = r.first; v->fidx = r.eidx; v->fnl = r.nlfn; v->size = 0;
    return 0;
}

int diskfs_write(struct vnode *v, uint64_t off, const void *buf, size_t n)
{
    struct diskvol *dv = v->fs;
    struct fat_ref r = ref_of(v);
    if (dv->gone) return -NTOS_EIO;
    mutex_lock(&dv->mx);
    int e = fat_write(&dv->fat, &r, off, buf, n);
    mutex_unlock(&dv->mx);
    v->fcl = r.first;                       /* an empty file got its first cluster */
    if (r.size > v->size) v->size = r.size;
    return ferr(e);
}

int diskfs_truncate(struct vnode *v, uint64_t size)
{
    struct diskvol *dv = v->fs;
    struct fat_ref r = ref_of(v);
    if (dv->gone) return -NTOS_EIO;
    mutex_lock(&dv->mx);
    int e = fat_truncate(&dv->fat, &r, size);
    mutex_unlock(&dv->mx);
    if (!e) { v->fcl = r.first; v->size = r.size; }
    return ferr(e);
}

int diskfs_remove(struct vnode *v)
{
    struct diskvol *dv = v->fs;
    struct fat_ref r = ref_of(v);
    if (dv->gone) return -NTOS_EIO;
    mutex_lock(&dv->mx);
    int e = fat_remove(&dv->fat, &r);
    mutex_unlock(&dv->mx);
    return ferr(e);
}

int diskfs_rename(struct vnode *v, struct vnode *newdir, const char *name)
{
    struct diskvol *dv = v->fs;
    struct fat_ref r = ref_of(v);
    if (dv->gone) return -NTOS_EIO;
    mutex_lock(&dv->mx);
    int e = fat_rename(&dv->fat, &r, newdir->fcl, name);
    mutex_unlock(&dv->mx);
    if (!e) { v->fidx = r.eidx; v->fnl = r.nlfn; }
    return ferr(e);
}

int diskfs_sync(void *fs)
{
    struct diskvol *dv = fs;
    if (dv->iso || dv->gone) return 0;      /* read only, or the medium is gone */
    mutex_lock(&dv->mx);
    int e = fat_sync(&dv->fat);
    if (!e) e = blk_flush(dv->dev) ? FAT_EIO : 0;
    mutex_unlock(&dv->mx);
    if (e) { kprintf("NTOS: disk: sync error %d\n", e); persist_note_error(-NTOS_EIO); }
    return e ? -NTOS_EIO : 0;
}

/* ---- removable media: FAT volumes of USB sticks / card-reader slots at /usb, /usb2, ... ---- */
#define MAX_RVOLS 8
static struct diskvol *rvols[MAX_RVOLS];                                 /* mounted removable volumes (zombies included until released) */
static struct mutex rv_mx = MUTEX_INIT;

static int boot_return(struct blkdev *b, struct diskvol *dv);

/* SYS_FSCK: a read-only check of the FAT volume mounted at `mount` ("/disk" or a removable medium such as "/usb"). The volume is locked meanwhile. */
int diskfs_fsck(const char *mount, struct ntos_fsck *out)
{
    struct diskvol *dv = 0;
    memset(out, 0, sizeof *out);
    if (!strcmp(mount, "/disk")) { if (!boot_away) dv = boot_vol; }
    else if (mount[0] == '/' && mount[1]) {
        mutex_lock(&rv_mx);
        for (int i = 0; i < MAX_RVOLS; i++) if (rvols[i] && !rvols[i]->gone && !rvols[i]->iso && !strcmp(rvols[i]->mnt, mount + 1)) { dv = rvols[i]; break; }
        mutex_unlock(&rv_mx);
    }
    if (!dv || dv->iso || dv->gone) return -NTOS_ENOENT;
    if (dv->checking) return -NTOS_EBUSY;
    dv->checking = 1;
    struct fat_report rp;
    memset(&rp, 0, sizeof rp);
    mutex_lock(&dv->mx);
    int r = dv->gone ? FAT_EIO : fat_check(&dv->fat, &rp);
    mutex_unlock(&dv->mx);
    dv->checking = 0;
    out->fat_type = rp.type; out->clusters = rp.clusters; out->files = rp.files; out->dirs = rp.dirs;
    out->used_clusters = rp.used; out->bad_marked = rp.bad_marked; out->lost_clusters = rp.lost; out->cross_links = rp.cross_links;
    out->bad_chains = rp.bad_chains; out->size_mismatch = rp.size_mismatch; out->fat_diff = rp.fat_diff; out->problems = rp.problems;
    out->flags = (rp.incomplete ? NTOS_FSCK_INCOMPLETE : 0) | (rp.dirty ? NTOS_FSCK_DIRTY : 0) | (rp.ro ? NTOS_FSCK_READONLY : 0);
    kprintf("NTOS: fsck %s: FAT%u %u clusters, %u files, %u dirs: %u problems (lost %u, cross-linked %u, bad chains %u, size %u, FAT copies %u)%s\n",
            mount, rp.type, rp.clusters, rp.files, rp.dirs, rp.problems, rp.lost, rp.cross_links, rp.bad_chains, rp.size_mismatch, rp.fat_diff,
            rp.incomplete ? ", INCOMPLETE" : "");
    return r == FAT_ENOMEM ? -NTOS_ENOMEM : r ? -NTOS_EIO : 0;
}


static int floppy_writable(void)
{
    const char *v = cmdline_get("floppyrw");
    return v && v[0] == '1' && (v[1] == 0 || v[1] == ' ');
}

/* Mounts the first FAT volume of `dev` (no NTOS.SYS needed). 0 = mounted (mnt, label filled), -1 none, 1 = the boot volume on a hard disk (not
 * listed), 2 = the boot volume on removable media, 3 = the boot volume, plugged in again (label filled). */
static int cd_mount(struct blkdev *dev, char *mnt, size_t msz, char *label, size_t lsz, int *ro);
static int cd_store(struct blkdev *dev, struct diskvol *dv);

int diskfs_media_mount(struct blkdev *dev, char *mnt, size_t msz, char *label, size_t lsz, int *ro)
{
    if (boot_vol && boot_vol->dev == dev) return boot_dev == dev ? 2 : 1;   /* the boot stick is /disk (2: listed in the media table, 1: not) */
    if (dev->optical) return cd_mount(dev, mnt, msz, label, lsz, ro);       /* CD/DVD: ISO 9660 at /cdrom */
    int floppy = dev->changed != 0;                                      /* floppy drive: /floppy, read-only, one at a time */
    struct diskvol *dv;
    if (prescan_dev == dev && prescan) { dv = prescan; prescan = 0; }
    else {
        if (blk_pin(dev)) return -1;
        dv = scan_device(dev, 0);
    }
    if (!dv) { blk_unpin(dev); return -1; }
    if (boot_away && boot_return(dev, dv)) return 3;                      /* the boot stick, plugged in again */
    if (cd_store(dev, dv)) return 3;                                      /* booted from a CD: a stick with NTOSCFG.TXT is the settings store */
    if (floppy && !floppy_writable()) dv->fat.ro = 1;                    /* floppyrw=1 on the command line: add-on disks can be written */
    mutex_lock(&rv_mx);
    int slot = -1;
    for (int i = 0; i < MAX_RVOLS && slot < 0; i++) if (!rvols[i]) slot = i;
    struct vnode *root = 0;
    if (slot >= 0) {
        for (int k = 1; k <= (floppy ? 1 : 9) && !root; k++) {
            char name[8] = "usb";
            if (floppy) strcpy(name, "floppy");
            else if (k > 1) { name[3] = (char)('0' + k); name[4] = 0; }
            root = vfs_disk_mount(name, dv, (dev->ro || dv->fat.ro) ? NTOS_FS_RO : 0);
            if (root) { strncpy(dv->mnt, name, sizeof dv->mnt - 1); }
        }
    }
    if (root) { dv->dev = dev; rvols[slot] = dv; }
    mutex_unlock(&rv_mx);
    if (!root) { fat_unmount(&dv->fat); kfree(dv); blk_unpin(dev); return -1; }
    strncpy(mnt, dv->mnt, msz - 1); mnt[msz - 1] = 0;
    strncpy(label, dv->fat.label, lsz - 1); label[lsz - 1] = 0;
    *ro = dev->ro || dv->fat.ro;
    return 0;
}

/* ---- booted from a CD: /disk is the read-only image, settings are RAM only. A FAT stick with NTOSCFG.TXT in its root takes over as /disk
 * (the NTOS disk: /config and /home are saved to it, as to a boot floppy that was taken out and put back). ---- */
static int marker_cb(void *arg, const struct fat_dirent *e)
{
    if (!(e->attr & FAT_ATTR_DIR) && fat_name_eq(e->name, "NTOSCFG.TXT")) { *(int *)arg = 1; return 1; }
    return 0;
}

static int store_event;

int diskfs_booted_from_cd(void)
{
    return boot_vol && boot_vol->dev && boot_vol->dev->name[0] == 'c' && boot_vol->dev->name[1] == 'd' && boot_vol->dev->name[2] == 'b';
}

/* dv (a mounted-nowhere FAT volume of the removable dev) replaces the CD image as /disk */
static int cd_store_take(struct blkdev *dev, struct diskvol *dv);

static int cd_store(struct blkdev *dev, struct diskvol *dv)
{
    if (!diskfs_booted_from_cd()) return 0;
    if (dev->optical || dev->ro || dv->fat.ro) return 0;
    int found = 0;
    fat_list(&dv->fat, 0, marker_cb, &found);
    if (!found) return 0;
    return cd_store_take(dev, dv);
}

static int cd_store_take(struct blkdev *dev, struct diskvol *dv)
{
    struct diskvol *old = boot_vol;
    boot_vol = 0;
    old->gone = 1;
    void *fs = 0;
    if (vfs_disk_unmount("disk", &fs) == 1) diskfs_release(fs);
    if (!vfs_disk_mount("disk", dv, 0)) { kprintf("NTOS: disk: the settings stick %s could not be mounted as /disk\n", dev->name); return 0; }
    boot_vol = dv;
    boot_dev = dev;
    boot_serial = dv->fat.serial;
    strncpy(boot_label, dv->fat.label, sizeof boot_label - 1);
    boot_away = 0;
    dv->dev = dev;
    kprintf("NTOS: disk: /disk = %s FAT%u label='%s' (NTOSCFG.TXT: the settings store; the CD no longer is /disk)\n", dev->name, dv->fat.type, dv->fat.label);
    store_event = persist_attach();
    return 1;
}

int diskfs_store_event(void) { int e = store_event; store_event = 0; return e; }

/* "Use this stick for settings": the stick is mounted at /usbN already. NTOSCFG.TXT is written to it, then it is taken out of /usbN and mounted as /disk. */
int diskfs_store_adopt(struct blkdev *dev)
{
    if (!diskfs_booted_from_cd() || dev->optical) return -NTOS_EINVAL;
    struct diskvol *dv = 0;
    mutex_lock(&rv_mx);
    for (int i = 0; i < MAX_RVOLS; i++) if (rvols[i] && rvols[i]->dev == dev && !rvols[i]->gone && !rvols[i]->iso) { dv = rvols[i]; break; }
    mutex_unlock(&rv_mx);
    if (!dv) return -NTOS_ENOENT;
    if (dev->ro || dv->fat.ro) return -NTOS_EPERM;
    char path[40], busy[96];
    ksnprintf(path, sizeof path, "/%s/NTOSCFG.TXT", dv->mnt);
    if (vfs_disk_busy(dv->mnt, 0, busy, sizeof busy)) return -NTOS_EBUSY;
    struct file *f;
    static const char msg[] = "NTOS settings store: /CONFIG and /HOME on this stick are loaded and saved by NTOS when it runs from a CD.\r\n";
    int r = vfs_open(0, path, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &f);
    if (r) return r;
    ssize_t w = file_write(f, msg, sizeof msg - 1, 0);
    file_unref(f);
    if (w != (ssize_t)sizeof msg - 1) return -NTOS_EIO;
    vfs_sync();
    void *fs = 0;
    if (vfs_disk_unmount(dv->mnt, &fs) != 1) return -NTOS_EBUSY;      /* something opened a file meanwhile: it stays mounted until closed */
    mutex_lock(&rv_mx);
    for (int i = 0; i < MAX_RVOLS; i++) if (rvols[i] == dv) rvols[i] = 0;
    mutex_unlock(&rv_mx);
    return cd_store_take(dev, dv) ? 0 : -NTOS_EIO;
}

/* disktest=cdstore (booted from the NTOS CD with a settings stick attached): the stick's /CONFIG must show up in /config, and a new file must reach the stick */
static void cdstore_thread(void *arg)
{
    (void)arg;
    int ok = 0;
    for (int i = 0; i < 600 && !ok; i++) {
        size_t n = 0;
        uint8_t *b = vfs_read_all(0, "/config/ptest.txt", &n);
        if (b) { kprintf("NTOS: cdstore restored %.*s\n", (int)(n < 40 ? n : 40), (const char *)b); kfree(b); ok = 1; }
        else sleep_ms(100);
    }
    if (!ok) { kprintf("NTOS: cdstore FAIL no settings arrived\n"); return; }
    struct file *f;
    static const char msg[] = "saved from the CD session";
    if (vfs_open(0, "/config/saved.txt", NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &f) == 0) { file_write(f, msg, sizeof msg - 1, 0); file_unref(f); }
    vfs_sync();
    struct ntos_persist_status ps;
    for (int i = 0; i < 300; i++) { persist_status(&ps); if (!ps.pending) break; sleep_ms(100); }
    persist_status(&ps);
    kprintf("NTOS: cdstore %s pending=%u dev=%s\n", ps.pending ? "FAIL" : "ok", ps.pending, ps.dev_name);
}

/* disktest=cdstick (booted from the CD, console=1): a setting changed in RAM; the test types `usestick /usb`; the change must be in /config/ram-backup afterwards */
static void cdstick_thread(void *arg)
{
    (void)arg;
    struct file *f;
    static const char msg[] = "changed before the stick";
    if (vfs_open(0, "/config/early.txt", NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &f) == 0) { file_write(f, msg, sizeof msg - 1, 0); file_unref(f); }
    kprintf("NTOS: cdstick early written\n");
    for (int i = 0; i < 1200; i++) {
        size_t n = 0;
        uint8_t *b = vfs_read_all(0, "/config/ram-backup/early.txt", &n);
        if (b) { int same = n == sizeof msg - 1 && !memcmp(b, msg, n); kfree(b); kprintf("NTOS: cdstick backup %s\n", same ? "ok" : "differs"); sleep_ms(1500); break; }
        sleep_ms(100);
    }
    vfs_sync();
    struct ntos_persist_status ps;
    for (int i = 0; i < 300; i++) { persist_status(&ps); if (!ps.pending) break; sleep_ms(100); }
    sleep_ms(1500);
    vfs_sync();
    persist_status(&ps);
    kprintf("NTOS: cdstick done pending=%u dev=%s\n", ps.pending, ps.dev_name);
}

void diskfs_cdstick_test(void) { thread_create("cdstick", cdstick_thread, 0); }

void diskfs_cdstore_test(void) { thread_create("cdstore", cdstore_thread, 0); }

/* Unmounts the removable volume of `dev` (if any): flush=1 for an orderly eject, 0 when the medium is already gone. */
void diskfs_media_unmount(struct blkdev *dev, int flush)
{
    struct diskvol *dv = 0;
    mutex_lock(&rv_mx);
    for (int i = 0; i < MAX_RVOLS; i++) if (rvols[i] && rvols[i]->dev == dev && !rvols[i]->gone) { dv = rvols[i]; break; }
    mutex_unlock(&rv_mx);
    if (!dv) return;
    if (flush && !dv->iso && !dv->fat.ro) {
        mutex_lock(&dv->mx);
        int e = fat_sync(&dv->fat);
        if (!e) blk_flush(dev);
        mutex_unlock(&dv->mx);
    }
    dv->gone = 1;                                                        /* open files fail from now on */
    void *fs = 0;
    int r = vfs_disk_unmount(dv->mnt, &fs);
    if (r == 1) diskfs_release(fs);                                      /* nothing open: free now; else the last close frees it */
}

/* A floppy disk was swapped or removed (blk_changed). The old volume (/disk when it was the boot floppy, else /floppy) is dropped; the
 * new disk is mounted at /disk when it is the boot floppy again (same serial and label), else read-only at /floppy. */
/* The boot volume's device is gone (floppy taken out, USB stick pulled): /disk goes away, /config and /home saves wait in their queue */
int diskfs_boot_removed(struct blkdev *b)
{
    if (!boot_vol || boot_vol->dev != b) return 0;
    struct diskvol *dv = boot_vol;
    boot_vol = 0;
    boot_away = 1;
    dv->gone = 1;
    void *fs = 0;
    if (vfs_disk_unmount("disk", &fs) == 1) diskfs_release(fs);
    kprintf("NTOS: disk: the boot disk was taken out (%s)\n", b->name);
    return 1;
}

/* A volume with the boot volume's serial and label shows up while /disk is away: it becomes /disk again (dv is scanned and its device pinned) */
static int boot_return(struct blkdev *b, struct diskvol *dv)
{
    if (!boot_away || dv->fat.serial != boot_serial || strcmp(dv->fat.label, boot_label)) return 0;
    if (!vfs_disk_mount("disk", dv, dv->fat.ro ? NTOS_FS_RO : 0)) return 0;
    boot_vol = dv;
    boot_dev = b;
    boot_away = 0;
    kprintf("NTOS: disk: the boot disk is back, /disk mounted (%s)\n", b->name);
    persist_kick();
    return 1;
}

void diskfs_disk_changed(struct blkdev *b)
{
    media_removed(b);                                                    /* boot disk: /disk goes away first (media_removed), its table entry too */
    blk_ack_change(b);
    if (b->nomedia) { kprintf("NTOS: disk: %s is empty\n", b->name); return; }
    if (blk_pin(b)) return;
    struct diskvol *dv = scan_device(b, 0);
    if (!dv) { blk_unpin(b); media_inserted(b); return; }                 /* not FAT: announced, not mounted */
    prescan = dv;                                                         /* media_inserted -> diskfs_media_mount: the boot disk coming back is recognised there */ prescan_dev = b;
    media_inserted(b);
    if (prescan) { fat_unmount(&prescan->fat); kfree(prescan); prescan = 0; blk_unpin(b); }   /* media_inserted did not take it */
    prescan_dev = 0;
}

/* floppy disk-change line, once a second */
static void floppy_poller(void *arg)
{
    (void)arg;
    for (;;) {
        sleep_ms(1000);
        for (int i = 0; i < blk_count(); i++) {
            struct blkdev *b = blk_get(i);
            if (b && b->changed && blk_changed(b)) diskfs_disk_changed(b);
        }
    }
}

void diskfs_floppy_start(void)
{
    for (int i = 0; i < blk_count(); i++) {
        struct blkdev *b = blk_get(i);
        if (b && b->changed) { thread_create("floppy-poll", floppy_poller, 0); return; }
    }
}

void diskfs_release(void *fs)
{
    struct diskvol *dv = fs;
    mutex_lock(&rv_mx);
    for (int i = 0; i < MAX_RVOLS; i++) if (rvols[i] == dv) rvols[i] = 0;
    mutex_unlock(&rv_mx);
    if (!dv->iso) fat_unmount(&dv->fat);
    if (dv->xl) kfree(dv->xl);
    blk_unpin(dv->dev);
    kfree(dv);
}

struct extent_ctx { const char *name; uint32_t cluster, size; int found; };
static int extent_cb(void *arg, const struct fat_dirent *e)
{
    struct extent_ctx *c = arg;
    if (!(e->attr & FAT_ATTR_DIR) && fat_name_eq(e->name, c->name)) { c->cluster = e->cluster; c->size = e->size; c->found = 1; return 1; }
    return 0;
}

int diskfs_boot_create_contig(const char *name, uint32_t bytes)
{
    if (!boot_vol || boot_vol->iso) return -1;
    struct fat_ref ref;
    mutex_lock(&boot_vol->mx);
    int r = fat_create_contig(&boot_vol->fat, 0, name, bytes, &ref);
    mutex_unlock(&boot_vol->mx);
    return r ? -1 : 0;
}

int diskfs_boot_extent(const char *name, struct blkdev **dev, uint64_t *lba, uint32_t *nsect)
{
    if (!boot_vol || boot_vol->iso) return -1;
    struct extent_ctx c = { name, 0, 0, 0 };
    mutex_lock(&boot_vol->mx);
    int r = fat_list(&boot_vol->fat, 0, extent_cb, &c);
    if (!r || r > 0) r = c.found ? fat_contig(&boot_vol->fat, c.cluster, c.size, lba) : -1;
    mutex_unlock(&boot_vol->mx);
    if (r) return -1;
    *dev = boot_vol->dev;
    *nsect = c.size / 512;
    return 0;
}

int diskfs_boot_panic_ok(void) { return boot_vol && !boot_vol->iso && !boot_vol->fat.ro && boot_vol->dev->panic_ok; }

int diskfs_boot_slow(void) { return (boot_vol && boot_vol->dev->slow) || boot_away; }

int diskfs_boot_away(void) { return boot_away; }

int diskfs_boot_removable(void) { return boot_dev != 0; }
struct blkdev *diskfs_boot_device(char *label, size_t lsz)         /* the removable device the boot volume lives on (or is away from) */
{
    if (boot_dev && label) { strncpy(label, boot_label, lsz - 1); label[lsz - 1] = 0; }
    return boot_dev;
}

void diskfs_persist_status(struct ntos_persist_status *out)
{
    memset(out, 0, sizeof *out);
    if (boot_away && boot_dev) { out->state = NTOS_PERSIST_ERROR; strncpy(out->dev_name, boot_dev->name, sizeof out->dev_name - 1); return; }   /* saves wait for the boot disk */
    if (!boot_vol) { out->state = NTOS_PERSIST_NONE; return; }
    out->state = boot_vol->fat.ro ? NTOS_PERSIST_RO : NTOS_PERSIST_OK;
    out->bytes_free = fat_free_bytes(&boot_vol->fat);
    strncpy(out->dev_name, boot_vol->dev->name, sizeof out->dev_name - 1);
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

/* disktest=cdrom: files of the test ISO (tools/qemutest.py) read back through /cdrom */
void diskfs_cdtest(void)
{
    static const char *const files[] = { "/cdrom/readme.txt", "/cdrom/data/Long File Name.bin", "/cdrom/data/deep/er/big.bin", "/cdrom/data/scattered.bin",
        "/cdrom/data/J\xc3\xb6liet na\xc3\xafve \xe2\x98\x83 name.txt" };      /* Joliet: Jöliet naïve ☃ name.txt (UTF-8) */
    int bad = 0;
    for (unsigned i = 0; i < sizeof files / sizeof files[0]; i++) {
        size_t n = 0;
        uint8_t *b = vfs_read_all(0, files[i], &n);
        if (!b) { kprintf("NTOS: cdtest FAIL cannot read %s\n", files[i]); bad = 1; continue; }
        kprintf("NTOS: cdtest file %s size=%llu crc=%08x\n", files[i], (unsigned long long)n, crc32_upd(0, b, n));
        kfree(b);
    }
    kprintf(bad ? "NTOS: cdtest FAIL\n" : "NTOS: cdtest ok\n");
}

/* ---- persistence self-test (disktest=persist[-nosync]): the first boot writes, the next boot verifies ---- */
static void pat(uint8_t *b, size_t n, uint32_t seed)
{
    uint32_t x = seed * 2654435761u + 1;
    for (size_t i = 0; i < n; i++) { x = x * 1664525u + 1013904223u; b[i] = (uint8_t)(x >> 24); }
}

static int put_file(const char *path, uint32_t seed, size_t n, int flags)
{
    struct file *f;
    int r = vfs_open(0, path, NTOS_O_WRITE | flags, &f);
    if (r) { kprintf("NTOS: persist: open %s failed %d\n", path, r); return r; }
    uint8_t *b = kmalloc(n ? n : 1);
    if (!b) { file_unref(f); return -NTOS_ENOMEM; }
    pat(b, n, seed);
    for (size_t o = 0; o < n && r >= 0;) {
        size_t c = n - o < 3001 ? n - o : 3001;
        ssize_t w = file_write(f, b + o, c, 0);
        if (w != (ssize_t)c) { kprintf("NTOS: persist: write %s at %zu returned %d\n", path, o, (int)w); r = -NTOS_EIO; break; }
        o += c;
    }
    kfree(b);
    file_unref(f);
    return r;
}

static int expect_file(const char *path, uint32_t seed, size_t n)
{
    size_t got = 0;
    uint8_t *b = vfs_read_all(0, path, &got);
    if (!b) { kprintf("NTOS: persist: FAIL missing %s\n", path); return 1; }
    uint8_t *w = kmalloc(n ? n : 1);
    int bad = 0;
    if (w) { pat(w, n, seed); bad = got != n || memcmp(b, w, n); kfree(w); }
    if (bad) kprintf("NTOS: persist: FAIL %s size %zu (want %zu) or content differs\n", path, got, n);
    kfree(b);
    return bad;
}

void diskfs_persist_test(int do_sync)
{
    struct ntos_stat st;
    int bad = 0;
    if (vfs_stat(0, "/disk/PTEST/DONE.TXT", &st) == 0) {                 /* second boot: verify what the first one left */
        bad += expect_file("/disk/PTEST/small.txt", 11, 100);
        bad += expect_file("/disk/PTEST/Long File Name Test.dat", 12, 70000);
        bad += expect_file("/disk/PTEST/Sub Dir/deep.bin", 13, 5000);
        bad += expect_file("/disk/PTEST/Renamed Name.tmp", 14, 3000);
        bad += expect_file("/disk/PTEST/over.txt", 15, 40);
        bad += expect_file("/disk/PTEST/big.bin", 17, 300000);
        if (vfs_stat(0, "/disk/PTEST/gone.txt", &st) == 0) { kprintf("NTOS: persist: FAIL deleted file is back\n"); bad++; }
        if (vfs_stat(0, "/disk/PTEST/old.tmp", &st) == 0) { kprintf("NTOS: persist: FAIL renamed file kept its old name\n"); bad++; }
        kprintf(bad ? "NTOS: persist verify FAIL\n" : "NTOS: persist verify ok\n");
        return;
    }
    bad += vfs_mkdir(0, "/disk/PTEST") != 0;
    bad += vfs_mkdir(0, "/disk/PTEST/Sub Dir") != 0;
    bad += put_file("/disk/PTEST/small.txt", 11, 100, NTOS_O_CREATE) != 0;
    bad += put_file("/disk/PTEST/Long File Name Test.dat", 12, 70000, NTOS_O_CREATE) != 0;
    bad += put_file("/disk/PTEST/Sub Dir/deep.bin", 13, 5000, NTOS_O_CREATE) != 0;
    bad += put_file("/disk/PTEST/old.tmp", 14, 3000, NTOS_O_CREATE) != 0;
    bad += vfs_rename(0, "/disk/PTEST/old.tmp", "/disk/PTEST/Renamed Name.tmp") != 0;
    bad += put_file("/disk/PTEST/gone.txt", 16, 777, NTOS_O_CREATE) != 0;
    bad += vfs_unlink(0, "/disk/PTEST/gone.txt") != 0;
    bad += put_file("/disk/PTEST/over.txt", 99, 5000, NTOS_O_CREATE) != 0;              /* long, then truncated + rewritten shorter */
    bad += put_file("/disk/PTEST/over.txt", 15, 40, NTOS_O_TRUNC) != 0;
    bad += put_file("/disk/PTEST/big.bin", 17, 300000, NTOS_O_CREATE) != 0;
    bad += put_file("/disk/PTEST/DONE.TXT", 1, 4, NTOS_O_CREATE) != 0;                  /* marker last */
    if (do_sync) vfs_sync();
    kprintf(bad ? "NTOS: persist write FAIL (%d)\n" : "NTOS: persist write ok\n", bad);
}

/* disktest=churn: keeps creating, rewriting, renaming and deleting files until the power is cut (qemutest kills QEMU) */
void diskfs_churn(void)
{
    vfs_mkdir(0, "/disk/CHURN");
    char a[64], b[64];
    for (uint32_t i = 0;; i++) {
        ksnprintf(a, sizeof a, "/disk/CHURN/file %u.dat", i % 7);
        ksnprintf(b, sizeof b, "/disk/CHURN/moved %u.tmp", i % 5);
        put_file(a, i + 1, (i * 7919u) % 41000, NTOS_O_CREATE | NTOS_O_TRUNC);
        if (i % 3 == 1) { vfs_unlink(0, b); vfs_rename(0, a, b); }
        if (i % 4 == 3) vfs_unlink(0, "/disk/CHURN/file 2.dat");
        kprintf("NTOS: churn %u\n", i);
    }
}

static int put_text(const char *path, const char *text)
{
    struct file *f;
    int r = vfs_open(0, path, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &f);
    if (r) return r;
    size_t n = strlen(text);
    r = file_write(f, text, n, 0) == (ssize_t)n ? 0 : -NTOS_EIO;
    file_unref(f);                                                           /* the close is what saves /config */
    return r;
}

/* disktest=config: through the real VFS paths (so the /config hooks fire), boot 1 saves settings, boot 2 finds them restored */
static int has_text(const char *path, const char *want)
{
    size_t n = 0;
    uint8_t *b = vfs_read_all(0, path, &n);
    int ok = b && n == strlen(want) && !memcmp(b, want, n);
    kfree(b);
    return ok;
}

void diskfs_config_test(void)
{
    struct ntos_stat st;
    int bad = 0;
    if (vfs_stat(0, "/config/marker.txt", &st) == 0) {                         /* boot 2: restored before any process started */
        bad += !has_text("/config/keyboard.conf", "fr\n");
        bad += !has_text("/config/sub/x.txt", "x");
        bad += !has_text("/config/new.txt", "renamed");
        bad += vfs_stat(0, "/config/old.txt", &st) == 0;
        bad += vfs_stat(0, "/config/tmp.txt", &st) == 0;
        bad += !has_text("/config/claude.conf", "key=SECRET\n");              /* the API key survives a restart too */
        bad += vfs_stat(0, "/disk/CONFIG/keyboard.conf.NEW", &st) == 0;      /* no temp files left behind */
        struct ntos_persist_status ps;
        persist_status(&ps);
        bad += ps.state != NTOS_PERSIST_OK;
        kprintf(bad ? "NTOS: config verify FAIL (%d)\n" : "NTOS: config verify ok\n", bad);
        return;
    }
    vfs_mkdir(0, "/config");
    vfs_mkdir(0, "/config/sub");
    bad += put_text("/config/keyboard.conf", "de\n");
    bad += put_text("/config/keyboard.conf", "fr\n");                         /* a rewrite replaces the saved copy */
    bad += put_text("/config/claude.conf", "key=SECRET\n");
    bad += put_text("/config/sub/x.txt", "x");
    bad += put_text("/config/tmp.txt", "temporary");
    bad += vfs_unlink(0, "/config/tmp.txt") != 0;
    bad += put_text("/config/old.txt", "renamed");
    bad += vfs_rename(0, "/config/old.txt", "/config/new.txt") != 0;
    bad += put_text("/config/marker.txt", "m");
    vfs_sync();                                                                 /* write-behind media: everything is on the disk before we say so */
    kprintf(bad ? "NTOS: config write FAIL (%d)\n" : "NTOS: config write ok\n", bad);
}

/* disktest=configq: /config saves still queued when the power goes. Boot 1 writes a marker straight to /disk, then 12 /config
 * files through the VFS (write-behind queues them) and reports; the test kills the VM at once. Boot 2 must find the volume
 * clean and every /config file either absent or complete. */
static void q_body(char *out, size_t cap, int i)
{
    size_t n = 100 + (size_t)i * 17 < cap ? 100 + (size_t)i * 17 : cap - 1;
    size_t k = (size_t)ksnprintf(out, cap, "q%02d:", i);
    for (; k < n; k++) out[k] = (char)('a' + (i + (int)k) % 26);
    out[n] = 0;
}

void diskfs_configq_test(void)
{
    struct ntos_stat st;
    char path[32], want[512];
    if (vfs_stat(0, "/disk/QSTART", &st) == 0) {                                 /* boot 2 */
        int bad = 0, restored = 0;
        for (int i = 0; i < 12; i++) {
            ksnprintf(path, sizeof path, "/config/q%02d", i);
            if (vfs_stat(0, path, &st)) continue;
            restored++;
            q_body(want, sizeof want, i);
            bad += !has_text(path, want);
        }
        struct ntos_persist_status ps;
        persist_status(&ps);
        bad += ps.state != NTOS_PERSIST_OK;
        kprintf(bad ? "NTOS: configq verify FAIL (%d)\n" : "NTOS: configq verify ok restored=%d\n", bad ? bad : restored);
        return;
    }
    int bad = put_text("/disk/QSTART", "go");
    vfs_sync();
    vfs_mkdir(0, "/config");
    for (int i = 0; i < 12; i++) {
        ksnprintf(path, sizeof path, "/config/q%02d", i);
        q_body(want, sizeof want, i);
        bad += put_text(path, want);
    }
    struct ntos_persist_status ps;
    persist_status(&ps);
    kprintf(bad ? "NTOS: configq write FAIL (%d)\n" : "NTOS: configq write ok pending=%u\n", bad ? bad : (int)ps.pending);
}

/* disktest=usbio: a scratch USB stick (any "usbN" that is not /disk): write + verify a pattern, then keep reading until it
 * disappears. The test unplugs it meanwhile and checks that nothing panics and the system stays up. */
static void usbio_fill(uint8_t *b, uint32_t lba, uint32_t n)
{
    for (uint32_t i = 0; i < n * 512; i++) b[i] = (uint8_t)(lba * 7 + i * 13 + (i >> 8));
}

static void usbio_thread(void *arg)             /* arg: device name prefix, "usb" (runs until unplugged) or "mmc" (write, verify, done) */
{
    const char *pre = arg;
    int usb = pre[0] == 'u';
    struct blkdev *dev = 0;
    for (int w = 0; w < 100 && !dev; w++) {                                     /* enumeration runs in the background */
        for (int i = 0; i < blk_count(); i++) {
            struct blkdev *b = blk_get(i);
            if (b && !strncmp(b->name, pre, 3) && (!boot_vol || boot_vol->dev != b)) dev = b;
        }
        if (!dev) sleep_ms(100);
    }
    if (!dev) { kprintf("NTOS: %sio FAIL no %s block device\n", pre, pre); return; }
    uint8_t *w = kmalloc(32768), *r = kmalloc(32768);
    if (!w || !r) { kprintf("NTOS: %sio FAIL no memory\n", pre); return; }
    int bad = 0;
    uint32_t total = 0;
    for (uint32_t lba = 0; lba + 64 <= 2048 && lba + 64 <= dev->nsect; lba += 64, total += 64) {
        usbio_fill(w, lba, 64);
        if (blk_write(dev, lba, 64, w)) { bad++; break; }
    }
    bad += blk_flush(dev) != 0;
    for (uint32_t lba = 0; lba < total; lba += 64) {
        usbio_fill(w, lba, 64);
        if (blk_read(dev, lba, 64, r) || memcmp(w, r, 32768)) { bad++; break; }
    }
    if (bad || !total) { kprintf("NTOS: %sio FAIL (%d)\n", pre, bad); return; }
    kprintf("NTOS: %sio ok %s %u sectors written and verified (%llu sectors on the device)\n", pre, dev->name, total, (unsigned long long)dev->nsect);
    if (!usb) { kfree(w); kfree(r); return; }
    uint32_t reads = 0;
    kprintf("NTOS: usbio running\n");
    while (blk_read(dev, (reads * 64) % total, 64, r) == 0) reads++;
    kprintf("NTOS: usbio ended after %u reads: I/O error, device gone\n", reads);
    kfree(w); kfree(r);
}

/* disktest=usbmulti: every USB block device that is not the boot volume (card-reader LUNs, 4K-sector sticks): an aligned write,
 * then an unaligned overwrite (read-modify-write on big-block media), then a read-back of the whole region against a model. */
static void usbmulti_thread(void *arg)
{
    (void)arg;
    sleep_ms(4000);                                                             /* enumeration runs in the background */
    uint8_t *w = kmalloc(64 * 512), *r = kmalloc(64 * 512), *o = kmalloc(11 * 512);
    int devs = 0, bad = 0;
    if (!w || !r || !o) { kprintf("NTOS: usbmulti FAIL no memory\n"); return; }
    for (int i = 0; i < blk_count(); i++) {
        struct blkdev *dev = blk_get(i);
        if (!dev || strncmp(dev->name, "usb", 3) || (boot_vol && boot_vol->dev == dev) || dev->nsect < 128) continue;
        usbio_fill(w, 0, 64);
        int e = blk_write(dev, 0, 64, w);
        usbio_fill(o, 1000, 11);
        e |= blk_write(dev, 5, 11, o);                                          /* unaligned: sectors 5..15 */
        memcpy(w + 5 * 512, o, 11 * 512);
        e |= blk_flush(dev);
        e |= blk_read(dev, 0, 64, r);
        if (e || memcmp(w, r, 64 * 512)) { kprintf("NTOS: usbmulti FAIL %s (%d)\n", dev->name, e); bad++; continue; }
        if (dev->nsect > 0x100000000ull) {                                      /* over 2 TB: READ/WRITE(16); a truncated LBA would alias low sectors */
            uint64_t hi = dev->nsect - 64, alias = hi & 0xFFFFFFFFull;
            uint8_t *before = kmalloc(64 * 512);
            usbio_fill(w, 77, 64);
            int e2 = !before || blk_read(dev, alias, 64, before);
            e2 |= blk_write(dev, hi, 64, w);
            e2 |= blk_flush(dev);
            e2 |= blk_read(dev, hi, 64, r);
            e2 |= memcmp(w, r, 64 * 512) != 0;
            if (!e2) e2 |= blk_read(dev, alias, 64, r) || memcmp(before, r, 64 * 512);   /* the low sectors must be untouched */
            kfree(before);
            if (e2) { kprintf("NTOS: usbmulti FAIL %s high sectors\n", dev->name); bad++; continue; }
            kprintf("NTOS: usbmulti ok %s beyond 2 TB (sector %llu)\n", dev->name, (unsigned long long)hi);
            usbio_fill(w, 0, 64);                                                   /* the model of sectors 0..63 again */
            memcpy(w + 5 * 512, o, 11 * 512);
        }
        uint8_t one[512];                                                       /* a single sector read at an odd place */
        if (blk_read(dev, 7, 1, one) || memcmp(one, w + 7 * 512, 512)) { kprintf("NTOS: usbmulti FAIL %s single sector\n", dev->name); bad++; continue; }
        kprintf("NTOS: usbmulti ok %s %llu sectors\n", dev->name, (unsigned long long)dev->nsect);
        devs++;
    }
    kprintf(bad ? "NTOS: usbmulti FAIL\n" : "NTOS: usbmulti done devices=%d\n", bad ? bad : devs);
    kfree(w); kfree(r); kfree(o);
}

/* disktest=blkbench [benchdev=<name>] [benchmb=<MiB>]: on the last virtio-blk / NVMe disk (a scratch disk, it is written!): write + read back
 * patterns of odd sizes (the completion path must not lose or reorder anything), then sequential reads for throughput and CPU use. */
static unsigned cmd_num(const char *key, unsigned def)
{
    const char *v = cmdline_get(key);
    if (!v || *v < '0' || *v > '9') return def;
    unsigned n = 0;
    while (*v >= '0' && *v <= '9') n = n * 10 + (unsigned)(*v++ - '0');
    return n;
}

static void blkbench_thread(void *arg)
{
    (void)arg;
    const char *want = cmdline_get("benchdev");
    size_t wlen = 0;
    while (want && want[wlen] && want[wlen] != ' ') wlen++;                  /* the value ends at a space (cmdline_get points into the whole line) */
    struct blkdev *b = 0;
    uint64_t tw = time_ms();
    for (;;) {                                                                  /* a named USB disk may still be probing: wait up to 8 s */
        for (int i = 0; i < blk_count(); i++) {
            struct blkdev *x = blk_get(i);
            if (x && (want ? !strncmp(x->name, want, wlen) && strlen(x->name) == wlen : (!strncmp(x->name, "vblk", 4) || !strncmp(x->name, "nvme", 4)))) b = x;
        }
        if (b || !want || time_ms() - tw > 8000) break;
        sleep_ms(50);
    }
    if (!b || b->ro) { kprintf("NTOS: blkbench FAIL no writable scratch disk\n"); return; }
    uint8_t *w = kmalloc(1100 * 512), *r = kmalloc(1100 * 512), *e = kmalloc(1100 * 512);
    if (!w || !r || !e) { kprintf("NTOS: blkbench FAIL memory\n"); return; }
    static const uint32_t sizes[] = { 1, 7, 128, 129, 1000, 256, 3, 8, 9 };
    int bad = 0;
    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {         /* odd starts and lengths: partial blocks on 4K devices, neighbours must survive */
        uint64_t base = 8192 + (uint64_t)i * 2048, lba = base + 3 + i;
        uint32_t head = 3 + i, total = head + sizes[i] + 5;
        pat(e, total * 512, 200 + i);
        pat(w, sizes[i] * 512, 100 + i);
        memset(r, 0, total * 512);
        int rc = blk_write(b, base, total, e);                              /* the margins */
        memcpy(e + (size_t)head * 512, w, sizes[i] * 512);
        rc = rc || blk_write(b, lba, sizes[i], w) || blk_flush(b) || blk_read(b, base, total, r) || memcmp(e, r, total * 512);
        if (rc) { kprintf("NTOS: blkbench FAIL verify %u sectors at +%u\n", sizes[i], head); bad = 1; }
    }
    kprintf("NTOS: blkbench %s verify %s\n", b->name, bad ? "FAIL" : "ok");
    uint64_t total = (uint64_t)cmd_num("benchmb", 128) * 2048;                    /* sectors */
    if (total > b->nsect) total = b->nsect;
    uint64_t i0[16], t0c[16];
    unsigned nc = g_ncpus_online < 16 ? g_ncpus_online : 16;
    for (unsigned k = 0; k < nc; k++) { i0[k] = g_cpus[k]->idle_ticks; t0c[k] = g_cpus[k]->ticks; }
    uint64_t t0 = time_ms();
    for (uint64_t lba = 0; lba < total && !bad; ) {
        uint32_t n = total - lba > 256 ? 256 : (uint32_t)(total - lba);
        if (blk_read(b, lba, n, r)) { kprintf("NTOS: blkbench FAIL read at %llu\n", (unsigned long long)lba); bad = 1; }
        lba += n;
    }
    uint64_t ms = time_ms() - t0 ? time_ms() - t0 : 1;
    uint64_t idle = 0, all = 0;
    unsigned busiest = 0;
    for (unsigned k = 0; k < nc; k++) {
        uint64_t di = g_cpus[k]->idle_ticks - i0[k], dt = g_cpus[k]->ticks - t0c[k];
        idle += di; all += dt;
        unsigned busy = dt ? (unsigned)(100 - di * 100 / dt) : 0;
        if (busy > busiest) busiest = busy;
    }
    kprintf("NTOS: blkbench %s read %llu MiB in %llu ms = %llu MiB/s, cpus idle %u%%, busiest cpu %u%% busy\n", b->name, (unsigned long long)(total / 2048),
            (unsigned long long)ms, (unsigned long long)(total / 2048 * 1000 / ms), all ? (unsigned)(idle * 100 / all) : 0, busiest);
    kprintf(bad ? "NTOS: blkbench FAIL\n" : "NTOS: blkbench ok\n");
}

void diskfs_blkbench_start(void) { thread_create("blkbench", blkbench_thread, 0); }

/* disktest=ahcihot: a second SATA disk (sata1, on ahci.1) is "unplugged" and "plugged in" again through the driver's hot-plug path
 * (QEMU's AHCI bus cannot hot-plug, so ahci_sim_plug makes the port read as empty): it must leave the block registry, come back as a
 * removable medium in the media table, and be readable; unplugged once more it must show as GONE. */
static struct blkdev *named_blk(const char *name)
{
    for (int i = 0; i < blk_count(); i++) { struct blkdev *b = blk_get(i); if (b && !strcmp(b->name, name)) return b; }
    return 0;
}

static int media_flags_of(const char *dev, uint32_t *flags)
{
    struct ntos_media_info mi[NTOS_MEDIA_MAX];
    int n = media_list(mi, NTOS_MEDIA_MAX), r = 0;
    for (int k = 0; k < n; k++) if (!strcmp(mi[k].dev, dev)) { *flags = mi[k].flags; r = 1; }          /* the newest entry */
    return r;
}

static void ahcihot_thread(void *arg)
{
    (void)arg;
    uint8_t *buf = kmalloc(512);
    uint32_t fl = 0;
    int bad = 0;
    if (!buf || !named_blk("sata1")) { kprintf("NTOS: ahcihot FAIL no sata1\n"); return; }
    sleep_ms(1000);
    for (int round = 0; round < 2; round++) {
        ahci_sim_plug(1, 0);
        for (int i = 0; i < 100 && named_blk("sata1"); i++) sleep_ms(100);
        int gone = named_blk("sata1") == 0;
        int listed = media_flags_of("sata1", &fl), flagged = listed && (fl & NTOS_MEDIA_GONE) != 0;
        kprintf("NTOS: ahcihot unplug %d: removed=%d media=%d gone=%d\n", round, gone, listed, flagged);
        bad += !gone || (round && !flagged);
        ahci_sim_plug(1, 1);
        struct blkdev *b = 0;
        for (int i = 0; i < 150 && !b; i++) { sleep_ms(100); b = named_blk("sata1"); }
        for (int i = 0; i < 50 && b && !(listed = media_flags_of("sata1", &fl) && !(fl & NTOS_MEDIA_GONE)); i++) sleep_ms(100);
        int rd = b ? blk_read(b, 0, 1, buf) : -1;
        kprintf("NTOS: ahcihot plug %d: blk=%d media=%d flags=%x read=%d removable=%d\n", round, b != 0, listed, (unsigned)fl, rd, b ? b->removable : -1);
        bad += !b || !listed || rd || !b->removable;
    }
    kprintf(bad ? "NTOS: ahcihot FAIL\n" : "NTOS: ahcihot ok\n");
}

void diskfs_ahcihot_start(void) { thread_create("ahcihot", ahcihot_thread, 0); }

/* disktest=usbhot: watches the USB block devices; every time one appears (a card inserted in a reader that stayed plugged in) it
 * reads the first 32 KiB and compares them with the pattern the test image holds. Runs until the power goes. */
static void usbhot_thread(void *arg)
{
    (void)arg;
    uint8_t *w = kmalloc(64 * 512), *r = kmalloc(64 * 512);
    struct blkdev *seen[4] = { 0, 0, 0, 0 };
    if (!w || !r) return;
    usbio_fill(w, 0, 64);
    for (;;) {
        sleep_ms(300);
        struct blkdev *now[4] = { 0, 0, 0, 0 };
        int n = 0;
        for (int i = 0; i < blk_count() && n < 4; i++) {
            struct blkdev *b = blk_get(i);
            if (b && !strncmp(b->name, "usb", 3) && !(boot_vol && boot_vol->dev == b)) now[n++] = b;
        }
        for (int k = 0; k < n; k++) {
            int known = 0;
            for (int j = 0; j < 4; j++) known |= seen[j] == now[k];
            if (known) continue;
            if (blk_read(now[k], 0, 64, r) || memcmp(w, r, 64 * 512)) kprintf("NTOS: usbhot FAIL %s\n", now[k]->name);
            else kprintf("NTOS: usbhot ok %s %llu sectors\n", now[k]->name, (unsigned long long)now[k]->nsect);
        }
        for (int j = 0; j < 4; j++) seen[j] = now[j];
    }
}

/* disktest=usbmedia: sticks plugged in at runtime appear at /usb with a readable HELLO.TXT. The first one is ejected from here
 * (SYS_MEDIA_EJECT's path: /usb must go and stay gone), later ones must vanish from /usb when they are unplugged. */
static int usbmedia_present(char *out, size_t n)
{
    struct file *f;
    if (vfs_open(0, "/usb/HELLO.TXT", NTOS_O_READ, &f)) return 0;
    ssize_t r = file_read(f, out, n - 1, 0);
    file_unref(f);
    if (r < 0) return 0;
    out[r] = 0;
    return 1;
}

/* usbfs: write through the VFS to the stick (create, a write that grows a file over several clusters, rename, delete, mkdir), flush.
 * The host side then runs fatcheck strict on the image. */
static int usbfs_put(const char *path, int flags, const uint8_t *src, size_t n)
{
    struct file *f;
    int e = vfs_open(0, path, flags, &f);
    if (e) return e;
    ssize_t w = n ? file_write(f, src, n, 0) : 0;
    file_unref(f);
    return w < 0 ? (int)w : (n && (size_t)w != n) ? -1 : 0;
}

static void usbfs_ops(void)
{
    static uint8_t pat[6000];
    for (size_t i = 0; i < sizeof pat; i++) pat[i] = (uint8_t)('A' + (i * 7 + i / 251) % 26);
    int bad = 0, e;
    if ((e = vfs_mkdir(0, "/usb/SUB"))) { kprintf("NTOS: usbfs mkdir %d\n", e); bad++; }
    if ((e = usbfs_put("/usb/SUB/A.TXT", NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, pat, 5000))) { kprintf("NTOS: usbfs create %d\n", e); bad++; }
    if ((e = usbfs_put("/usb/B.TXT", NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, pat, 100))) { kprintf("NTOS: usbfs create2 %d\n", e); bad++; }
    for (int k = 0; k < 5; k++)                                         /* append: the file grows to 100 + 5 * 6000 bytes across clusters */
        if ((e = usbfs_put("/usb/B.TXT", NTOS_O_WRITE | NTOS_O_APPEND, pat, sizeof pat))) { kprintf("NTOS: usbfs grow %d\n", e); bad++; break; }
    if ((e = vfs_rename(0, "/usb/B.TXT", "/usb/SUB/MOVED.TXT"))) { kprintf("NTOS: usbfs rename %d\n", e); bad++; }
    if ((e = usbfs_put("/usb/GONE.TXT", NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, pat, 3000))) { kprintf("NTOS: usbfs create3 %d\n", e); bad++; }
    if ((e = vfs_unlink(0, "/usb/GONE.TXT"))) { kprintf("NTOS: usbfs unlink %d\n", e); bad++; }
    vfs_sync();
    e = media_eject("/usb", 0);                                          /* unmount: everything flushed */
    kprintf("NTOS: usbfs %s eject=%d\n", bad ? "FAIL" : "done", e);
}

static void usbmedia_thread(void *arg)
{
    (void)arg;
    char buf[64];
    int round = 0;
    for (;;) {
        sleep_ms(200);
        if (!usbmedia_present(buf, sizeof buf)) continue;
        kprintf("NTOS: usbmedia ok %d '%s'\n", ++round, buf);
        if (round == 1 && cmdline_has("usbfs")) usbfs_ops();
        if (round == 1) {
            struct file *hold;
            int bz = vfs_open(0, "/usb/HELLO.TXT", NTOS_O_READ, &hold) == 0 ? media_eject("/usb", 0) : 1;   /* a file is open: refused, nothing changes */
            kprintf("NTOS: usbmedia busy %d still=%d\n", bz, usbmedia_present(buf, sizeof buf));
            if (bz != 1) file_unref(hold);
            int r = media_eject("/usb", 0);
            kprintf("NTOS: usbmedia eject %d\n", r);
            sleep_ms(3000);                                           /* quiet: the stick stays plugged in, must not come back */
            kprintf(usbmedia_present(buf, sizeof buf) ? "NTOS: usbmedia FAIL remounted after eject\n" : "NTOS: usbmedia quiet\n");
            continue;
        }
        while (usbmedia_present(buf, sizeof buf)) sleep_ms(200);
        kprintf("NTOS: usbmedia gone %d\n", round);
    }
}

void diskfs_usbmedia_start(void) { thread_create("usbmedia", usbmedia_thread, 0); }
/* disktest=floppy: a data floppy appears at /floppy (HELLO.TXT readable). When the boot floppy was swapped for it, a /config save made
 * meanwhile must stay queued (never land on the add-on disk) and reach /disk once the boot floppy is back. */
static void floppy_test_thread(void *arg)
{
    (void)arg;
    char buf[64];
    int round = 0, was_away = 0, shown = 0;
    if (cmdline_has("floppyburst")) {                     /* a pile of saves: the swap lands in the middle of the queue */
        for (int i = 0; i < 8; i++) {
            char nm[40];
            struct file *w;
            ksnprintf(nm, sizeof nm, "/config/burst%d.txt", i);
            if (vfs_open(0, nm, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &w) == 0) { file_write(w, "burst-data", 10, 0); file_unref(w); }
        }
        if (cmdline_has("homesave"))                      /* and /home files in the same queue */
            for (int i = 0; i < 4; i++) {
                char nm[40];
                ksnprintf(nm, sizeof nm, "/home/hburst%d.txt", i);
                put_file(nm, 70 + (uint32_t)i, 3000, NTOS_O_CREATE | NTOS_O_TRUNC);
            }
    }
    for (;;) {
        sleep_ms(250);
        struct file *f;
        int have = 0;
        if (vfs_open(0, "/floppy/HELLO.TXT", NTOS_O_READ, &f) == 0) {
            ssize_t r = file_read(f, buf, sizeof buf - 1, 0);
            file_unref(f);
            if (r > 0) { buf[r] = 0; have = 1; }
        }
        if (have && !shown) {
            shown = 1;
            kprintf("NTOS: floppytest ok %d '%s'\n", ++round, buf);
            if (cmdline_has("floppyrw")) {                    /* a writable /floppy: write a file and flush it */
                struct file *w;
                int e = vfs_open(0, "/floppy/WROTE.TXT", NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &w);
                if (!e) { file_write(w, "written-by-ntos", 15, 0); file_unref(w); vfs_sync(); }
                kprintf("NTOS: floppytest wrote %d\n", e);
            } else if (!diskfs_boot_away()) {                 /* read-only by default */
                struct file *w;
                int e = vfs_open(0, "/floppy/WROTE.TXT", NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &w);
                if (!e) file_unref(w);
                kprintf("NTOS: floppytest readonly=%d\n", e != 0);
            }
            if (diskfs_boot_away()) {
                struct file *w;
                if (vfs_open(0, "/config/swap.txt", NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &w) == 0) {
                    file_write(w, "saved-while-away", 16, 0);
                    file_unref(w);
                }
                sleep_ms(3000);
                struct ntos_persist_status ps;
                persist_status(&ps);
                struct ntos_stat st;
                kprintf("NTOS: floppytest away pending=%u addon-clean=%d\n", ps.pending, vfs_stat(0, "/floppy/CONFIG", &st) != 0);
                was_away = 1;
            }
        }
        if (!have && shown) { shown = 0; kprintf("NTOS: floppytest gone\n"); }
        if (was_away && !diskfs_boot_away()) {
            struct ntos_persist_status ps;
            struct ntos_stat st;
            for (int i = 0; i < 240; i++) { persist_status(&ps); if (!ps.pending) break; sleep_ms(500); }
            int there = vfs_stat(0, "/disk/CONFIG/SWAP.TXT", &st) == 0, burst = 0;
            if (cmdline_has("floppyburst"))
                for (int i = 0; i < 8; i++) {
                    char nm[48];
                    ksnprintf(nm, sizeof nm, "/disk/CONFIG/BURST%d.TXT", i);
                    burst += vfs_stat(0, nm, &st) == 0;
                }
            kprintf("NTOS: floppytest burst=%d\n", burst);
            if (cmdline_has("homesave")) {
                int hb = 0;
                for (int i = 0; i < 4; i++) {
                    char nm[48];
                    ksnprintf(nm, sizeof nm, "/disk/HOME/hburst%d.txt", i);
                    hb += expect_file(nm, 70 + (uint32_t)i, 3000) == 0;
                }
                kprintf("NTOS: floppytest hburst=%d\n", hb);
            }
            kprintf("NTOS: floppytest %s pending=%u\n", there && !ps.pending && (burst == 8 || !cmdline_has("floppyburst")) ? "restored" : "FAIL not saved", ps.pending);
            was_away = 0;
        }
    }
}

void diskfs_floppytest_start(void) { thread_create("floppytest", floppy_test_thread, 0); }

/* disktest=home / homefull (boot with "homesave", homefull also "homecap=300"): boot 1 fills /home and waits until it is on the disk, boot 2
 * (the power was cut in between) waits for the restore and checks the tree. homefull: the third file does not fit under the cap. */
static int home_wait(int want_idle, int secs)
{
    struct ntos_persist_status ps;
    for (int i = 0; i < secs * 2; i++) {
        persist_status(&ps);
        if (ps.home_state != NTOS_HOME_RESTORING && (!want_idle || ps.pending == 0)) return 1;
        sleep_ms(500);
    }
    return 0;
}

static void home_test_thread(void *arg)
{
    int full = (int)(uintptr_t)arg, bad = 0;
    struct ntos_stat st;
    struct ntos_persist_status ps;
    if (full == 3 && vfs_stat(0, "/disk/HOME/DONE.TXT", &st) == 0) {      /* boot 2 of homedel: delete a name the (slowed) restore has not reached yet */
        bad += put_file("/home/f5.txt", 99, 50, NTOS_O_CREATE) != 0;     /* same name as a saved file: the restore skips it, ... */
        bad += vfs_unlink(0, "/home/f5.txt") != 0;                       /* ... and must not bring the saved one back after this */
        if (!home_wait(1, 300)) bad++;
        if (vfs_stat(0, "/home/f5.txt", &st) == 0) { kprintf("NTOS: home FAIL a name deleted during the restore came back\n"); bad++; }
        if (vfs_stat(0, "/disk/HOME/F5.TXT", &st) == 0) { kprintf("NTOS: home FAIL the saved copy was not removed\n"); bad++; }
        for (int i = 0; i < 5; i++) {
            char nm[32];
            ksnprintf(nm, sizeof nm, "/home/f%d.txt", i);
            bad += expect_file(nm, 60 + (uint32_t)i, 200);
        }
        kprintf(bad ? "NTOS: home verify FAIL\n" : "NTOS: home verify ok\n");
        return;
    }
    if (full == 3) {                                                    /* boot 1 of homedel */
        for (int i = 0; i < 6; i++) {
            char nm[32];
            ksnprintf(nm, sizeof nm, "/home/f%d.txt", i);
            bad += put_file(nm, 60 + (uint32_t)i, 200, NTOS_O_CREATE) != 0;
        }
        bad += put_file("/home/DONE.TXT", 1, 4, NTOS_O_CREATE) != 0;
        int idle = home_wait(1, 300);
        if (bad || !idle) kprintf("NTOS: home write FAIL (%d)\n", bad);
        else kprintf("NTOS: home write ok pending=0 files=6\n");
        return;
    }
    if (!home_wait(0, 300)) { kprintf("NTOS: home FAIL restore did not finish\n"); return; }
    if (vfs_stat(0, "/home/DONE.TXT", &st) == 0) {                    /* second boot */
        if (!full) {
            bad += expect_file("/home/small.txt", 21, 100);
            bad += expect_file("/home/Long Name.dat", 22, 70000);
            bad += expect_file("/home/Docs/Sub Dir/deep.bin", 23, 5000);
            bad += expect_file("/home/Renamed.tmp", 24, 3000);
            bad += expect_file("/home/over.txt", 25, 40);
            bad += expect_file("/home/big.bin", 27, 120000);
            if (vfs_stat(0, "/home/gone.txt", &st) == 0) { kprintf("NTOS: home FAIL deleted file is back\n"); bad++; }
            if (vfs_stat(0, "/home/old.tmp", &st) == 0) { kprintf("NTOS: home FAIL renamed file kept its old name\n"); bad++; }
        } else if (full == 2) {                                           /* disk space ran out (no cap): what was saved is intact, /config survived */
            int saved = 0;
            for (int i = 0; i < 4; i++) {
                char nm[32];
                ksnprintf(nm, sizeof nm, "/home/e%d.bin", i);
                if (vfs_stat(0, nm, &st) == 0) { saved++; bad += expect_file(nm, 41 + (uint32_t)i, 250 * 1024); }
            }
            if (saved < 1 || saved > 3) { kprintf("NTOS: home FAIL %d of 4 big files saved\n", saved); bad++; }
            bad += expect_file("/config/homefull.txt", 7, 16);
        } else {
            bad += expect_file("/home/a.bin", 31, 100 * 1024);
            bad += expect_file("/home/b.bin", 32, 100 * 1024);
            if (vfs_stat(0, "/home/c.bin", &st) == 0) { kprintf("NTOS: home FAIL the file that did not fit is there\n"); bad++; }
            bad += expect_file("/config/homefull.txt", 7, 16);               /* the /config save made while /home was full survived */
        }
        persist_status(&ps);
        kprintf(bad ? "NTOS: home verify FAIL\n" : "NTOS: home verify ok files=%u\n", ps.home_files);
        return;
    }
    if (!full) {
        bad += vfs_mkdir(0, "/home/Docs") != 0;
        bad += vfs_mkdir(0, "/home/Docs/Sub Dir") != 0;
        bad += put_file("/home/small.txt", 21, 100, NTOS_O_CREATE) != 0;
        bad += put_file("/home/Long Name.dat", 22, 70000, NTOS_O_CREATE) != 0;
        bad += put_file("/home/Docs/Sub Dir/deep.bin", 23, 5000, NTOS_O_CREATE) != 0;
        bad += put_file("/home/old.tmp", 24, 3000, NTOS_O_CREATE) != 0;
        bad += vfs_rename(0, "/home/old.tmp", "/home/Renamed.tmp") != 0;
        bad += put_file("/home/gone.txt", 26, 777, NTOS_O_CREATE) != 0;
        bad += vfs_unlink(0, "/home/gone.txt") != 0;
        bad += put_file("/home/over.txt", 99, 5000, NTOS_O_CREATE) != 0;
        bad += put_file("/home/over.txt", 25, 40, NTOS_O_TRUNC) != 0;
        bad += put_file("/home/big.bin", 27, 120000, NTOS_O_CREATE) != 0;
        bad += put_file("/home/DONE.TXT", 1, 4, NTOS_O_CREATE) != 0;
    } else if (full == 2) {
        for (int i = 0; i < 4; i++) {
            char nm[32];
            ksnprintf(nm, sizeof nm, "/home/e%d.bin", i);
            bad += put_file(nm, 41 + (uint32_t)i, 250 * 1024, NTOS_O_CREATE) != 0;     /* 4 x 250 KiB do not fit the ~840 KB free */
        }
        bad += put_file("/home/DONE.TXT", 1, 4, NTOS_O_CREATE) != 0;
        bad += put_file("/config/homefull.txt", 7, 16, NTOS_O_CREATE) != 0;
    } else {
        bad += put_file("/home/a.bin", 31, 100 * 1024, NTOS_O_CREATE) != 0;
        bad += put_file("/home/b.bin", 32, 100 * 1024, NTOS_O_CREATE) != 0;
        bad += put_file("/home/c.bin", 33, 200 * 1024, NTOS_O_CREATE) != 0;      /* over the 300 KiB cap */
        bad += put_file("/home/DONE.TXT", 1, 4, NTOS_O_CREATE) != 0;
        bad += put_file("/config/homefull.txt", 7, 16, NTOS_O_CREATE) != 0;        /* /config still saves */
    }
    int idle = home_wait(1, 800);
    persist_status(&ps);
    if (full && ps.home_state != NTOS_HOME_FULL) { kprintf("NTOS: home FAIL state %u, want FULL\n", ps.home_state); bad++; }
    if (!full && ps.home_state != NTOS_HOME_ON) { kprintf("NTOS: home FAIL state %u, want ON\n", ps.home_state); bad++; }
    if (bad || !idle) kprintf("NTOS: home write FAIL (%d)\n", bad);
    else kprintf("NTOS: home write ok pending=0 files=%u\n", ps.home_files);
}

void diskfs_home_test(int full) { thread_create("hometest", home_test_thread, (void *)(uintptr_t)full); }

/* disktest=bootback: the boot disk (a USB stick) is pulled and plugged in again; saves made meanwhile must wait and then land on it */
static void bootback_thread(void *arg)
{
    (void)arg;
    struct ntos_persist_status ps;
    int bad = 0, home = cmdline_has("homesave");
    bad += put_file("/config/back1.txt", 51, 64, NTOS_O_CREATE | NTOS_O_TRUNC) != 0;
    if (home) bad += put_file("/home/back1.dat", 52, 20000, NTOS_O_CREATE | NTOS_O_TRUNC) != 0;
    for (int i = 0; i < 240; i++) { persist_status(&ps); if (!ps.pending) break; sleep_ms(500); }
    kprintf("NTOS: bootback ready pending=%u\n", ps.pending);
    if (cmdline_has("bootejt")) {                         /* "Safely remove" the NTOS disk with saves queued: BUSY, then EJECTED, saves wait */
        struct file *hold = 0;
        for (int i = 0; i < 6; i++) {
            char nm[40];
            ksnprintf(nm, sizeof nm, "/config/eject%d.txt", i);
            bad += put_file(nm, 60 + (uint32_t)i, 2000, NTOS_O_CREATE | NTOS_O_TRUNC) != 0;
        }
        if (home) bad += put_file("/home/eject.dat", 66, 40000, NTOS_O_CREATE | NTOS_O_TRUNC) != 0;
        if (cmdline_has("ejcancel") || cmdline_has("ejtimeout")) {      /* an eject that is cancelled / gives up: /disk stays, saves go on, a later eject works */
            int rr = media_eject("/disk", 0), rc = -99, busy = 1, mounted = 0, away;
            if (cmdline_has("ejcancel")) { sleep_ms(300); rc = media_eject("/disk", NTOS_MEDIA_EJECT_CANCEL); }
            for (int i = 0; i < 300 && busy; i++) {
                struct ntos_media_info mi[NTOS_MEDIA_MAX];
                int n = media_list(mi, NTOS_MEDIA_MAX);
                busy = 0;
                for (int k = 0; k < n; k++) if (mi[k].flags & NTOS_MEDIA_BOOT) { busy = (mi[k].flags & NTOS_MEDIA_BUSY) != 0; mounted = (mi[k].flags & NTOS_MEDIA_MOUNTED) != 0; }
                sleep_ms(100);
            }
            away = diskfs_boot_away();
            int again = media_eject("/disk", NTOS_MEDIA_EJECT_CANCEL);
            kprintf("NTOS: bootback ejfail r=%d cancel=%d busy=%d mounted=%d away=%d again=%d\n", rr, rc, busy, mounted, away, again);
            bad += put_file("/config/afterfail.txt", 68, 500, NTOS_O_CREATE | NTOS_O_TRUNC) != 0;
            for (int i = 0; i < 300; i++) { persist_status(&ps); if (!ps.pending) break; sleep_ms(100); }
            bad += expect_file("/disk/CONFIG/AFTERFAIL.TXT", 68, 500);                      /* saving still works after the failed eject */
            kprintf("NTOS: bootback afterfail %s\n", bad ? "FAIL" : "ok");
        }
        int r0 = vfs_open(0, "/disk/NTOS.SYS", NTOS_O_READ, &hold) == 0 ? media_eject("/disk", 0) : 1;
        if (hold) file_unref(hold);
        kprintf("NTOS: bootback eject-open %d\n", r0);                 /* -16 = refused while a file on /disk is open */
        int r = media_eject("/disk", 0), busy = 0, listed = 0, boot = 0;
        unsigned pfirst = ~0u, plast = 0, pup = 0;                         /* "Saving N files": N must start > 0 and only go down while ejecting */
        for (int i = 0; i < 2400 && !diskfs_boot_away(); i++) {
            struct ntos_media_info mi[NTOS_MEDIA_MAX];
            persist_status(&ps);
            if (pfirst == ~0u) pfirst = ps.pending; else if (ps.pending > plast) pup++;
            plast = ps.pending;
            int n = media_list(mi, NTOS_MEDIA_MAX);
            for (int k = 0; k < n; k++) if (mi[k].flags & NTOS_MEDIA_BOOT) { listed = 1; boot = 1; busy |= (mi[k].flags & NTOS_MEDIA_BUSY) != 0; }
            if (i == 0) { int r2 = media_eject("/disk", 0); kprintf("NTOS: bootback eject-again %d\n", r2); }
            sleep_ms(50);
        }
        persist_status(&ps);
        kprintf("NTOS: bootback pending first=%u rises=%u end=%u\n", pfirst, pup, ps.pending);
        kprintf("NTOS: bootback ejected r=%d listed=%d busy=%d state=%u\n", r, listed & boot, busy, ps.state);
    }
    while (!diskfs_boot_away()) sleep_ms(100);
    kprintf("NTOS: bootback away\n");
    bad += put_file("/config/back2.txt", 53, 64, NTOS_O_CREATE | NTOS_O_TRUNC) != 0;
    if (home) bad += put_file("/home/back2.dat", 54, 30000, NTOS_O_CREATE | NTOS_O_TRUNC) != 0;
    sleep_ms(2500);
    persist_status(&ps);
    kprintf("NTOS: bootback queued pending=%u state=%u\n", ps.pending, ps.state);
    while (diskfs_boot_away()) sleep_ms(200);
    for (int i = 0; i < 240; i++) { persist_status(&ps); if (!ps.pending) break; sleep_ms(500); }
    bad += expect_file("/disk/CONFIG/BACK2.TXT", 53, 64);
    if (home) bad += expect_file("/disk/HOME/back2.dat", 54, 30000);
    if (bad || ps.pending) kprintf("NTOS: bootback FAIL (%d) pending=%u\n", bad, ps.pending);
    else kprintf("NTOS: bootback restored ok\n");
}

void diskfs_bootback_start(void) { thread_create("bootback", bootback_thread, 0); }

void diskfs_usbhot_start(void) { thread_create("usbhot", usbhot_thread, 0); }
void diskfs_usbmulti_start(void) { thread_create("usbmulti", usbmulti_thread, 0); }
void diskfs_usbio_start(void) { thread_create("usbio", usbio_thread, "usb"); }
void diskfs_mmcio_start(void) { thread_create("mmcio", usbio_thread, "mmc"); }

/* ---- CD/DVD: an ISO 9660 disc is mounted read-only at /cdrom (/cdrom2, ... for further drives); discs come and go while the system runs ---- */
static int cd_mount(struct blkdev *dev, char *mnt, size_t msz, char *label, size_t lsz, int *ro)
{
    if (dev->nomedia || !dev->nsect || blk_pin(dev)) return -1;
    struct diskvol *dv = kzalloc(sizeof *dv);
    if (!dv) { blk_unpin(dev); return -1; }
    dv->mx = (struct mutex)MUTEX_INIT;
    dv->iso = 1;
    struct iso_io io = { dev, io_read, io_alloc, io_free };
    int r = iso_mount(&dv->isov, &io, 0, dev->nsect);
    if (r) { kprintf("NTOS: disk: %s: the disc is not an ISO 9660 volume (%d)\n", dev->name, r); kfree(dv); blk_unpin(dev); return -1; }
    mutex_lock(&rv_mx);
    int slot = -1;
    for (int i = 0; i < MAX_RVOLS && slot < 0; i++) if (!rvols[i]) slot = i;
    struct vnode *root = 0;
    if (slot >= 0) {
        for (int k = 1; k <= 4 && !root; k++) {
            char name[8] = "cdrom";
            if (k > 1) { name[5] = (char)('0' + k); name[6] = 0; }
            root = vfs_disk_mount(name, dv, NTOS_FS_RO);
            if (root) strncpy(dv->mnt, name, sizeof dv->mnt - 1);
        }
    }
    if (root) { dv->dev = dev; rvols[slot] = dv; }
    mutex_unlock(&rv_mx);
    if (!root) { kfree(dv); blk_unpin(dev); return -1; }
    root->fcl = dv->isov.root_extent;                    /* the root directory's extent and length */
    root->size = dv->isov.root_size;
    strncpy(mnt, dv->mnt, msz - 1); mnt[msz - 1] = 0;
    strncpy(label, dv->isov.label, lsz - 1); label[lsz - 1] = 0;
    *ro = 1;
    kprintf("NTOS: disk: /%s = %s ISO9660 label='%s' %u MiB\n", dv->mnt, dev->name, dv->isov.label, dv->isov.blocks / 512);
    struct iso_boot ib;
    if (iso_boot_info(&dv->isov, &ib) == 0)                  /* El Torito: information only, nothing is booted from the disc */
        for (int k = 0; k < ib.count; k++)
            kprintf("NTOS: disk: /%s is bootable (El Torito): %s, %s, image at block %u, %u sectors\n", dv->mnt, ib.e[k].platform == 0xEF ? "UEFI" : ib.e[k].platform == 0 ? "BIOS" : "other",
                    ib.e[k].media == ISO_BOOT_NOEMU ? "no emulation" : ib.e[k].media == ISO_BOOT_HD ? "hard disk" : "floppy", ib.e[k].image_block, ib.e[k].sectors);
    return 0;
}

/* Once a second while a drive has no disc, every other second while one is in: poll_media of each optical drive. A disc that appears is
 * mounted (media_inserted: /cdrom, NTOS_MEDIA_INSERTED), one that goes is unmounted first (media_removed: REMOVED). A swap is both. */
static void cd_poller(void *arg)
{
    (void)arg;
    for (unsigned tick = 0;; tick++) {
        sleep_ms(1000);
        for (int i = 0; i < blk_count(); i++) {
            struct blkdev *b = blk_get(i);
            if (!b || !b->optical || !b->poll_media) continue;
            if (!b->nomedia && (tick & 1)) continue;
            int r = blk_poll_media(b);
            if (r == 3) {                                                       /* the drive's eject button */
                int e = media_eject_dev(b);
                kprintf("NTOS: media: %s eject button: %s\n", b->name, e ? "refused (a file is open)" : "ejected");
                continue;
            }
            if (r == 2) { media_removed(b); r = blk_poll_media(b); }
            if (r == 1) media_inserted(b);
        }
    }
}

void diskfs_cdpoll_start(void) { thread_create("cd-poll", cd_poller, 0); }

/* disktest=cdchange: tools/qemutest.py puts discs in and takes them out; each disc has /cdrom/id.txt. One line per change. */
static void cdchange_thread(void *arg)
{
    (void)arg;
    char last[40] = "";
    kprintf("NTOS: cdchange start\n");
    for (int i = 0; i < 1500; i++) {
        size_t n = 0;
        uint8_t *b = vfs_read_all(0, "/cdrom/id.txt", &n);
        char cur[40] = "";
        if (b) { for (size_t k = 0; k < n && k < sizeof cur - 1 && b[k] >= ' '; k++) cur[k] = (char)b[k]; kfree(b); }
        if (strcmp(cur, last)) {
            if (cur[0]) kprintf("NTOS: cdchange disc %s\n", cur);
            else kprintf("NTOS: cdchange gone\n");
            strcpy(last, cur);
        }
        sleep_ms(100);
    }
    kprintf("NTOS: cdchange end\n");
}

void diskfs_cdchange_start(void) { thread_create("cdchange", cdchange_thread, 0); }
