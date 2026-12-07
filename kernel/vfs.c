/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* VFS: nodes form one tree. "/" and everything below it except "/sys" is RAM
 * (file data in 4 KiB frames); "/sys" is built from the NTRD ramdisk image whose
 * file data stays where the loader put it (zero-copy, read-only). One mutex
 * serialises tree changes and RAM-file I/O; device nodes bypass it so a
 * blocking console read never holds the lock.
 *
 * RAM drives: every node belongs to a drive (vols[]): "/" (root), "/sys", "/home"
 * and user drives mounted at /ram/<name>. Each drive has a size limit; usage is
 * its data frames plus NODE_COST per file/directory. A reserved drive has all
 * its frames promised by the PMM up front (pmm_reserve) and takes its data
 * frames out of that reservation, so nothing else can use the memory. */
#include "vfs.h"
#include <ntos/ramdisk.h>
#include "blk.h"

#define NAME_MAX 55
#define PATH_MAX 256
#define MAX_VOLS 16
#define NODE_COST 128                       /* vnode + name + bookkeeping, per file/directory */
#define KEEP_FREE_PAGES 2048                /* 8 MiB that reservations always leave to the system */
#define MIN_DRIVE (64 * 1024ull)
enum { VOL_ROOT, VOL_SYS, VOL_HOME, VOL_FIRST_USER };

struct volume {
    uint8_t  live;
    uint32_t flags;                         /* NTOS_FS_* */
    char     name[16], path[48];
    uint64_t limit, used;                   /* bytes */
    uint32_t open;                          /* open files inside (destroy refuses while > 0) */
    uint8_t  zombie;                        /* unmounted while files were open: freed when the last one closes */
    struct vnode *root;
};

static struct mutex vfs_mx = MUTEX_INIT;
static struct vnode *root, *ram_dir;
static struct volume vols[MAX_VOLS];
static uint64_t drive_budget;               /* sum of all writable drive limits may not exceed this */
static int sys_files;
static uint64_t boot_unix;
uint64_t rtc_unix_time(void);

static uint64_t now_unix(void) { return boot_unix + time_ms() / 1000; }
static int disk_new(struct vnode *dir, struct vnode *v, const char *leaf);
static void free_tree(struct vnode *v);

static int node_path(const struct vnode *v, char *out, size_t sz)       /* absolute path of a node (vfs_mx held) */
{
    const struct vnode *chain[24];
    int n = 0;
    for (; v && v->parent; v = v->parent) { if (n == 24) return -NTOS_EINVAL; chain[n++] = v; }
    size_t l = 0;
    out[0] = 0;
    for (int i = n - 1; i >= 0; i--) {
        size_t nl = strlen(chain[i]->name);
        if (l + nl + 2 > sz) return -NTOS_EINVAL;
        out[l++] = '/';
        memcpy(out + l, chain[i]->name, nl);
        l += nl;
        out[l] = 0;
    }
    if (!l) { out[0] = '/'; out[1] = 0; }
    return 0;
}

/* drive a node is charged to: a mount point counts against the drive it sits in */
static struct volume *charge_vol(const struct vnode *v)
{
    return &vols[v->volroot && v->parent ? v->parent->vol : v->vol];
}
static int has_room(const struct vnode *dir, uint64_t bytes)
{
    const struct volume *d = &vols[dir->vol];
    return d->used + bytes <= d->limit;
}

/* ---- nodes ---------------------------------------------------------------------------- */
static struct vnode *node_new(struct vnode *parent, const char *name, size_t nlen, int type)
{
    struct vnode *v = kzalloc(sizeof *v);
    if (!v) return 0;
    v->name = kmalloc(nlen + 1);
    if (!v->name) { kfree(v); return 0; }
    memcpy(v->name, name, nlen);
    v->name[nlen] = 0;
    v->type = (uint8_t)type;
    v->parent = parent;
    v->vol = parent ? parent->vol : VOL_ROOT;
    vols[v->vol].used += NODE_COST;
    v->mtime = now_unix();
    if (parent) {                                   /* append, keeping creation order */
        struct vnode **pp = &parent->child;
        while (*pp) pp = &(*pp)->sibling;
        *pp = v;
        parent->mtime = v->mtime;
    }
    return v;
}

static void free_data(struct vnode *v)
{
    struct volume *d = &vols[v->vol];
    for (uint32_t i = 0; i < v->npg; i++) {
        if (d->flags & NTOS_FS_RESERVED) pmm_free_reserved(v->pg[i]);
        else pmm_free(v->pg[i], 1);
    }
    d->used -= (uint64_t)v->npg * PAGE_SIZE;
    kfree(v->pg);
    v->pg = 0;
    v->npg = v->pgcap = 0;
}

static void node_free(struct vnode *v)
{
    free_data(v);
    if (!v->fs) charge_vol(v)->used -= NODE_COST;
    kfree(v->name);
    kfree(v);
}

static void node_detach(struct vnode *v)
{
    struct vnode **pp = &v->parent->child;
    while (*pp && *pp != v) pp = &(*pp)->sibling;
    if (*pp) *pp = v->sibling;
    v->sibling = 0;
    v->parent->mtime = now_unix();
}

