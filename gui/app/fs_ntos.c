/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS file-system backend for the app framework.
 *
 * TODO(ntos-11): bind these to the lib userspace wrappers (open/read/write/close/stat/readdir/
 * mkdir/unlink/rename) once they land. This file deliberately makes no syscalls itself.
 * /sys must stay read-only (the VFS enforces it; the apps also check fs_path_readonly()).
 */
#include "fs.h"

static int  f_open(void *c, const char *p, int fl) { (void)c; (void)p; (void)fl; return -NTOS_ENOSYS; }
static long f_read(void *c, int fd, void *b, size_t n) { (void)c; (void)fd; (void)b; (void)n; return -NTOS_ENOSYS; }
static long f_write(void *c, int fd, const void *b, size_t n) { (void)c; (void)fd; (void)b; (void)n; return -NTOS_ENOSYS; }
static void f_close(void *c, int fd) { (void)c; (void)fd; }
static int  f_stat(void *c, const char *p, struct fs_stat *st) { (void)c; (void)p; (void)st; return -NTOS_ENOSYS; }
static int  f_readdir(void *c, const char *p, int (*cb)(void *, const struct fs_dirent *), void *u)
{ (void)c; (void)p; (void)cb; (void)u; return -NTOS_ENOSYS; }
static int  f_mkdir(void *c, const char *p) { (void)c; (void)p; return -NTOS_ENOSYS; }
static int  f_unlink(void *c, const char *p) { (void)c; (void)p; return -NTOS_ENOSYS; }
static int  f_rename(void *c, const char *a, const char *b) { (void)c; (void)a; (void)b; return -NTOS_ENOSYS; }

int ntos_fs_backend_init(struct app_fs *fs)
{
    fs->ctx = 0;
    fs->open = f_open; fs->read = f_read; fs->write = f_write; fs->close = f_close; fs->stat = f_stat;
    fs->readdir = f_readdir; fs->mkdir = f_mkdir; fs->unlink = f_unlink; fs->rename = f_rename;
    return -NTOS_ENOSYS;
}
