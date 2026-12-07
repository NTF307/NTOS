/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* FAT12/16/32 volume access. Portable: only needs lib/ string functions and the I/O hooks below,
 * so it is built in the kernel and (host/test_fat.c) on Windows against Python-made images.
 * 512-byte sectors only. Every on-disk number is bounds-checked and every chain walk is limited
 * to the cluster count, so a corrupt volume yields errors, never a hang or an out-of-range access. */
#ifndef NTOS_FAT_H
#define NTOS_FAT_H

#include <stddef.h>
#include <stdint.h>

#define FAT_NAME_MAX 255              /* UTF-8 bytes of a long name (without the NUL) */
#define FAT_CACHE_SECTORS 32

/* errors (negative returns) */
#define FAT_EIO      (-1)
#define FAT_EINVAL   (-2)             /* not a FAT volume / bad argument */
#define FAT_ECORRUPT (-3)             /* chain loop, bad cluster number, ... */
#define FAT_ENOMEM   (-4)
#define FAT_ENOSPC   (-5)             /* volume (or fixed root directory) full */
#define FAT_EEXIST   (-6)
#define FAT_ENOTEMPTY (-7)
#define FAT_ENAME    (-8)             /* name not representable (bad characters, too long) */
#define FAT_ERO      (-9)             /* read-only volume */
#define FAT_EEND     (-10)            /* internal: past the end of a directory chain */

struct fat_io {
    void *ctx;
    int  (*read)(void *ctx, uint64_t lba, uint32_t n, void *buf);          /* 0 = ok */
    int  (*write)(void *ctx, uint64_t lba, uint32_t n, const void *buf);   /* NULL = read-only device */
    void *(*alloc)(size_t n);
    void (*release)(void *p);
    int  (*flush)(void *ctx);                                              /* device write barrier, may be NULL */
    uint64_t (*now)(void);                                                 /* unix seconds, may be NULL */
};

struct fat_dirent {
    char     name[FAT_NAME_MAX + 1];  /* UTF-8; characters outside the BMP / the OEM page become '?' */
    uint8_t  attr;                    /* FAT_ATTR_* */
    uint32_t cluster;                 /* first cluster, 0 = empty file */
    uint32_t size;
    uint64_t mtime;                   /* unix seconds, 0 if the stamp is invalid */
    uint32_t dir;                     /* first cluster of the containing directory, 0 = root */
    uint32_t eidx;                    /* index of the short entry in that directory (stable until renamed) */
    uint8_t  nlfn;                    /* long-name entries directly before it */
};

/* Identifies an existing file/directory for the write calls (fill with fat_ref_of). */
struct fat_ref {
    uint32_t dir, eidx, first, size;
    uint8_t  nlfn, attr;
};
static inline struct fat_ref fat_ref_of(const struct fat_dirent *e)
{ struct fat_ref r = { e->dir, e->eidx, e->cluster, e->size, e->nlfn, e->attr }; return r; }
#define FAT_ATTR_RO  0x01
#define FAT_ATTR_HID 0x02
#define FAT_ATTR_SYS 0x04
#define FAT_ATTR_DIR 0x10

struct fat_vol {
    struct fat_io io;
    uint64_t base;                    /* first sector of the volume on the device */
    uint8_t  type;                    /* 12, 16 or 32 */
    uint8_t  spc;                     /* sectors per cluster */
    uint8_t  nfats;
    uint8_t  ro;                      /* volume or device is read-only */
    uint32_t reserved, fat_sectors, root_sectors, root_entries;
    uint32_t root_cluster;            /* FAT32 */
    uint32_t data_start;              /* sector (volume-relative) of cluster 2 */
    uint32_t nclusters;               /* data clusters; valid cluster numbers are 2 .. nclusters+1 */
    uint32_t serial;
    char     label[12];               /* 11 chars from the BPB, trailing spaces trimmed */
    uint32_t free_clusters;           /* 0xFFFFFFFF = unknown */
    /* sector cache + a one-entry chain position hint (sequential reads stay O(1) per cluster) */
    uint64_t ctag[FAT_CACHE_SECTORS];
    uint8_t  cdirty[FAT_CACHE_SECTORS];   /* 0 clean, else 1 + FAT_K_* */
    uint32_t next_free;               /* allocation hint */
    int      evict_err;               /* a write failed while a dirty sector was evicted; reported by the next commit */
    uint32_t fsinfo;                  /* FAT32 FSInfo sector (volume-relative), 0 = none */
    uint8_t  marked_dirty;            /* "volume not cleanly unmounted" bit set on disk */
    uint8_t *cdata;                   /* FAT_CACHE_SECTORS * 512 */
    uint32_t hint_first, hint_idx, hint_cl;
    uint32_t lost_freed;              /* clusters the mount-time sweep freed (allocated but reachable from no entry) */
    uint32_t fat2_fixed;              /* sectors of the second FAT copy that were different and were rewritten from copy 1 at mount */
    uint32_t sweep_zero;              /* files of size 0 that still own a cluster chain (kept; the sweep counts them) */
    int8_t   sweep_err;               /* negative FAT_E*: the sweep was abandoned (nothing freed after the problem) */
};

