/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* ZIP extraction for Files (gui/app/zip.c): stored and deflate entries, CRC-32 checked. Archives are untrusted:
 * names with "..", absolute paths, drive letters or control characters are refused, sizes are capped, and
 * the decoder never writes more than an entry says it holds. Encrypted entries, ZIP64 and other compression
 * methods are refused with -NTOS_ENOSYS. Portable: host-tested. */
#ifndef NTOS_GUI_ZIP_H
#define NTOS_GUI_ZIP_H
#include <stddef.h>
#include <stdint.h>
#include "fs.h"

#define ZIP_MAX_ENTRIES   10000
#define ZIP_MAX_FILE      (64u << 20)           /* one extracted file */
#define ZIP_MAX_TOTAL     (256u << 20)          /* all of them together */

struct zip_result { int files, dirs; char bad[FS_NAME_MAX]; };   /* bad: the entry that failed, if any */

/* Extract the archive data[0..n) into the existing folder dst. 0 or -NTOS_E*: -NTOS_EINVAL corrupt archive or
 * unsafe name, -NTOS_ENOSYS unsupported entry (encrypted, ZIP64, other method), -NTOS_ENOSPC over the size caps. */
int zip_extract_mem(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const uint8_t *data, size_t n,
                    const char *dst, struct zip_result *res);
/* Same, reading the archive file src first. */
int zip_extract(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *src, const char *dst,
                struct zip_result *res);
/* Pack the file or folder src (folders with everything in them, names starting with src's own name) into the
 * new archive out. Entries are deflated when that makes them smaller. 0 or -NTOS_E* (res->bad: what failed). */
int zip_create(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *src, const char *out, struct zip_result *res);
uint32_t zip_crc32(uint32_t crc, const void *p, size_t n);   /* start with 0 */
#endif