static int ci_eq(const char *a, const char *b, size_t len)       /* ASCII case-insensitive (FAT names) */
{
    for (size_t i = 0; i < len; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return 1;
}

static void dir_load(struct vnode *dir)                           /* disk directories fill on first use */
{
    if (dir->fs && dir->type == VN_DIR && !dir->loaded) { dir->loaded = 1; diskfs_load_dir(dir); }
}

static struct vnode *find_child(struct vnode *dir, const char *name, size_t len)
{
    dir_load(dir);
    for (struct vnode *c = dir->child; c; c = c->sibling)
        if (strlen(c->name) == len && (dir->fs ? ci_eq(c->name, name, len) : !memcmp(c->name, name, len))) return c;
    return 0;
}

/* ---- paths ----------------------------------------------------------------------------- */
int vfs_canon(const char *cwd, const char *path, char *out, size_t outsz)
{
    char tmp[2 * PATH_MAX];
    size_t n = 0;
    if (!path || !*path) return -NTOS_ENOENT;
    if (path[0] != '/') {
        const char *c = cwd && *cwd ? cwd : "/";
        size_t cl = strlen(c);
        if (cl + 1 + strlen(path) + 1 > sizeof tmp) return -NTOS_EINVAL;
        memcpy(tmp, c, cl);
        n = cl;
        if (tmp[n - 1] != '/') tmp[n++] = '/';
    }
    size_t pl = strlen(path);
    if (n + pl + 1 > sizeof tmp) return -NTOS_EINVAL;
    memcpy(tmp + n, path, pl + 1);

    const char *comp[64];
    size_t clen[64];
    int nc = 0;
    for (const char *p = tmp; *p;) {
        while (*p == '/') p++;
        const char *e = p;
        while (*e && *e != '/') e++;
        size_t l = (size_t)(e - p);
        p = e;
        if (!l || (l == 1 && p[-1] == '.')) continue;
        if (l == 2 && e[-1] == '.' && e[-2] == '.') { if (nc) nc--; continue; }
        if (l > NAME_MAX) return -NTOS_EINVAL;
        if (nc == 64) return -NTOS_EINVAL;
        comp[nc] = e - l; clen[nc] = l; nc++;
    }
    size_t o = 0;
    for (int i = 0; i < nc; i++) {
        if (o + 1 + clen[i] + 1 > outsz) return -NTOS_EINVAL;
        out[o++] = '/';
        memcpy(out + o, comp[i], clen[i]);
        o += clen[i];
    }
    if (!o) { if (outsz < 2) return -NTOS_EINVAL; out[o++] = '/'; }
    out[o] = 0;
    return 0;
}

/* Resolves `abs`; with want_parent resolves all but the last component and returns it in leaf.
 * Called with vfs_mx held. */
static int walk(const char *abs, int want_parent, struct vnode **node, char *leaf)
{
    struct vnode *v = root;
    const char *p = abs;
    while (*p == '/') p++;
    while (*p) {
        const char *e = p;
        while (*e && *e != '/') e++;
        size_t l = (size_t)(e - p);
        const char *next = e;
        while (*next == '/') next++;
        if (want_parent && !*next) {
            memcpy(leaf, p, l);
            leaf[l] = 0;
            *node = v;
            return v->type == VN_DIR ? 0 : -NTOS_ENOTDIR;
        }
        if (v->type != VN_DIR) return -NTOS_ENOTDIR;
        v = find_child(v, p, l);
        if (!v) return -NTOS_ENOENT;
        p = next;
    }
    if (want_parent) return -NTOS_EINVAL;           /* "/" has no parent */
    *node = v;
    return 0;
}

static int is_sys(const struct vnode *v)
{
    for (; v; v = v->parent) if (v->ro) return 1;
    return 0;
}

int vfs_is_dir(const char *abs)
{
    struct vnode *v;
    mutex_lock(&vfs_mx);
    int r = walk(abs, 0, &v, 0);
    int d = r == 0 && v->type == VN_DIR;
    mutex_unlock(&vfs_mx);
    return d;
}

/* ---- RAM file data ---------------------------------------------------------------------- */
static int out_copy(int user, void *dst, const void *src, size_t n)
{
    if (user) return copy_to_user(dst, src, n);
    memcpy(dst, src, n);
    return 0;
}
static int in_copy(int user, void *dst, const void *src, size_t n)
{
    if (user) return copy_from_user(dst, src, n);
    memcpy(dst, src, n);
    return 0;
}

/* Adds frames until the file can hold `need` bytes (or the drive / RAM runs out). Returns the
 * capacity reached in bytes; frames added stay (they are counted in the drive's usage). */
static uint64_t grow(struct vnode *v, uint64_t need)
{
    struct volume *d = &vols[v->vol];
    while ((uint64_t)v->npg * PAGE_SIZE < need) {
        if (v->npg == v->pgcap) {
            uint32_t nc = v->pgcap ? v->pgcap * 2 : 4;
            paddr_t *np = kmalloc(nc * sizeof *np);
            if (!np) break;
            if (v->npg) memcpy(np, v->pg, v->npg * sizeof *np);
            kfree(v->pg);
            v->pg = np;
            v->pgcap = nc;
        }
        if (d->used + PAGE_SIZE > d->limit) break;
        paddr_t p = (d->flags & NTOS_FS_RESERVED) ? pmm_alloc_reserved() : pmm_alloc_zeroed();
        if (!p) break;
        d->used += PAGE_SIZE;
        v->pg[v->npg++] = p;
    }
    return (uint64_t)v->npg * PAGE_SIZE;
}

/* copies between a RAM file's frames and buf: mode 0 file->buf, 1 buf->file, 2 zero the file range */
static int pg_copy(struct vnode *v, uint64_t off, void *buf, size_t n, int user, int mode)
{
    while (n) {
        uint8_t *p = (uint8_t *)P2V(v->pg[off / PAGE_SIZE]) + off % PAGE_SIZE;
        size_t c = PAGE_SIZE - off % PAGE_SIZE;
        if (c > n) c = n;
        int r = 0;
        if (mode == 0) r = out_copy(user, buf, p, c);
        else if (mode == 1) r = in_copy(user, p, buf, c);
        else memset(p, 0, c);
        if (r) return r;
        off += c;
        n -= c;
        if (buf) buf = (uint8_t *)buf + c;
    }
    return 0;
}

/* ---- open / close ------------------------------------------------------------------------ */
void file_ref(struct file *f) { __atomic_add_fetch(&f->refs, 1, __ATOMIC_SEQ_CST); }

void file_unref(struct file *f)
{
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_SEQ_CST)) return;
    if (f->sock) { int s = f->sock - 1; kfree(f); netfile_close(s); return; }
    if (f->aud) { int s = f->aud - 1; kfree(f); audiofile_close(s); return; }
    if (f->pipe) { struct kpipe *k = f->pipe; int w = f->pipe_w; kfree(f); pipe_end_closed(k, w); return; }
    struct vnode *v = f->vn;
    int wr = (f->flags & NTOS_O_WRITE) != 0;
    kfree(f);
    char cfg[PATH_MAX];
    int mirror = 0;
    mutex_lock(&vfs_mx);
    if (wr && v->type == VN_FILE && !v->unlinked && !v->fs) mirror = node_path(v, cfg, sizeof cfg) == 0 && (!strncmp(cfg, "/config/", 8) || !strncmp(cfg, "/home/", 6));
    int vi = v->vol;
    vols[vi].open--;
    if (--v->refs == 0 && v->unlinked) node_free(v);
    void *zfs = 0;
    if (vols[vi].zombie && vols[vi].open == 0) {         /* a pulled medium: the last open file is gone, free the tree */
        struct vnode *zroot = vols[vi].root;
        zfs = zroot->fs;
        free_tree(zroot);
        memset(&vols[vi], 0, sizeof vols[vi]);
    }
    mutex_unlock(&vfs_mx);
    if (zfs) diskfs_release(zfs);
    if (mirror) persist_file_closed(cfg);                    /* /config (and /home, when saving it is on) is saved to the boot medium as it is written */
}

