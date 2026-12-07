/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Virtual file system: "/" is a writable RAM filesystem, "/sys" a read-only,
 * zero-copy view of the NTRD ramdisk, "/dev" holds a few device nodes. */
#ifndef NTOS_KERNEL_VFS_H
#define NTOS_KERNEL_VFS_H

#include "kernel.h"
#include <ntos/syscall.h>

enum { VN_FILE = 1, VN_DIR, VN_DEV };
enum { DEV_CONSOLE = 1, DEV_NULL, DEV_ZERO, DEV_RANDOM, DEV_FAILW, DEV_FAILR };

struct vnode {
    uint8_t  type, ro, dev, unlinked;
    uint8_t  vol;                      /* RAM drive (index into vfs.c's volume table) */
    uint8_t  volroot;                  /* mount point of `vol`: charged to the parent's drive */
    uint32_t refs;                     /* open files: keeps unlinked nodes alive */
    char    *name;
    struct vnode *parent, *child, *sibling;
    uint64_t mtime;
    /* regular files: data lives in npg owned 4 KiB frames (pg[], physical) unless `rom`
     * (points into the ramdisk) */
    paddr_t *pg;
    uint32_t npg, pgcap;
    const uint8_t *rom;
    size_t   size;
    /* nodes of a disk volume (diskfs.c): lazily filled directories, data read through the FAT code */
    void    *fs;                       /* NULL = RAM node, else the mounted volume */
    uint32_t fcl;                      /* first cluster (0 = root directory / empty file) */
    uint8_t  loaded;                   /* directory contents have been read from disk */
    uint8_t  fnl;                      /* long-name entries before the short entry */
    uint32_t fidx;                     /* index of the short entry in the parent directory */
};

struct file {
    volatile int refs;
    int flags;
    struct vnode *vn;                  /* NULL for sockets */
    int sock;                          /* socket index + 1 (netsrv.c), 0 = not a socket */
    struct kpipe *pipe;                /* pipe end (pipe.c) */
    int pipe_w;                        /* 1 = write end */
    int aud;                           /* audio stream slot + 1 (audio.c), 0 = not an audio stream */
    uint64_t pos;                      /* byte offset; directory index for directories */
};

void vfs_init(void);                   /* builds /, /dev, mounts the ramdisk at /sys */
int  vfs_sys_files(void);              /* number of regular files in /sys */

/* RAM drives: "/" (root), "/sys" (read-only), "/home" and user drives under /ram/<name> */
int  vfs_statfs(const char *cwd, const char *path, struct ntos_statfs *out);
int  vfs_drive_get(int idx, struct ntos_statfs *out);    /* idx-th live drive; -ENOENT past the end */
int  vfs_ramdrive_create(const char *name, uint64_t size, uint32_t flags);
int  vfs_ramdrive_destroy(const char *name);

/* disk volumes (kernel/diskfs.c backs them; vfs.c only knows this interface) */
struct vnode *vfs_disk_mount(const char *name, void *fs, uint32_t flags);    /* /<name>; NULL on failure */
int  vfs_disk_unmount(const char *name, void **fs);                         /* removable media: 1 freed, 0 zombie until the last close, -errno */
int  vfs_disk_busy(const char *name, int skip_persist, char *path, size_t psz);        /* open files on the volume: count, first path */
void diskfs_release(void *fs);                                               /* frees an unmounted removable volume */
struct vnode *vfs_disk_add(struct vnode *dir, const char *name, int type, uint64_t size, uint64_t mtime, uint32_t fcl, uint32_t eidx, uint8_t nlfn);
int  diskfs_load_dir(struct vnode *dir);                                     /* adds the children (vfs_mx held) */
int  diskfs_read(struct vnode *v, uint64_t off, void *buf, size_t n);        /* bytes or -errno (vfs_mx held) */
void diskfs_statfs(void *fs, uint64_t *total, uint64_t *free_bytes);
int  diskfs_create(struct vnode *dir, struct vnode *v, const char *name, int is_dir);   /* fills v->fcl/fidx/fnl */
int  diskfs_write(struct vnode *v, uint64_t off, const void *buf, size_t n);            /* bytes or -errno; grows v->size */
int  diskfs_truncate(struct vnode *v, uint64_t size);
int  diskfs_remove(struct vnode *v);
int  diskfs_rename(struct vnode *v, struct vnode *newdir, const char *name);            /* updates v->fidx/fnl */
int  diskfs_fsck(const char *mount, struct ntos_fsck *out);                            /* SYS_FSCK: read-only check of the FAT volume at mount */
int  diskfs_sync(void *fs);                                                                /* 0, or a negative error (also remembered for the next vfs_sync_report) */
void diskfs_persist_status(struct ntos_persist_status *out);                              /* SYS_PERSIST_STATUS */
/* kernel/persist.c: /config is mirrored to /disk/CONFIG (hooks run after the VFS lock is released) */
void persist_restore(void);                                                              /* boot: /disk/CONFIG -> /config */
void persist_file_closed(const char *abs);
void persist_mkdir(const char *abs);
void persist_removed(const char *abs);
void persist_renamed(const char *from, const char *to);
void persist_status(struct ntos_persist_status *out);
void logdisk_start(void);                                                                 /* log=disk: the boot log is also written to /disk/LOG.TXT */
void persist_note_error(int err);
int  persist_take_error(void);
void persist_flush(void);                                                                 /* wait until queued /config saves are on the medium */
int  diskfs_boot_removable(void);                                                         /* the boot volume is on a floppy (its disk can be swapped) */
int  diskfs_boot_away(void);                                                              /* the boot floppy was taken out (persist saves wait) */
int  diskfs_boot_slow(void);                                                              /* the boot medium is slow (floppy): /config is saved by a thread */
void vfs_sync(void);                                                                     /* flush every disk volume */
int  vfs_sync_report(void);                                                              /* the same; returns a negative error if a background save or a disk sync failed since the last report (a failed save was retried once) */

