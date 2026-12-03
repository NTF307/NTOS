/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * Thin file-system interface for the built-in apps. Paths are NTOS paths: absolute, '/'-separated,
 * "/" is writable, "/sys" (and everything below) is read-only. Backends:
 *   host/hostfs.c   a sandbox directory on Windows (hosted tests and demo)
 *   gui/app/fs_ntos.c  the real VFS (stub until the userspace runtime wrappers land)
 * All calls return 0 / a non-negative value, or -NTOS_E* on failure.
 */
#ifndef NTOS_GUI_APP_FS_H
#define NTOS_GUI_APP_FS_H

#include <ntos/types.h>

#define FS_READ   1
#define FS_WRITE  2          /* create or truncate */
#define FS_NAME_MAX 96
#define FS_PATH_MAX 256

struct fs_stat { uint64_t size; uint32_t mtime; uint8_t is_dir, read_only, pad[2]; };   /* mtime: Unix seconds, UTC */
struct fs_dirent { char name[FS_NAME_MAX]; struct fs_stat st; };

struct app_fs {
    void *ctx;
    int  (*open)(void *ctx, const char *path, int flags);                 /* fd >= 0 */
    long (*read)(void *ctx, int fd, void *buf, size_t n);                 /* 0 at end of file */
    long (*write)(void *ctx, int fd, const void *buf, size_t n);
    void (*close)(void *ctx, int fd);
    int  (*stat)(void *ctx, const char *path, struct fs_stat *st);
    int  (*readdir)(void *ctx, const char *path, int (*cb)(void *user, const struct fs_dirent *e), void *user);
    int  (*mkdir)(void *ctx, const char *path);
    int  (*unlink)(void *ctx, const char *path);                          /* file or empty directory */
    int  (*rename)(void *ctx, const char *from, const char *to);
};

typedef void *(*fs_realloc_fn)(void *ctx, void *p, size_t n);            /* n == 0 frees */

/* ---- path helpers ---- */
int         fs_path_readonly(const char *path);                           /* "/sys" or below */
const char *fs_base(const char *path);                                    /* last component */
const char *fs_ext(const char *name);                                     /* after the last '.', or "" */
int         fs_dirname(const char *path, char *out, size_t cap);          /* "/" for top level files */
int         fs_join(char *out, size_t cap, const char *dir, const char *name);
int         fs_ext_is(const char *name, const char *list);                /* list: "png,jpg"; ASCII case-insensitive */

/* ---- whole-file and tree helpers built on the vtable ---- */
/* data is allocated with ra (one extra NUL byte); free with ra(ctx, data, 0). */
int  fs_read_file(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *path, char **data, size_t *len);
int  fs_write_file(const struct app_fs *fs, const char *path, const void *data, size_t len);
/* Sorted listing (folders first, then names, case-insensitive). *out is allocated with ra. */
int  fs_list_dir(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *path, struct fs_dirent **out, int *n);
int  fs_copy_tree(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *from, const char *to);
int  fs_remove_tree(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *path);
/* "name (copy).ext" style name that does not exist in dir yet. */
int  fs_unique_name(const struct app_fs *fs, const char *dir, const char *base, const char *suffix, char *out, size_t cap);

/* ---- formatting ---- */
void fs_format_size(uint64_t n, char *out, size_t cap);                   /* "12 B", "3.4 KB" */
void fs_format_time(uint32_t t, char *out, size_t cap);                   /* "2026-03-14 09:41" (UTC) */

/* NTOS backend: fills fs; returns -NTOS_ENOSYS until the userspace wrappers exist. */
int  ntos_fs_backend_init(struct app_fs *fs);

#endif
