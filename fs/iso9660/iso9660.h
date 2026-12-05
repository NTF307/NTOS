/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* ISO 9660 reader (CD-ROM / DVD images), read only. Portable: no kernel includes, I/O through callbacks.
 * Plain ISO 9660 names (";1" version and trailing "." stripped), Rock Ridge "NM" long names and Joliet (UCS-2 names, returned as UTF-8;
 * used when the disc has a Joliet tree and no Rock Ridge); no multi-extent files, no El Torito. The device is addressed in 512-byte sectors (an ISO block is 2048 bytes = 4 sectors). */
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

struct iso_dirent {
    char     name[256];
    int      is_dir;
    uint32_t extent, size;       /* first block, length in bytes */
    uint64_t mtime;              /* unix seconds, 0 if unknown */
};

int iso_mount(struct iso_vol *v, const struct iso_io *io, uint64_t base, uint64_t nsect);
/* calls cb for every entry of the directory at (extent, size) except "." and ".."; cb returns nonzero to stop (returned) */
int iso_list(struct iso_vol *v, uint32_t extent, uint32_t size, int (*cb)(void *, const struct iso_dirent *), void *arg);
/* reads up to n bytes of the file (extent, size) at off. Returns the byte count (0 at end of file) or < 0 */
int iso_read(struct iso_vol *v, uint32_t extent, uint32_t size, uint64_t off, void *buf, size_t n);

#endif