int vfs_open(const char *cwd, const char *path, int flags, struct file **out)
{
    char abs[PATH_MAX], leaf[NAME_MAX + 2];
    int r = vfs_canon(cwd, path, abs, sizeof abs);
    if (r) return r;
    struct vnode *v, *dir;
    mutex_lock(&vfs_mx);
    r = walk(abs, 0, &v, 0);
    if (r == -NTOS_ENOENT && (flags & NTOS_O_CREATE)) {
        r = walk(abs, 1, &dir, leaf);
        if (r == 0) {
            if (is_sys(dir) || dir == ram_dir) r = -NTOS_EPERM;
            else if (!dir->fs && !has_room(dir, NODE_COST)) r = -NTOS_ENOSPC;
            else {
                v = node_new(dir, leaf, strlen(leaf), VN_FILE);
                if (!v) r = -NTOS_ENOMEM;
                else if (dir->fs && (r = disk_new(dir, v, leaf))) v = 0;
            }
        }
    } else if (r == 0) {
        if (v->type == VN_DIR && (flags & NTOS_O_WRITE)) r = -NTOS_EISDIR;
        else if (v->type != VN_DIR && (flags & NTOS_O_DIR)) r = -NTOS_ENOTDIR;
        else if (v->type == VN_FILE && (flags & NTOS_O_WRITE) && is_sys(v)) r = -NTOS_EPERM;
        else if (v->type == VN_FILE && (flags & NTOS_O_TRUNC) && (flags & NTOS_O_WRITE) && !v->rom) {
            if (v->fs) r = diskfs_truncate(v, 0);
            else { free_data(v); v->size = 0; }
            v->mtime = now_unix();
        }
    }
    if (r) { mutex_unlock(&vfs_mx); return r; }
    struct file *f = kzalloc(sizeof *f);
    if (!f) { mutex_unlock(&vfs_mx); return -NTOS_ENOMEM; }
    f->refs = 1;
    f->flags = flags & ~(NTOS_O_CREATE | NTOS_O_TRUNC);
    if (!(f->flags & (NTOS_O_READ | NTOS_O_WRITE))) f->flags |= NTOS_O_READ;
    f->vn = v;
    v->refs++;
    vols[v->vol].open++;
    mutex_unlock(&vfs_mx);
    *out = f;
    return 0;
}

/* ---- read / write / seek ------------------------------------------------------------------ */
ssize_t file_read(struct file *f, void *buf, size_t n, int user)
{
    if (f->aud) return -NTOS_EBADF;
    if (f->sock) return netfile_read(f, buf, n, user);
    if (f->pipe) return pipe_read(f, buf, n, user);
    struct vnode *v = f->vn;
    if (!(f->flags & NTOS_O_READ)) return -NTOS_EBADF;
    if (v->type == VN_DIR) return -NTOS_EISDIR;
    if (v->type == VN_DEV) {
        switch (v->dev) {
        case DEV_CONSOLE: return tty_read(buf, n, user);
        case DEV_NULL:
        case DEV_FAILW:
        case DEV_FAILR: return 0;
        case DEV_ZERO:
        case DEV_RANDOM: {
            uint8_t tmp[256];
            size_t done = 0;
            while (done < n) {
                size_t c = n - done < sizeof tmp ? n - done : sizeof tmp;
                if (v->dev == DEV_ZERO) memset(tmp, 0, c); else random_bytes(tmp, c);
                if (out_copy(user, (uint8_t *)buf + done, tmp, c)) return done ? (ssize_t)done : -NTOS_EFAULT;
                done += c;
            }
            return (ssize_t)done;
        }
        }
        return -NTOS_EIO;
    }
    mutex_lock(&vfs_mx);
    ssize_t r = 0;
    if (v->fs && f->pos < v->size) {
        uint8_t tmp[1024];
        size_t done = 0, want = v->size - f->pos < n ? v->size - f->pos : n;
        while (done < want) {
            size_t c = want - done < sizeof tmp ? want - done : sizeof tmp;
            int g = diskfs_read(v, f->pos + done, tmp, c);
            if (g <= 0) { r = done ? (ssize_t)done : -NTOS_EIO; break; }
            if (out_copy(user, (uint8_t *)buf + done, tmp, (size_t)g)) { r = done ? (ssize_t)done : -NTOS_EFAULT; break; }
            done += (size_t)g;
            r = (ssize_t)done;
        }
        if (done) f->pos += done;
    } else if (f->pos < v->size) {
        size_t c = v->size - f->pos < n ? v->size - f->pos : n;
        if (v->rom ? out_copy(user, buf, v->rom + f->pos, c) : pg_copy(v, f->pos, buf, c, user, 0)) r = -NTOS_EFAULT;
        else { f->pos += c; r = (ssize_t)c; }
    }
    mutex_unlock(&vfs_mx);
    return r;
}

/* ---- disk nodes: the FAT volume has its own lock, so a slow write never holds up the rest of the VFS ---- */
static void disk_adopt(struct vnode *v, struct vnode *dir)
{
    vols[v->vol].used -= NODE_COST;                      /* disk nodes are not charged to a RAM drive */
    v->fs = dir->fs;
    v->loaded = 1;
}

