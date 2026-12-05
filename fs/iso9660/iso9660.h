/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* ISO 9660 reader (CD-ROM / DVD images), read only. Portable: no kernel includes, I/O through callbacks.
 * Plain ISO 9660 names (";1" version and trailing "." stripped), Rock Ridge "NM" long names and Joliet (UCS-2 names, returned as UTF-8;
 * used when the disc has a Joliet tree and no Rock Ridge). Files stored as several extents are returned as one file when the parts
 * are contiguous on the disc (what mastering tools write); a file whose parts are scattered over the disc is returned with an extent list of up to ISO_MAXEXT extents (iso_read_ext); more are left out. File sizes are 64 bit.
 * iso_boot_info reads the El Torito boot catalog (information only: nothing is booted from a disc). The device is addressed in 512-byte sectors (an ISO block is 2048 bytes = 4 sectors). */
#ifndef NTOS_ISO9660_H
#define NTOS_ISO9660_H

#include <stdint.h>
#include <stddef.h>

#define ISO_EIO      (-1)
#define ISO_EINVAL   (-2)      /* not an ISO 9660 volume, or an unsupported one */
#define ISO_ECORRUPT (-3)
#define ISO_ENOMEM   (-4)

struct iso_io {
    void *ctx;
    int (*read)(void *ctx, uint64_t lba512, uint32_t n, void *buf);     /* 0 = ok */
    void *(*alloc)(size_t n);
    void (*release)(void *p);
};

struct iso_vol {
    struct iso_io io;
    uint64_t base;               /* first 512-byte sector of the volume on the device */
    uint32_t blocks;             /* volume size in 2048-byte blocks */
    uint32_t root_extent, root_size;
    char     label[33];          /* volume identifier, trailing spaces trimmed */
    uint8_t  joliet;             /* root_extent/root_size are the Joliet tree: names are UCS-2BE */
};

#define ISO_MAXEXT 8
struct iso_extent {
    uint32_t extent;             /* first block */
    uint32_t size;               /* bytes of this part */
};

struct iso_dirent {
    char     name[256];
    int      is_dir;
    uint32_t extent;             /* first block */
    uint64_t size;               /* length in bytes */
    uint64_t mtime;              /* unix seconds, 0 if unknown */
    uint8_t  next;               /* > 1: the file is scattered, its parts are ext[0..next-1] (extent/size above = first part / whole size) */
    struct iso_extent ext[ISO_MAXEXT];
};

int iso_mount(struct iso_vol *v, const struct iso_io *io, uint64_t base, uint64_t nsect);
/* calls cb for every entry of the directory at (extent, size) except "." and ".."; cb returns nonzero to stop (returned) */
int iso_list(struct iso_vol *v, uint32_t extent, uint32_t size, int (*cb)(void *, const struct iso_dirent *), void *arg);
/* reads up to n bytes of the file (extent, size) at off. Returns the byte count (0 at end of file) or < 0 */
int iso_read(struct iso_vol *v, uint32_t extent, uint64_t size, uint64_t off, void *buf, size_t n);
/* the same for a file with an extent list (parts in file order; size = the file's total length) */
int iso_read_ext(struct iso_vol *v, const struct iso_extent *x, unsigned nx, uint64_t size, uint64_t off, void *buf, size_t n);

/* El Torito: the boot catalog's entries (initial/default entry first, then section entries). */
#define ISO_BOOT_MAX 8
#define ISO_BOOT_NOEMU 0       /* media types */
#define ISO_BOOT_FD12  1
#define ISO_BOOT_FD144 2
#define ISO_BOOT_FD288 3
#define ISO_BOOT_HD    4
struct iso_boot_entry {
    uint8_t  bootable;           /* 0x88 in the catalog */
    uint8_t  platform;           /* 0 = BIOS (x86), 1 = PowerPC, 2 = Mac, 0xEF = UEFI */
    uint8_t  media;              /* ISO_BOOT_* */
    uint16_t load_seg;           /* 0 = the default 0x7C0 */
    uint16_t sectors;            /* 512-byte virtual sectors the BIOS loads */
    uint32_t image_block;        /* first 2048-byte block of the boot image */
};
struct iso_boot {
    int      count;
    struct iso_boot_entry e[ISO_BOOT_MAX];
};
/* 0 = found (out filled), 1 = the disc is not bootable, < 0 = error (corrupt catalog, I/O) */
int iso_boot_info(struct iso_vol *v, struct iso_boot *out);

#endif