/* base/nsect: where the volume sits on the device (nsect bounds the BPB's own sector count). */
int  fat_mount(struct fat_vol *v, const struct fat_io *io, uint64_t base, uint64_t nsect);
void fat_unmount(struct fat_vol *v);

/* Calls cb for every entry of the directory starting at `dir` (0 = root), skipping ".", ".." and
 * the volume label. cb returns nonzero to stop; that value is returned. 0 = whole directory seen. */
int  fat_list(struct fat_vol *v, uint32_t dir, int (*cb)(void *arg, const struct fat_dirent *e), void *arg);

/* Reads up to n bytes at off from the file whose chain starts at `first` and whose size is `size`;
 * returns the byte count (0 at/after the end) or a negative FAT_E*. */
int  fat_read(struct fat_vol *v, uint32_t first, uint32_t size, uint64_t off, void *buf, size_t n);

/* ---- writing (all calls return 0/bytes or a negative FAT_E*; each commits before it returns:
 * data, then FAT (copy 1 then copy 2), then directory entries, with device barriers between). ---- */
int  fat_create(struct fat_vol *v, uint32_t dir, const char *name, int is_dir, struct fat_ref *out);
int  fat_write(struct fat_vol *v, struct fat_ref *f, uint64_t off, const void *buf, size_t n);
int  fat_truncate(struct fat_vol *v, struct fat_ref *f, uint64_t size);
int  fat_remove(struct fat_vol *v, const struct fat_ref *f);          /* file, or an empty directory */
int  fat_rename(struct fat_vol *v, struct fat_ref *f, uint32_t newdir, const char *newname);
/* Frees allocated clusters that no directory entry reaches, and rewrites a different second FAT copy from the first. For a writable volume of <= 256K clusters (every FAT12/16, FAT32 up to a
 * ~1 MiB FAT); fat_mount does NOT call it (mount also probes volumes that are then dropped): the owner calls it once on the volume it keeps. Count freed, or negative if abandoned. */
int  fat_sweep(struct fat_vol *v);
/* Read-only consistency check (never writes, any volume size). Counts what is wrong; see fat_check in fat.c. */
struct fat_report {
    uint32_t type, clusters, files, dirs, used, bad_marked;
    uint32_t lost, cross_links, bad_chains, size_mismatch, fat_diff, problems;
    uint8_t  incomplete, dirty, ro;           /* incomplete: an I/O error or a too deep tree stopped the walk (counters are partial, lost is not reported) */
};
int  fat_check(struct fat_vol *v, struct fat_report *rp);             /* 0, or FAT_EIO (incomplete) / FAT_ENOMEM */
int  fat_sync(struct fat_vol *v);                                     /* commit + FSInfo + clean flag + barrier */

/* A file whose clusters are consecutive on the device: *lba = device sector of its first byte. 0 = contiguous; <0 = not (or an error) */
int  fat_create_contig(struct fat_vol *v, uint32_t dir, const char *name, uint32_t bytes, struct fat_ref *out);   /* zero-filled file on consecutive clusters, no gap for another writer */
int  fat_contig(struct fat_vol *v, uint32_t first, uint32_t size, uint64_t *lba);
uint64_t fat_total_bytes(const struct fat_vol *v);
uint64_t fat_free_bytes(const struct fat_vol *v);

/* Case-insensitive (ASCII) name comparison used for lookups. */
int  fat_name_eq(const char *a, const char *b);

#endif