static int disk_new(struct vnode *dir, struct vnode *v, const char *leaf)   /* vfs_mx held; frees v on error */
{
    int r = diskfs_create(dir, v, leaf, v->type == VN_DIR);
    if (r) { node_detach(v); node_free(v); return r; }
    disk_adopt(v, dir);
    return 0;
}

static ssize_t disk_write(struct file *f, const void *buf, size_t n, int user)
{
    struct vnode *v = f->vn;
    mutex_lock(&vfs_mx);
    if (is_sys(v)) { mutex_unlock(&vfs_mx); return -NTOS_EPERM; }
    if (f->flags & NTOS_O_APPEND) f->pos = v->size;
    uint64_t pos = f->pos;
    mutex_unlock(&vfs_mx);
    size_t cap = n < 16384 ? n : 16384;
    uint8_t *tmp = cap ? kmalloc(cap) : 0;
    if (cap && !tmp) return -NTOS_ENOMEM;
    ssize_t done = 0;
    while ((size_t)done < n) {
        size_t c = n - (size_t)done < cap ? n - (size_t)done : cap;
        if (in_copy(user, tmp, (const uint8_t *)buf + done, c)) { if (!done) done = -NTOS_EFAULT; break; }
        int g = diskfs_write(v, pos + (uint64_t)done, tmp, c);
        if (g < 0) { if (!done) done = g; break; }
        done += g;
        if ((size_t)g < c) break;
    }
    kfree(tmp);
    if (done > 0) {
        mutex_lock(&vfs_mx);
        f->pos = pos + (uint64_t)done;
        v->mtime = now_unix();
        mutex_unlock(&vfs_mx);
    }
    return done;
}

ssize_t file_write(struct file *f, const void *buf, size_t n, int user)
{
    if (f->aud) return audiofile_write(f, buf, n, user);
    if (f->sock) return netfile_write(f, buf, n, user);
    if (f->pipe) return pipe_write(f, buf, n, user);
    struct vnode *v = f->vn;
    if (!(f->flags & NTOS_O_WRITE)) return -NTOS_EBADF;
    if (v->type == VN_DEV) {
        switch (v->dev) {
        case DEV_CONSOLE: return tty_write(buf, n, user);
        case DEV_FAILW:                             /* "echo 3 > /dev/failwrite": the 3rd block write from now fails; "echo 1 usb > /dev/failwrite": the next write to a usb* disk */
        case DEV_FAILR: {                           /* the same for reads (command line failinject only) */
            char tmp[32], pre[12];
            size_t c = n < sizeof tmp - 1 ? n : sizeof tmp - 1, i = 0, j = 0;
            if (in_copy(user, tmp, buf, c)) return -NTOS_EFAULT;
            long k = 0;
            for (; i < c && tmp[i] >= '0' && tmp[i] <= '9'; i++) k = k * 10 + (tmp[i] - '0');
            if (k <= 0) return (ssize_t)n;                  /* echo adds a second write with just the newline */
            while (i < c && tmp[i] == ' ') i++;
            while (i < c && tmp[i] > ' ' && j < sizeof pre - 1) pre[j++] = tmp[i++];
            pre[j] = 0;
            return blk_inject(v->dev == DEV_FAILW, k, pre) ? -NTOS_EPERM : (ssize_t)n;
        }
        default: return (ssize_t)n;                 /* null/zero/random swallow */
        }
    }
    if (v->type != VN_FILE) return -NTOS_EISDIR;
    if (v->rom) return -NTOS_EPERM;
    if (v->fs) return disk_write(f, buf, n, user);
    mutex_lock(&vfs_mx);
    if (f->flags & NTOS_O_APPEND) f->pos = v->size;
    ssize_t r;
    uint64_t cap;
    if (f->pos > (uint64_t)1 << 32 || n > (size_t)1 << 30) r = -NTOS_ENOSPC;
    else if ((cap = grow(v, f->pos + n)) <= f->pos) r = n ? -NTOS_ENOSPC : 0;
    else {
        if (f->pos + n > cap) n = (size_t)(cap - f->pos);       /* drive full: short write */
        if (f->pos > v->size) pg_copy(v, v->size, 0, f->pos - v->size, 0, 2);   /* hole reads as zeros */
        if (pg_copy(v, f->pos, (void *)buf, n, user, 1)) r = -NTOS_EFAULT;
        else {
            f->pos += n;
            if (f->pos > v->size) v->size = f->pos;
            v->mtime = now_unix();
            r = (ssize_t)n;
        }
    }
    mutex_unlock(&vfs_mx);
    return r;
}

int64_t file_seek(struct file *f, int64_t off, int whence)
{
    if (f->sock || f->pipe || f->aud) return -NTOS_EINVAL;
    struct vnode *v = f->vn;
    if (v->type == VN_DEV) return 0;
    int64_t base;
    mutex_lock(&vfs_mx);
    if (whence == 0) base = 0;
    else if (whence == 1) base = (int64_t)f->pos;
    else if (whence == 2) base = v->type == VN_DIR ? 0 : (int64_t)v->size;
    else { mutex_unlock(&vfs_mx); return -NTOS_EINVAL; }
    int64_t np = base + off;
    if (np < 0) { mutex_unlock(&vfs_mx); return -NTOS_EINVAL; }
    f->pos = (uint64_t)np;
    mutex_unlock(&vfs_mx);
    return np;
}

static void fill_stat(const struct vnode *v, struct ntos_stat *st)
{
    memset(st, 0, sizeof *st);
    st->size = v->type == VN_FILE ? v->size : 0;
    st->mode = (v->type == VN_DIR ? NTOS_S_DIR : NTOS_S_FILE) | (is_sys(v) ? NTOS_S_RO : 0);
    st->mtime = v->mtime;
}

int file_stat(struct file *f, struct ntos_stat *st)
{
    if (f->sock || f->pipe || f->aud) return -NTOS_EINVAL;
    mutex_lock(&vfs_mx);
    fill_stat(f->vn, st);
    mutex_unlock(&vfs_mx);
    return 0;
}

