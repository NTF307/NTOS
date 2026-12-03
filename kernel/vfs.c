/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* VFS: nodes form one tree. "/" and everything below it except "/sys" is RAM
 * (files grow with kmalloc); "/sys" is built from the NTRD ramdisk image whose
 * file data stays where the loader put it (zero-copy, read-only). One mutex
 * serialises tree changes and RAM-file I/O; device nodes bypass it so a
 * blocking console read never holds the lock. */
#include "vfs.h"
#include <ntos/ramdisk.h>

#define NAME_MAX 55
#define PATH_MAX 256

static struct mutex vfs_mx = MUTEX_INIT;
static struct vnode *root;
static int sys_files;
static uint64_t boot_unix;
uint64_t rtc_unix_time(void);

static uint64_t now_unix(void) { return boot_unix + time_ms() / 1000; }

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
    v->mtime = now_unix();
    if (parent) {                                   /* append, keeping creation order */
        struct vnode **pp = &parent->child;
        while (*pp) pp = &(*pp)->sibling;
        *pp = v;
        parent->mtime = v->mtime;
    }
    return v;
}

static void node_free(struct vnode *v)
{
    if (!v->rom) kfree(v->data);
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

static struct vnode *find_child(struct vnode *dir, const char *name, size_t len)
{
    for (struct vnode *c = dir->child; c; c = c->sibling)
        if (strlen(c->name) == len && !memcmp(c->name, name, len)) return c;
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

static int grow(struct vnode *v, size_t need)
{
    if (need <= v->cap) return 0;
    size_t nc = v->cap ? v->cap : 256;
    while (nc < need) nc *= 2;
    uint8_t *nd = kmalloc(nc);
    if (!nd) return -NTOS_ENOSPC;
    if (v->size) memcpy(nd, v->data, v->size);
    kfree(v->data);
    v->data = nd;
    v->cap = nc;
    return 0;
}

/* ---- open / close ------------------------------------------------------------------------ */
void file_ref(struct file *f) { __atomic_add_fetch(&f->refs, 1, __ATOMIC_SEQ_CST); }

void file_unref(struct file *f)
{
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_SEQ_CST)) return;
    if (f->sock) { int s = f->sock - 1; kfree(f); netfile_close(s); return; }
    if (f->pipe) { struct kpipe *k = f->pipe; int w = f->pipe_w; kfree(f); pipe_end_closed(k, w); return; }
    struct vnode *v = f->vn;
    kfree(f);
    mutex_lock(&vfs_mx);
    if (--v->refs == 0 && v->unlinked) node_free(v);
    mutex_unlock(&vfs_mx);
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
            if (is_sys(dir)) r = -NTOS_EPERM;
            else {
                v = node_new(dir, leaf, strlen(leaf), VN_FILE);
                if (!v) r = -NTOS_ENOMEM;
            }
        }
    } else if (r == 0) {
        if (v->type == VN_DIR && (flags & NTOS_O_WRITE)) r = -NTOS_EISDIR;
        else if (v->type != VN_DIR && (flags & NTOS_O_DIR)) r = -NTOS_ENOTDIR;
        else if (v->type == VN_FILE && (flags & NTOS_O_WRITE) && is_sys(v)) r = -NTOS_EPERM;
        else if (v->type == VN_FILE && (flags & NTOS_O_TRUNC) && (flags & NTOS_O_WRITE) && !v->rom) {
            v->size = 0;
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
    mutex_unlock(&vfs_mx);
    *out = f;
    return 0;
}

/* ---- read / write / seek ------------------------------------------------------------------ */
ssize_t file_read(struct file *f, void *buf, size_t n, int user)
{
    if (f->sock) return netfile_read(f, buf, n, user);
    if (f->pipe) return pipe_read(f, buf, n, user);
    struct vnode *v = f->vn;
    if (!(f->flags & NTOS_O_READ)) return -NTOS_EBADF;
    if (v->type == VN_DIR) return -NTOS_EISDIR;
    if (v->type == VN_DEV) {
        switch (v->dev) {
        case DEV_CONSOLE: return tty_read(buf, n, user);
        case DEV_NULL: return 0;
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
    const uint8_t *src = v->rom ? v->rom : v->data;
    ssize_t r = 0;
    if (f->pos < v->size) {
        size_t c = v->size - f->pos < n ? v->size - f->pos : n;
        if (out_copy(user, buf, src + f->pos, c)) r = -NTOS_EFAULT;
        else { f->pos += c; r = (ssize_t)c; }
    }
    mutex_unlock(&vfs_mx);
    return r;
}

ssize_t file_write(struct file *f, const void *buf, size_t n, int user)
{
    if (f->sock) return netfile_write(f, buf, n, user);
    if (f->pipe) return pipe_write(f, buf, n, user);
    struct vnode *v = f->vn;
    if (!(f->flags & NTOS_O_WRITE)) return -NTOS_EBADF;
    if (v->type == VN_DEV) {
        switch (v->dev) {
        case DEV_CONSOLE: return tty_write(buf, n, user);
        default: return (ssize_t)n;                 /* null/zero/random swallow */
        }
    }
    if (v->type != VN_FILE) return -NTOS_EISDIR;
    if (v->rom) return -NTOS_EPERM;
    mutex_lock(&vfs_mx);
    if (f->flags & NTOS_O_APPEND) f->pos = v->size;
    ssize_t r;
    if (f->pos > (uint64_t)1 << 30 || n > (size_t)1 << 30) r = -NTOS_ENOSPC;
    else if ((r = grow(v, f->pos + n)) == 0) {
        if (f->pos > v->size) memset(v->data + v->size, 0, f->pos - v->size);
        if (in_copy(user, v->data + f->pos, buf, n)) r = -NTOS_EFAULT;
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
    if (f->sock || f->pipe) return -NTOS_EINVAL;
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
    if (f->sock || f->pipe) return -NTOS_EINVAL;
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
    if (f->sock || f->pipe) return -NTOS_ENOTDIR;
    if (f->vn->type != VN_DIR) return -NTOS_ENOTDIR;
    mutex_lock(&vfs_mx);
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
        if (is_sys(dir)) r = -NTOS_EPERM;
        else if (find_child(dir, leaf, strlen(leaf))) r = -NTOS_EEXIST;
        else if (!node_new(dir, leaf, strlen(leaf), VN_DIR)) r = -NTOS_ENOMEM;
    }
    mutex_unlock(&vfs_mx);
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
        if (v == root || is_sys(v) || v->type == VN_DEV || !strcmp(abs, "/dev") || !strcmp(abs, "/sys")) r = -NTOS_EPERM;
        else if (v->type == VN_DIR && v->child) r = -NTOS_ENOTEMPTY;
        else {
            node_detach(v);
            if (v->refs) v->unlinked = 1; else node_free(v);
        }
    }
    mutex_unlock(&vfs_mx);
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
        if (v == root || is_sys(v) || is_sys(dir) || v->type == VN_DEV || !strcmp(a, "/dev")) r = -NTOS_EPERM;
        else {
            for (struct vnode *p = dir; p; p = p->parent) if (p == v) r = -NTOS_EINVAL;   /* into itself */
            struct vnode *ex = find_child(dir, leaf, strlen(leaf));
            if (!r && ex == v) r = 0;
            else if (!r && ex) r = -NTOS_EEXIST;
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
    if (f->sock || f->pipe || f->vn->type != VN_FILE || !f->vn->rom) return 0;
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

void vfs_init(void)
{
    boot_unix = rtc_unix_time();
    root = node_new(0, "", 0, VN_DIR);
    struct vnode *dev = node_new(root, "dev", 3, VN_DIR);
    mkdev(dev, "console", DEV_CONSOLE);
    mkdev(dev, "null", DEV_NULL);
    mkdev(dev, "zero", DEV_ZERO);
    mkdev(dev, "random", DEV_RANDOM);
    node_new(root, "tmp", 3, VN_DIR);
    struct vnode *sys = node_new(root, "sys", 3, VN_DIR);
    if (g_bi.ramdisk_addr && g_bi.ramdisk_size)
        mount_ntrd(sys, (const uint8_t *)P2V(g_bi.ramdisk_addr), g_bi.ramdisk_size);
}

int vfs_sys_files(void) { return sys_files; }