/* path operations; `cwd` is an absolute path used for relative names (NULL = "/") */
int  vfs_open(const char *cwd, const char *path, int flags, struct file **out);
void file_ref(struct file *f);
void file_unref(struct file *f);
/* `user` != 0: buf is a user pointer (copied with fault recovery), else a kernel pointer */
ssize_t file_read(struct file *f, void *buf, size_t n, int user);
ssize_t file_write(struct file *f, const void *buf, size_t n, int user);
int64_t file_seek(struct file *f, int64_t off, int whence);
int  file_stat(struct file *f, struct ntos_stat *st);
int  vfs_stat(const char *cwd, const char *path, struct ntos_stat *st);
int  file_readdir(struct file *f, struct ntos_dirent *ents, size_t max);
int  vfs_mkdir(const char *cwd, const char *path);
int  vfs_unlink(const char *cwd, const char *path);
int  vfs_rename(const char *cwd, const char *from, const char *to);
/* canonical absolute form of cwd+path into out (no symlinks to resolve); 0 or -errno; need not exist */
int  vfs_canon(const char *cwd, const char *path, char *out, size_t outsz);
int  vfs_is_dir(const char *abs);
/* whole-file helpers for the kernel (ELF loading): returns kmalloc'd buffer, caller kfree()s */
void *vfs_read_all(const char *cwd, const char *path, size_t *size);
const uint8_t *vfs_rom_data(struct file *f, size_t *size);   /* zero-copy data of a /sys file, or NULL */

/* pipes (pipe.c) */
struct kpipe;
int  pipe_create(struct file **rd, struct file **wr);
void pipe_end_closed(struct kpipe *k, int is_write);
ssize_t pipe_read(struct file *f, void *buf, size_t n, int user);
ssize_t pipe_write(struct file *f, const void *buf, size_t n, int user);
int  pipe_revents(struct file *f, int events);
void poll_wake(void);                  /* netsrv.c: wake SYS_POLL sleepers (pipe or network state changed) */

/* sockets as files (netsrv.c) */
ssize_t netfile_read(struct file *f, void *buf, size_t n, int user);
ssize_t netfile_write(struct file *f, const void *buf, size_t n, int user);
void netfile_close(int sock);

/* audio streams as files (audio.c) */
void audiofile_close(int slot);
ssize_t audiofile_write(struct file *f, const void *buf, size_t n, int user);
int64_t audio_syscall(struct proc *p, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2);
struct ntos_audiodev;
void audio_sync_volume(struct ntos_audiodev *dev);   /* send the master volume to a hw_volume device that just became ready */
void audio_media_key(uint8_t usage);   /* keyboard Mute / Volume Up / Volume Down (HID usages 0x7F..0x81): master volume */
struct proc;
int64_t net_syscall(struct proc *p, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
void net_start(void);

/* device backends (console.c / syscall.c) */
ssize_t tty_read(void *buf, size_t n, int user);
ssize_t tty_write(const void *buf, size_t n, int user);
int  copy_from_user(void *dst, const void *usrc, size_t n);      /* 0 or -NTOS_EFAULT */
int  copy_to_user(void *udst, const void *src, size_t n);
int  strncpy_from_user(char *dst, const char *usrc, size_t max); /* length, or -EFAULT / -EINVAL (too long) */
void random_bytes(void *buf, size_t n);

#endif