int vfs_stat(const char *cwd, const char *path, struct ntos_stat *st)
{
    char abs[PATH_MAX];
    struct vnode *v;
    int r = vfs_canon(cwd, path, abs, sizeof abs);
    if (r) return r;
    mutex_lock(&vfs_mx);
    r = walk(abs, 0, &v, 0);
    if (!r) fill_stat(v, st);
    mutex_unlock(&vfs_mx);
    return r;
}

/* fills up to `max` entries starting at f->pos; returns the count (0 = end) */
int file_readdir(struct file *f, struct ntos_dirent *ents, size_t max)
{
    if (f->sock || f->pipe || f->aud) return -NTOS_ENOTDIR;
    if (f->vn->type != VN_DIR) return -NTOS_ENOTDIR;
    mutex_lock(&vfs_mx);
    dir_load(f->vn);
    struct vnode *c = f->vn->child;
    for (uint64_t i = 0; c && i < f->pos; i++) c = c->sibling;
    size_t n = 0;
    for (; c && n < max; c = c->sibling, n++) {
        memset(&ents[n], 0, sizeof ents[n]);
        strncpy(ents[n].name, c->name, sizeof ents[n].name - 1);
        ents[n].mode = (c->type == VN_DIR ? NTOS_S_DIR : NTOS_S_FILE) | (is_sys(c) ? NTOS_S_RO : 0);
        ents[n].size = c->type == VN_FILE ? c->size : 0;
    }
    f->pos += n;
    mutex_unlock(&vfs_mx);
    return (int)n;
}

/* ---- namespace changes --------------------------------------------------------------------- */
int vfs_mkdir(const char *cwd, const char *path)
{
    char abs[PATH_MAX], leaf[NAME_MAX + 2];
    struct vnode *dir;
    int r = vfs_canon(cwd, path, abs, sizeof abs);
    if (r) return r;
    mutex_lock(&vfs_mx);
    r = walk(abs, 1, &dir, leaf);
    if (!r) {
        if (is_sys(dir) || dir == ram_dir) r = -NTOS_EPERM;
        else if (find_child(dir, leaf, strlen(leaf))) r = -NTOS_EEXIST;
        else if (!dir->fs && !has_room(dir, NODE_COST)) r = -NTOS_ENOSPC;
        else {
            struct vnode *nd = node_new(dir, leaf, strlen(leaf), VN_DIR);
            if (!nd) r = -NTOS_ENOMEM;
            else if (dir->fs) r = disk_new(dir, nd, leaf);
        }
    }
    mutex_unlock(&vfs_mx);
    if (!r) persist_mkdir(abs);
    return r;
}

int vfs_unlink(const char *cwd, const char *path)
{
    char abs[PATH_MAX];
    struct vnode *v;
    int r = vfs_canon(cwd, path, abs, sizeof abs);
    if (r) return r;
    mutex_lock(&vfs_mx);
    r = walk(abs, 0, &v, 0);
    if (!r) {
        if (v == root || v == ram_dir || v->volroot || is_sys(v) || v->type == VN_DEV || !strcmp(abs, "/dev") || !strcmp(abs, "/sys")) r = -NTOS_EPERM;
        else if (v->type == VN_DIR && v->child) r = -NTOS_ENOTEMPTY;
        else if (v->fs && v->refs) r = -NTOS_EBUSY;               /* FAT can't keep an unlinked file alive */
        else if (v->fs && (r = diskfs_remove(v))) { }
        else {
            node_detach(v);
            if (v->refs) v->unlinked = 1; else node_free(v);
        }
    }
    mutex_unlock(&vfs_mx);
    if (!r) persist_removed(abs);
    return r;
}

int vfs_rename(const char *cwd, const char *from, const char *to)
{
    char a[PATH_MAX], b[PATH_MAX], leaf[NAME_MAX + 2];
    struct vnode *v, *dir;
    int r = vfs_canon(cwd, from, a, sizeof a);
    if (!r) r = vfs_canon(cwd, to, b, sizeof b);
    if (r) return r;
    mutex_lock(&vfs_mx);
    r = walk(a, 0, &v, 0);
    if (!r) r = walk(b, 1, &dir, leaf);
    if (!r) {
        if (v == root || v == ram_dir || v->volroot || dir == ram_dir || is_sys(v) || is_sys(dir) || v->type == VN_DEV || !strcmp(a, "/dev")) r = -NTOS_EPERM;
        else if (v->vol != dir->vol) r = -NTOS_EXDEV;         /* across drives: copy + delete instead */
        else {
            for (struct vnode *p = dir; p; p = p->parent) if (p == v) r = -NTOS_EINVAL;   /* into itself */
            struct vnode *ex = find_child(dir, leaf, strlen(leaf));
            if (!r && ex == v) r = 0;
            else if (!r && ex) r = -NTOS_EEXIST;
            if (!r && ex != v && v->fs && v->refs) r = -NTOS_EBUSY;
            if (!r && ex != v && v->fs) r = diskfs_rename(v, dir, leaf);
            if (!r && ex != v) {
                char *nn = kmalloc(strlen(leaf) + 1);
                if (!nn) r = -NTOS_ENOMEM;
                else {
                    strcpy(nn, leaf);
                    node_detach(v);
                    kfree(v->name);
                    v->name = nn;
                    v->parent = dir;
                    struct vnode **pp = &dir->child;
                    while (*pp) pp = &(*pp)->sibling;
                    *pp = v;
                    v->sibling = 0;
                }
            }
        }
    }
    mutex_unlock(&vfs_mx);
    if (!r) persist_renamed(a, b);
    return r;
}

void *vfs_read_all(const char *cwd, const char *path, size_t *size)
{
    struct file *f;
    if (vfs_open(cwd, path, NTOS_O_READ, &f)) return 0;
    if (f->vn->type != VN_FILE) { file_unref(f); return 0; }
    size_t sz = f->vn->size;
    uint8_t *buf = kmalloc(sz ? sz : 1);
    if (buf) {
        size_t got = 0;
        while (got < sz) {
            ssize_t r = file_read(f, buf + got, sz - got, 0);
            if (r <= 0) break;
            got += (size_t)r;
        }
        if (got != sz) { kfree(buf); buf = 0; }
    }
    file_unref(f);
    if (buf) *size = sz;
    return buf;
}

