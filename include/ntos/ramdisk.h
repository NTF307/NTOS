/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTRD: the read-only archive format of RAMDISK.IMG (apps, fonts, icons,
 * certificates). The loader copies it into RAM untouched; the kernel mounts it
 * read-only at /sys and unpacks nothing. A writable RAM filesystem is mounted
 * at / by the kernel. FROZEN interface.
 *
 * Layout (all integers little-endian):
 *   struct ntrd_header
 *   struct ntrd_entry[entry_count]
 *   string table (NUL-terminated paths, '/'-separated, no leading '/')
 *   file data (each file 16-byte aligned)
 */
#ifndef NTOS_RAMDISK_H
#define NTOS_RAMDISK_H

#include <ntos/types.h>

#define NTRD_MAGIC   0x4452544Eu   /* "NTRD" */
#define NTRD_VERSION 1

#define NTRD_FLAG_DIR        0x1
#define NTRD_FLAG_EXEC       0x2
#define NTRD_FLAG_COMPRESSED 0x4   /* reserved: per-file compression, codec TBD */

struct ntrd_header {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint32_t entry_count;
    uint32_t strtab_offset;    /* from start of image */
    uint32_t strtab_size;
    uint32_t total_size;       /* whole image, bytes */
} NTOS_PACKED;

struct ntrd_entry {
    uint32_t name_offset;      /* into string table */
    uint32_t flags;
    uint32_t data_offset;      /* from start of image; 0 for directories */
    uint32_t size;             /* stored size */
    uint32_t orig_size;        /* uncompressed size (== size if not compressed) */
    uint32_t crc32;
} NTOS_PACKED;

#endif
