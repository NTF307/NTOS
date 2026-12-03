/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS file-system backend for the app framework, on the lib/u system-call wrappers.
 * "/sys" is read-only: the VFS enforces it (-NTOS_EPERM); the apps also check fs_path_readonly().
 * Only built into the OS apps (see apps/<name>/EXTRA), never into the hosted tests. */
#include <ntos.h>
#include <string.h>
#include "fs.h"

static int f_open(void *c, const char *p, int fl)
{
    (void)c;
    return sys_open(p, fl & FS_WRITE ? NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC : NTOS_O_READ);
}
static long f_read(void *c, int fd, void *b, size_t n) { (void)c; return sys_read(fd, b, n); }
static long f_write(void *c, int fd, const void *b, size_t n) { (void)c; return sys_write(fd, b, n); }
static void f_close(void *c, int fd) { (void)c; sys_close(fd); }

static void conv(const struct ntos_stat *s, struct fs_stat *o)
{
    memset(o, 0, sizeof *o);
    o->size = s->size;
    o->mtime = (uint32_t)s->mtime;
    o->is_dir = (s->mode & NTOS_S_DIR) != 0;
    o->read_only = (s->mode & NTOS_S_RO) != 0;
}

static int f_stat(void *c, const char *p, struct fs_stat *st)
{
    (void)c;
    struct ntos_stat s;
    int r = sys_stat(p, &s);
    if (r < 0) return r;
    conv(&s, st);
    return 0;
}

static int f_readdir(void *c, const char *p, int (*cb)(void *, const struct fs_dirent *), void *u)
{
    (void)c;
    int fd = sys_open(p, NTOS_O_READ | NTOS_O_DIR);
    if (fd < 0) return fd;
    struct ntos_dirent ents[8];
    int rc = 0, n;
    while (!rc && (n = sys_readdir(fd, ents, 8)) > 0) {
        for (int i = 0; i < n && !rc; i++) {
            struct fs_dirent e;
            memset(&e, 0, sizeof e);
            size_t l = strlen(ents[i].name);
            if (l >= sizeof e.name) l = sizeof e.name - 1;
            memcpy(e.name, ents[i].name, l);
            e.st.size = ents[i].size;
            e.st.is_dir = (ents[i].mode & NTOS_S_DIR) != 0;
            e.st.read_only = (ents[i].mode & NTOS_S_RO) != 0;
            char full[FS_PATH_MAX];                           /* directory entries carry no mtime: stat each one */
            struct ntos_stat s;
            if (!fs_join(full, sizeof full, p, e.name) && sys_stat(full, &s) == 0) e.st.mtime = (uint32_t)s.mtime;
            rc = cb(u, &e);
        }
    }
    sys_close(fd);
    return rc < 0 ? rc : n < 0 ? n : 0;
}

static int f_mkdir(void *c, const char *p) { (void)c; return sys_mkdir(p); }
static int f_unlink(void *c, const char *p) { (void)c; return sys_unlink(p); }
static int f_rename(void *c, const char *a, const char *b) { (void)c; return sys_rename(a, b); }

int ntos_fs_backend_init(struct app_fs *fs)
{
    fs->ctx = 0;
    fs->open = f_open; fs->read = f_read; fs->write = f_write; fs->close = f_close; fs->stat = f_stat;
    fs->readdir = f_readdir; fs->mkdir = f_mkdir; fs->unlink = f_unlink; fs->rename = f_rename;
    return 0;
}