const uint8_t *vfs_rom_data(struct file *f, size_t *size)
{
    if (f->sock || f->pipe || f->aud || f->vn->type != VN_FILE || !f->vn->rom) return 0;
    *size = f->vn->size;
    return f->vn->rom;
}

/* ---- mounting ------------------------------------------------------------------------------ */
static struct vnode *mkpath(struct vnode *dir, const char *path)      /* creates missing directories */
{
    const char *p = path;
    while (*p) {
        const char *e = p;
        while (*e && *e != '/') e++;
        struct vnode *c = find_child(dir, p, (size_t)(e - p));
        if (!c) c = node_new(dir, p, (size_t)(e - p), VN_DIR);
        if (!c) return 0;
        dir = c;
        p = *e ? e + 1 : e;
    }
    return dir;
}

static void mount_ntrd(struct vnode *mnt, const uint8_t *img, uint64_t size)
{
    const struct ntrd_header *h = (const struct ntrd_header *)img;
    if (size < sizeof *h || h->magic != NTRD_MAGIC || h->version != NTRD_VERSION || h->total_size > size ||
        h->entry_count > 65536 || sizeof *h + (uint64_t)h->entry_count * sizeof(struct ntrd_entry) > h->total_size ||
        (uint64_t)h->strtab_offset + h->strtab_size > h->total_size) {
        kprintf("NTOS: vfs: ramdisk is not a valid NTRD image\n");
        return;
    }
    const struct ntrd_entry *e = (const struct ntrd_entry *)(img + sizeof *h);
    const char *strtab = (const char *)img + h->strtab_offset;
    for (uint32_t i = 0; i < h->entry_count; i++) {
        if (e[i].name_offset >= h->strtab_size) continue;
        const char *name = strtab + e[i].name_offset;
        if (e[i].flags & NTRD_FLAG_DIR) { mkpath(mnt, name); continue; }
        if ((e[i].flags & NTRD_FLAG_COMPRESSED) || (uint64_t)e[i].data_offset + e[i].size > h->total_size) {
            kprintf("NTOS: vfs: skipping %s (compressed or out of range)\n", name);
            continue;
        }
        const char *slash = strrchr(name, '/');
        struct vnode *dir = mnt;
        if (slash) {
            char dn[PATH_MAX];
            size_t l = (size_t)(slash - name);
            if (l >= sizeof dn) continue;
            memcpy(dn, name, l);
            dn[l] = 0;
            dir = mkpath(mnt, dn);
        }
        if (!dir) continue;
        const char *leaf = slash ? slash + 1 : name;
        struct vnode *f = node_new(dir, leaf, strlen(leaf), VN_FILE);
        if (!f) continue;
        f->rom = img + e[i].data_offset;
        f->size = e[i].size;
        sys_files++;
    }
    /* everything below the mount point is read-only */
    mnt->ro = 1;
}

static void mkdev(struct vnode *dir, const char *name, int dev)
{
    struct vnode *v = node_new(dir, name, strlen(name), VN_DEV);
    if (v) v->dev = (uint8_t)dev;
}

/* ---- RAM drives ---------------------------------------------------------------------------- */
static void vol_set(int i, const char *name, const char *path, struct vnode *mnt, uint64_t limit, uint32_t flags)
{
    struct volume *d = &vols[i];
    d->live = 1;
    d->flags = flags;
    strncpy(d->name, name, sizeof d->name - 1);
    strncpy(d->path, path, sizeof d->path - 1);
    d->limit = limit;
    d->root = mnt;
    if (mnt != root) {                      /* the mount point itself stays charged to its parent */
        mnt->vol = (uint8_t)i;
        mnt->volroot = 1;
    }
}

static int vol_find(const char *name)
{
    for (int i = 0; i < MAX_VOLS; i++)
        if (vols[i].live && !strcmp(vols[i].name, name)) return i;
    return -1;
}

static uint64_t limits_total(void)
{
    uint64_t t = 0;
    for (int i = 0; i < MAX_VOLS; i++)
        if (vols[i].live && i != VOL_SYS) t += vols[i].limit;
    return t;
}

static void fill_statfs(const struct volume *d, struct ntos_statfs *o)
{
    memset(o, 0, sizeof *o);
    o->total = d->limit;
    o->used = d->used > d->limit ? d->limit : d->used;
    o->free = d->limit - o->used;
    if (!(d->flags & (NTOS_FS_RESERVED | NTOS_FS_RO | NTOS_FS_DISK))) {     /* on demand: also bounded by free RAM */
        uint64_t fp = pmm_free_pages(), rp = pmm_reserved_pages();
        uint64_t ram = fp > rp ? (fp - rp) * PAGE_SIZE : 0;
        if (o->free > ram) o->free = ram;
    }
    if (d->flags & NTOS_FS_DISK) {
        uint64_t t, fr;
        diskfs_statfs(d->root->fs, &t, &fr);
        o->total = t; o->free = fr; o->used = t > fr ? t - fr : 0;
    }
    o->flags = d->flags;
    memcpy(o->name, d->name, sizeof o->name);
    memcpy(o->path, d->path, sizeof o->path);
}

int vfs_statfs(const char *cwd, const char *path, struct ntos_statfs *out)
{
    char abs[PATH_MAX];
    struct vnode *v;
    int r = vfs_canon(cwd, path, abs, sizeof abs);
    if (r) return r;
    mutex_lock(&vfs_mx);
    r = walk(abs, 0, &v, 0);
    if (!r) fill_statfs(&vols[v->vol], out);
    mutex_unlock(&vfs_mx);
    return r;
}

int vfs_drive_get(int idx, struct ntos_statfs *out)
{
    int r = -NTOS_ENOENT;
    mutex_lock(&vfs_mx);
    for (int i = 0; i < MAX_VOLS; i++)
        if (vols[i].live && !vols[i].zombie && idx-- == 0) { fill_statfs(&vols[i], out); r = 0; break; }
    mutex_unlock(&vfs_mx);
    return r;
}

