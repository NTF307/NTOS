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
#define FAT_CACHE_SECTORS 16

/* errors (negative returns) */
#define FAT_EIO      (-1)
#define FAT_EINVAL   (-2)             /* not a FAT volume / bad argument */
#define FAT_ECORRUPT (-3)             /* chain loop, bad cluster number, ... */
#define FAT_ENOMEM   (-4)

struct fat_io {
    void *ctx;
    int  (*read)(void *ctx, uint64_t lba, uint32_t n, void *buf);          /* 0 = ok */
    int  (*write)(void *ctx, uint64_t lba, uint32_t n, const void *buf);   /* NULL = read-only device */
    void *(*alloc)(size_t n);
    void (*release)(void *p);
};

struct fat_dirent {
    char     name[FAT_NAME_MAX + 1];  /* UTF-8; characters outside the BMP / the OEM page become '?' */
    uint8_t  attr;                    /* FAT_ATTR_* */
    uint32_t cluster;                 /* first cluster, 0 = empty file */
    uint32_t size;
    uint64_t mtime;                   /* unix seconds, 0 if the stamp is invalid */
};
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
    uint8_t *cdata;                   /* FAT_CACHE_SECTORS * 512 */
    uint32_t hint_first, hint_idx, hint_cl;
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

uint64_t fat_total_bytes(const struct fat_vol *v);
uint64_t fat_free_bytes(const struct fat_vol *v);

/* Case-insensitive (ASCII) name comparison used for lookups. */
int  fat_name_eq(const char *a, const char *b);

#endif