static int valid_drive_name(const char *n)
{
    size_t l = strlen(n);
    if (!l || l > 15) return 0;
    for (; *n; n++)
        if (!((*n >= 'a' && *n <= 'z') || (*n >= '0' && *n <= '9') || *n == '_' || *n == '-')) return 0;
    return 1;
}

static int drive_resize(struct volume *d, uint64_t size)
{
    if (d->flags & (NTOS_FS_RO | NTOS_FS_DISK)) return -NTOS_EPERM;
    if (size < d->used) return -NTOS_EBUSY;
    if (limits_total() - d->limit + size > drive_budget) return -NTOS_ENOSPC;
    if (d->flags & NTOS_FS_RESERVED) {
        uint64_t oldp = d->limit / PAGE_SIZE, newp = size / PAGE_SIZE;
        if (newp > oldp && pmm_reserve(newp - oldp, KEEP_FREE_PAGES)) return -NTOS_ENOMEM;
        if (newp < oldp) pmm_unreserve(oldp - newp);
    }
    d->limit = size;
    return 0;
}

int vfs_ramdrive_create(const char *name, uint64_t size, uint32_t flags)
{
    if (flags & ~(uint32_t)(NTOS_RD_RESERVE | NTOS_RD_RESIZE) || size > ((uint64_t)1 << 40)) return -NTOS_EINVAL;
    size = (size + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    int r;
    mutex_lock(&vfs_mx);
    int i = vol_find(name);
    if (flags & NTOS_RD_RESIZE) {
        r = i < 0 ? -NTOS_ENOENT : size < MIN_DRIVE ? -NTOS_EINVAL : drive_resize(&vols[i], size);
        if (!r) kprintf("NTOS: ramdrive %s resized to %llu KiB\n", name, (unsigned long long)(size >> 10));
        mutex_unlock(&vfs_mx);
        return r;
    }
    if (!valid_drive_name(name) || size < MIN_DRIVE) r = -NTOS_EINVAL;
    else if (i >= 0 || find_child(ram_dir, name, strlen(name))) r = -NTOS_EEXIST;
    else if (limits_total() + size > drive_budget) r = -NTOS_ENOSPC;
    else if (!has_room(ram_dir, NODE_COST)) r = -NTOS_ENOSPC;
    else {
        r = -NTOS_ENOSPC;                   /* no free slot */
        for (i = VOL_FIRST_USER; i < MAX_VOLS; i++) if (!vols[i].live) { r = 0; break; }
        if (!r && (flags & NTOS_RD_RESERVE) && pmm_reserve(size / PAGE_SIZE, KEEP_FREE_PAGES)) r = -NTOS_ENOMEM;
        if (!r) {
            struct vnode *mnt = node_new(ram_dir, name, strlen(name), VN_DIR);
            if (!mnt) {
                if (flags & NTOS_RD_RESERVE) pmm_unreserve(size / PAGE_SIZE);
                r = -NTOS_ENOMEM;
            } else {
                char path[48] = "/ram/";
                strcpy(path + 5, name);
                memset(&vols[i], 0, sizeof vols[i]);
                vol_set(i, name, path, mnt, size, NTOS_FS_RAM | NTOS_FS_USER | ((flags & NTOS_RD_RESERVE) ? NTOS_FS_RESERVED : 0));
                kprintf("NTOS: ramdrive %s created: %llu KiB%s\n", name, (unsigned long long)(size >> 10),
                        (flags & NTOS_RD_RESERVE) ? " reserved" : "");
            }
        }
    }
    mutex_unlock(&vfs_mx);
    return r;
}

static void free_tree(struct vnode *v)
{
    while (v->child) {
        struct vnode *c = v->child;
        v->child = c->sibling;
        free_tree(c);
    }
    node_free(v);
}

int vfs_ramdrive_destroy(const char *name)
{
    int r = 0;
    mutex_lock(&vfs_mx);
    int i = vol_find(name);
    if (i < 0) r = -NTOS_ENOENT;
    else if (!(vols[i].flags & NTOS_FS_USER)) r = -NTOS_EPERM;
    else if (vols[i].open) r = -NTOS_EBUSY;
    else {
        struct volume *d = &vols[i];
        struct vnode *mnt = d->root;
        node_detach(mnt);
        free_tree(mnt);                     /* reserved frames go back into the reservation... */
        if (d->flags & NTOS_FS_RESERVED) pmm_unreserve(d->limit / PAGE_SIZE);   /* ...which ends here */
        kprintf("NTOS: ramdrive %s destroyed\n", name);
        memset(d, 0, sizeof *d);
    }
    mutex_unlock(&vfs_mx);
    return r;
}

/* ---- disk volumes ------------------------------------------------------------------------ */
struct vnode *vfs_disk_mount(const char *name, void *fs, uint32_t flags)
{
    struct vnode *m = 0;
    mutex_lock(&vfs_mx);
    int slot = -1;
    for (int i = VOL_FIRST_USER; i < MAX_VOLS; i++) if (!vols[i].live) { slot = i; break; }
    if (slot >= 0 && vol_find(name) >= 0) slot = -1;
    if (slot >= 0 && find_child(root, name, strlen(name)) == 0) {
        m = node_new(root, name, strlen(name), VN_DIR);
        if (m) {
            char path[48] = "/";
            strncat(path, name, sizeof path - 2);
            m->fs = fs;
            m->ro = (flags & NTOS_FS_RO) != 0;
            charge_vol(m)->used -= NODE_COST;              /* disk nodes are not charged to RAM drives */
            m->fs = fs;
            vol_set(slot, name, path, m, 0, flags | NTOS_FS_DISK);
        }
    }
    mutex_unlock(&vfs_mx);
    return m;
}

/* Unmounts a removable-medium volume (/usb, /usb2, ..., /cdrom, /cdrom2, ...): the name is free at once and lookups fail. 1 = the tree is freed (*fs is
 * the volume to release), 0 = files are still open: the tree is freed when the last one closes (diskfs_release then), -ENOENT. */
int vfs_disk_unmount(const char *name, void **fs)
{
    int r = -NTOS_ENOENT;
    mutex_lock(&vfs_mx);
    int i = vol_find(name);
    if (i >= 0 && (vols[i].flags & NTOS_FS_DISK) && (!strncmp(name, "usb", 3) || !strcmp(name, "floppy") || !strcmp(name, "disk") || !strncmp(name, "cdrom", 5))) {
        struct volume *d = &vols[i];
        struct vnode *mnt = d->root;
        *fs = mnt->fs;
        node_detach(mnt);
        d->name[0] = 0;
        d->path[0] = 0;
        if (d->open == 0) { free_tree(mnt); memset(d, 0, sizeof *d); r = 1; }
        else { d->zombie = 1; r = 0; }
    }
    mutex_unlock(&vfs_mx);
    return r;
}

/* Is a file open on the disk volume `name`? Returns the count of open files and the first one's path. Directory handles do not count
 * (nothing can be lost through one). skip_persist: the boot disk's /CONFIG and /HOME trees are the save queue's own business. */
static int under(const char *p, const char *dir)                    /* p is dir itself or inside it (case-insensitive, whole path component) */
{
    size_t n = strlen(dir);
    for (size_t k = 0; k < n; k++) {
        char x = p[k], y = dir[k];
        if (x >= 'a' && x <= 'z') x = (char)(x - 32);
        if (y >= 'a' && y <= 'z') y = (char)(y - 32);
        if (x != y) return 0;
    }
    return p[n] == 0 || p[n] == '/';
}

static int busy_walk(struct vnode *v, int skip, char *path, size_t psz, char *tmp, int depth)
{
    int n = 0;
    if (depth > 40) return 0;
    for (struct vnode *c = v->child; c; c = c->sibling) {
        if (c->refs && c->type != VN_DIR && node_path(c, tmp, PATH_MAX) == 0 && !(skip && (under(tmp, "/disk/CONFIG") || under(tmp, "/disk/HOME")))) {
            if (path && !path[0]) { strncpy(path, tmp, psz - 1); path[psz - 1] = 0; }
            n++;
        }
        n += busy_walk(c, skip, path, psz, tmp, depth + 1);
    }
    return n;
}

int vfs_disk_busy(const char *name, int skip_persist, char *path, size_t psz)
{
    int n = 0;
    if (path) path[0] = 0;
    char *tmp = kmalloc(PATH_MAX);
    if (!tmp) return 0;
    mutex_lock(&vfs_mx);
    int i = vol_find(name);
    if (i >= 0 && vols[i].root) n = busy_walk(vols[i].root, skip_persist, path, psz, tmp, 0);
    mutex_unlock(&vfs_mx);
    kfree(tmp);
    return n;
}

struct vnode *vfs_disk_add(struct vnode *dir, const char *name, int type, uint64_t size, uint64_t mtime, uint32_t fcl, uint32_t eidx, uint8_t nlfn)
{
    struct vnode *v = node_new(dir, name, strlen(name), type);
    if (!v) return 0;
    vols[v->vol].used -= NODE_COST;
    v->fs = dir->fs;
    v->fcl = fcl;
    v->fidx = eidx;
    v->fnl = nlfn;
    v->loaded = 0;
    v->size = (size_t)size;
    v->mtime = mtime ? mtime : v->mtime;
    return v;
}

static int sync_all(void)
{
    int err = 0;
    persist_flush();                                          /* queued /config saves first */
    for (int i = 0; i < MAX_VOLS; i++)
        if (vols[i].live && (vols[i].flags & NTOS_FS_DISK)) { int e = diskfs_sync(vols[i].root->fs); if (e && !err) err = e; }
    return err;
}

void vfs_sync(void) { sync_all(); }

int vfs_sync_report(void)
{
    int err = sync_all();
    int pend = persist_take_error();                          /* a background save that failed (and was retried), or a sync of the worker's */
    return err ? err : pend;
}

void vfs_init(void)
{
    boot_unix = rtc_unix_time();
    vols[VOL_ROOT].limit = ~0ull;           /* unlimited while the boot tree is built */
    vols[VOL_SYS].limit = ~0ull;
    root = node_new(0, "", 0, VN_DIR);
    struct vnode *dev = node_new(root, "dev", 3, VN_DIR);
    mkdev(dev, "console", DEV_CONSOLE);
    mkdev(dev, "null", DEV_NULL);
    mkdev(dev, "zero", DEV_ZERO);
    mkdev(dev, "random", DEV_RANDOM);
    mkdev(dev, "failwrite", DEV_FAILW);
    mkdev(dev, "failread", DEV_FAILR);
    node_new(root, "tmp", 3, VN_DIR);
    ram_dir = node_new(root, "ram", 3, VN_DIR);
    struct vnode *home = node_new(root, "home", 4, VN_DIR);
    struct vnode *sys = node_new(root, "sys", 3, VN_DIR);
    vol_set(VOL_SYS, "sys", "/sys", sys, ~0ull, NTOS_FS_RO);
    if (g_bi.ramdisk_addr && g_bi.ramdisk_size)
        mount_ntrd(sys, (const uint8_t *)P2V(g_bi.ramdisk_addr), g_bi.ramdisk_size);
    vols[VOL_SYS].used = vols[VOL_SYS].limit = g_bi.ramdisk_size;

    /* defaults: "/" gets 1/8 of RAM (>= 4 MiB), /home 1/4 (>= 8 MiB); all drives together <= 3/4 */
    uint64_t ram = pmm_total_pages() * PAGE_SIZE;
    drive_budget = ram / 4 * 3;
    uint64_t rl = ram / 8 < (4ull << 20) ? (4ull << 20) : ram / 8;
    uint64_t hl = ram / 4 < (8ull << 20) ? (8ull << 20) : ram / 4;
    rl &= ~(uint64_t)(PAGE_SIZE - 1);
    hl &= ~(uint64_t)(PAGE_SIZE - 1);
    vol_set(VOL_ROOT, "root", "/", root, rl, NTOS_FS_RAM);
    if (home) vol_set(VOL_HOME, "home", "/home", home, hl, NTOS_FS_RAM);
    kprintf("NTOS: drives: root=%lluK home=%lluK budget=%lluK\n", (unsigned long long)(rl >> 10),
            (unsigned long long)(hl >> 10), (unsigned long long)(drive_budget >> 10));
}

int vfs_sys_files(void) { return sys_files; }
