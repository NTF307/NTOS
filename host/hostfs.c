/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "hostfs.h"
#include <ntos/version.h>

#define MAX_FD 32

struct hfs { char root[MAX_PATH]; HANDLE fd[MAX_FD]; };
static struct hfs g_hfs;

static int werr(void)
{
    switch (GetLastError()) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: return -NTOS_ENOENT;
    case ERROR_ACCESS_DENIED: return -NTOS_EPERM;
    case ERROR_ALREADY_EXISTS: case ERROR_FILE_EXISTS: return -NTOS_EEXIST;
    case ERROR_DIR_NOT_EMPTY: return -NTOS_ENOTEMPTY;
    case ERROR_DISK_FULL: return -NTOS_ENOSPC;
    case ERROR_DIRECTORY: return -NTOS_ENOTDIR;
    default: return -NTOS_EIO;
    }
}

/* NTOS path -> host path; rejects anything that could leave the sandbox */
static int map(struct hfs *h, const char *p, char *out, size_t cap)
{
    if (!p || p[0] != '/') return -NTOS_EINVAL;
    for (const char *q = p; *q; q++) if (*q == '\\' || *q == ':' || (unsigned char)*q < 0x20) return -NTOS_EINVAL;
    const char *s = p;
    while (*s) {                                       /* reject ".." components */
        while (*s == '/') s++;
        const char *e = s;
        while (*e && *e != '/') e++;
        if (e - s == 2 && s[0] == '.' && s[1] == '.') return -NTOS_EINVAL;
        s = e;
    }
    size_t rl = strlen(h->root), pl = strlen(p);
    if (rl + pl + 1 > cap) return -NTOS_EINVAL;
    memcpy(out, h->root, rl);
    memcpy(out + rl, p, pl + 1);
    for (char *q = out; *q; q++) if (*q == '/') *q = '\\';
    size_t n = strlen(out);
    while (n > rl + 1 && out[n - 1] == '\\') out[--n] = 0;
    if (n == rl) { out[n++] = '\\'; out[n] = 0; }
    return 0;
}

static uint32_t unix_time(FILETIME ft)
{
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return t < 116444736000000000ull ? 0 : (uint32_t)((t - 116444736000000000ull) / 10000000ull);
}

static int h_open(void *c, const char *path, int flags)
{
    struct hfs *h = c;
    char hp[MAX_PATH];
    int r = map(h, path, hp, sizeof hp);
    if (r) return r;
    if ((flags & FS_WRITE) && fs_path_readonly(path)) return -NTOS_EPERM;
    int slot = -1;
    for (int i = 0; i < MAX_FD; i++) if (!h->fd[i]) { slot = i; break; }
    if (slot < 0) return -NTOS_EMFILE;
    HANDLE f = (flags & FS_WRITE)
        ? CreateFileA(hp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
        : CreateFileA(hp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return werr();
    h->fd[slot] = f;
    return slot;
}

static long h_read(void *c, int fd, void *buf, size_t n)
{
    struct hfs *h = c;
    if (fd < 0 || fd >= MAX_FD || !h->fd[fd]) return -NTOS_EBADF;
    DWORD got = 0;
    if (!ReadFile(h->fd[fd], buf, (DWORD)n, &got, NULL)) return werr();
    return (long)got;
}

static long h_write(void *c, int fd, const void *buf, size_t n)
{
    struct hfs *h = c;
    if (fd < 0 || fd >= MAX_FD || !h->fd[fd]) return -NTOS_EBADF;
    DWORD put = 0;
    if (!WriteFile(h->fd[fd], buf, (DWORD)n, &put, NULL)) return werr();
    return (long)put;
}

static void h_close(void *c, int fd)
{
    struct hfs *h = c;
    if (fd < 0 || fd >= MAX_FD || !h->fd[fd]) return;
    CloseHandle(h->fd[fd]);
    h->fd[fd] = NULL;
}

static void fill_stat(struct fs_stat *st, const char *path, DWORD attr, uint64_t size, FILETIME mt)
{
    memset(st, 0, sizeof *st);
    st->is_dir = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    st->size = st->is_dir ? 0 : size;
    st->mtime = unix_time(mt);
    st->read_only = (uint8_t)(fs_path_readonly(path) ? 1 : 0);
}

static int h_stat(void *c, const char *path, struct fs_stat *st)
{
    char hp[MAX_PATH];
    int r = map(c, path, hp, sizeof hp);
    if (r) return r;
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExA(hp, GetFileExInfoStandard, &d)) return werr();
    fill_stat(st, path, d.dwFileAttributes, ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow, d.ftLastWriteTime);
    return 0;
}

static int h_readdir(void *c, const char *path, int (*cb)(void *, const struct fs_dirent *), void *user)
{
    char hp[MAX_PATH + 4];
    int r = map(c, path, hp, sizeof hp - 2);
    if (r) return r;
    size_t n = strlen(hp);
    if (hp[n - 1] != '\\') hp[n++] = '\\';
    hp[n++] = '*'; hp[n] = 0;
    WIN32_FIND_DATAA fd;
    HANDLE f = FindFirstFileA(hp, &fd);
    if (f == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : werr();
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        if (strlen(fd.cFileName) >= FS_NAME_MAX) continue;
        struct fs_dirent e;
        memset(&e, 0, sizeof e);
        strcpy(e.name, fd.cFileName);
        char full[FS_PATH_MAX];
        fs_join(full, sizeof full, path, e.name);
        fill_stat(&e.st, full, fd.dwFileAttributes, ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow, fd.ftLastWriteTime);
        if (cb(user, &e)) break;
    } while (FindNextFileA(f, &fd));
    FindClose(f);
    return 0;
}

static int h_mkdir(void *c, const char *path)
{
    char hp[MAX_PATH];
    int r = map(c, path, hp, sizeof hp);
    if (r) return r;
    if (fs_path_readonly(path)) return -NTOS_EPERM;
    return CreateDirectoryA(hp, NULL) ? 0 : werr();
}

static int h_unlink(void *c, const char *path)
{
    char hp[MAX_PATH];
    int r = map(c, path, hp, sizeof hp);
    if (r) return r;
    if (fs_path_readonly(path)) return -NTOS_EPERM;
    DWORD a = GetFileAttributesA(hp);
    if (a == INVALID_FILE_ATTRIBUTES) return werr();
    BOOL ok = (a & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryA(hp) : DeleteFileA(hp);
    return ok ? 0 : werr();
}

static void wipe(const char *dir);

/* ---- fake RAM drives: sizes are bookkeeping only, usage is measured from the sandbox tree ---- */
#define MB (1024ull * 1024)
struct hdrv { char name[16], path[48]; uint64_t total; uint32_t flags; int used_slot; };
static struct hdrv g_drv[FS_DRIVES_MAX];
static uint64_t g_ram_total = 256 * MB, g_ram_free = 200 * MB;

void hostfs_set_ram(uint64_t total, uint64_t free_ram) { g_ram_total = total; g_ram_free = free_ram; }

static uint64_t tree_bytes(const char *dir, int top)
{
    char pat[MAX_PATH];
    snprintf(pat, sizeof pat, "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE f = FindFirstFileA(pat, &fd);
    uint64_t sum = 0;
    if (f == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        if (top && (!strcmp(fd.cFileName, "sys") || !strcmp(fd.cFileName, "home") || !strcmp(fd.cFileName, "ram"))) continue;
        char p[MAX_PATH];
        snprintf(p, sizeof p, "%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) sum += 4096 + tree_bytes(p, 0);
        else sum += (((((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow) + 4095) & ~4095ull) + 0;
    } while (FindNextFileA(f, &fd));
    FindClose(f);
    return sum;
}

static void drv_init(void)
{
    memset(g_drv, 0, sizeof g_drv);
    struct hdrv *d = g_drv;
    strcpy(d->name, "root"); strcpy(d->path, "/"); d->total = 32 * MB; d->used_slot = 1; d++;
    strcpy(d->name, "sys"); strcpy(d->path, "/sys"); d->total = 1 * MB; d->flags = FS_DRV_RO; d->used_slot = 1; d++;
    strcpy(d->name, "home"); strcpy(d->path, "/home"); d->total = g_ram_total / 4; d->used_slot = 1;
}

/* a disk volume (a USB stick at /usb in the tests): listed with FS_DRV_DISK, not part of the RAM budget */
int hostfs_add_disk(const char *name, const char *path, uint64_t total)
{
    for (int i = 0; i < FS_DRIVES_MAX; i++)
        if (!g_drv[i].used_slot) {
            memset(&g_drv[i], 0, sizeof g_drv[i]);
            snprintf(g_drv[i].name, sizeof g_drv[i].name, "%s", name); snprintf(g_drv[i].path, sizeof g_drv[i].path, "%s", path);
            g_drv[i].total = total; g_drv[i].flags = FS_DRV_DISK; g_drv[i].used_slot = 1;
            return 0;
        }
    return -1;
}
int hostfs_remove_disk(const char *path)
{
    for (int i = 0; i < FS_DRIVES_MAX; i++)
        if (g_drv[i].used_slot && (g_drv[i].flags & FS_DRV_DISK) && !strcmp(g_drv[i].path, path)) { g_drv[i].used_slot = 0; return 0; }
    return -1;
}

static int drv_find(const char *name)
{
    for (int i = 0; i < FS_DRIVES_MAX; i++) if (g_drv[i].used_slot && !strcmp(g_drv[i].name, name)) return i;
    return -1;
}

static uint64_t drv_used(struct hfs *h, const struct hdrv *d)
{
    char hp[MAX_PATH];
    if (map(h, d->path, hp, sizeof hp)) return 0;
    return tree_bytes(hp, !strcmp(d->path, "/"));
}

static int h_drives(void *c, struct fs_drive *out, int max)
{
    int n = 0;
    for (int i = 0; i < FS_DRIVES_MAX && n < max; i++) {
        if (!g_drv[i].used_slot) continue;
        struct fs_drive *o = &out[n++];
        memset(o, 0, sizeof *o);
        strcpy(o->name, g_drv[i].name); strcpy(o->path, g_drv[i].path);
        o->total = g_drv[i].total; o->flags = g_drv[i].flags;
        o->used = drv_used(c, &g_drv[i]);
        if (o->used > o->total) o->used = o->total;
        o->free = o->total - o->used;
        if (!(o->flags & (FS_DRV_RESERVED | FS_DRV_RO | FS_DRV_DISK)) && o->free > g_ram_free) o->free = g_ram_free;
    }
    return n;
}

static uint64_t drv_limits(int skip)
{
    uint64_t t = 0;
    for (int i = 0; i < FS_DRIVES_MAX; i++) if (i != skip && g_drv[i].used_slot && !(g_drv[i].flags & (FS_DRV_RO | FS_DRV_DISK))) t += g_drv[i].total;
    return t;
}

static int drv_name_ok(const char *n)
{
    size_t l = strlen(n);
    if (l < 1 || l > 15) return 0;
    for (; *n; n++) if (!((*n >= 'a' && *n <= 'z') || (*n >= '0' && *n <= '9') || *n == '_' || *n == '-')) return 0;
    return 1;
}

#define KEEP_FREE (8 * MB)
static int h_dcreate(void *c, const char *name, uint64_t size, int rsv)
{
    if (!drv_name_ok(name) || size < FS_DRIVE_MIN) return -NTOS_EINVAL;
    if (drv_find(name) >= 0 || !strcmp(name, "root") || !strcmp(name, "sys") || !strcmp(name, "home")) return -NTOS_EEXIST;
    if (drv_limits(-1) + size > g_ram_total / 4 * 3) return -NTOS_ENOSPC;
    if (rsv && size + KEEP_FREE > g_ram_free) return -NTOS_ENOMEM;
    int slot = -1;
    for (int i = 0; i < FS_DRIVES_MAX; i++) if (!g_drv[i].used_slot) { slot = i; break; }
    if (slot < 0) return -NTOS_ENOSPC;
    struct hdrv *d = &g_drv[slot];
    memset(d, 0, sizeof *d);
    snprintf(d->name, sizeof d->name, "%s", name);
    snprintf(d->path, sizeof d->path, "/ram/%s", name);
    d->total = size; d->used_slot = 1; d->flags = FS_DRV_USER | (rsv ? FS_DRV_RESERVED : 0);
    char hp[MAX_PATH];
    if (!map(c, "/ram", hp, sizeof hp)) CreateDirectoryA(hp, NULL);
    if (!map(c, d->path, hp, sizeof hp)) CreateDirectoryA(hp, NULL);
    return 0;
}

static int h_dresize(void *c, const char *name, uint64_t size, int rsv)
{
    int i = drv_find(name);
    if (i < 0) return -NTOS_ENOENT;
    struct hdrv *d = &g_drv[i];
    if (d->flags & FS_DRV_RO) return -NTOS_EPERM;
    if (size < FS_DRIVE_MIN) return -NTOS_EINVAL;
    if (drv_limits(i) + size > g_ram_total / 4 * 3) return -NTOS_ENOSPC;
    if (rsv && size > d->total && size - d->total + KEEP_FREE > g_ram_free) return -NTOS_ENOMEM;
    if (size < drv_used(c, d)) return -NTOS_EBUSY;
    d->total = size;
    if (rsv) d->flags |= FS_DRV_RESERVED;
    return 0;
}

static int h_ddestroy(void *c, const char *name)
{
    int i = drv_find(name);
    if (i < 0) return -NTOS_ENOENT;
    if (!(g_drv[i].flags & FS_DRV_USER)) return -NTOS_EPERM;
    char hp[MAX_PATH];
    if (!map(c, g_drv[i].path, hp, sizeof hp)) { wipe(hp); RemoveDirectoryA(hp); }
    g_drv[i].used_slot = 0;
    return 0;
}

static int h_raminfo(void *c, uint64_t *t, uint64_t *f) { (void)c; *t = g_ram_total; *f = g_ram_free; return 0; }

static int drive_idx_of(const char *path)
{
    int best = -1;
    size_t bl = 0;
    for (int i = 0; i < FS_DRIVES_MAX; i++) {
        if (!g_drv[i].used_slot) continue;
        size_t l = strlen(g_drv[i].path);
        if (strncmp(path, g_drv[i].path, l) || (l > 1 && path[l] && path[l] != '/')) continue;
        if (best < 0 || l > bl) { best = i; bl = l; }
    }
    return best;
}

static int h_rename(void *c, const char *from, const char *to)
{
    char a[MAX_PATH], b[MAX_PATH];
    int r = map(c, from, a, sizeof a);
    if (r) return r;
    r = map(c, to, b, sizeof b);
    if (r) return r;
    if (fs_path_readonly(from) || fs_path_readonly(to)) return -NTOS_EPERM;
    if (drive_idx_of(from) != drive_idx_of(to)) return -NTOS_EXDEV;
    return MoveFileExA(a, b, 0) ? 0 : werr();
}

static void wipe(const char *dir)
{
    char pat[MAX_PATH];
    snprintf(pat, sizeof pat, "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE f = FindFirstFileA(pat, &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        char p[MAX_PATH];
        snprintf(p, sizeof p, "%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { wipe(p); RemoveDirectoryA(p); }
        else { SetFileAttributesA(p, FILE_ATTRIBUTE_NORMAL); DeleteFileA(p); }
    } while (FindNextFileA(f, &fd));
    FindClose(f);
}

static void mkdirs(const char *path)
{
    char tmp[MAX_PATH];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '\\' || *p == '/') { char c = *p; *p = 0; CreateDirectoryA(tmp, NULL); *p = c; }
    CreateDirectoryA(tmp, NULL);
}

int hostfs_reset(struct app_fs *fs, const char *root)
{
    struct hfs *h = &g_hfs;
    for (int i = 0; i < MAX_FD; i++) if (h->fd[i]) { CloseHandle(h->fd[i]); h->fd[i] = NULL; }
    char full[MAX_PATH];
    if (!GetFullPathNameA(root, sizeof full, full, NULL)) return -NTOS_EINVAL;
    size_t n = strlen(full);
    while (n > 3 && (full[n - 1] == '\\' || full[n - 1] == '/')) full[--n] = 0;
    snprintf(h->root, sizeof h->root, "%s", full);
    wipe(h->root);
    mkdirs(h->root);
    fs->ctx = h;
    fs->open = h_open; fs->read = h_read; fs->write = h_write; fs->close = h_close; fs->stat = h_stat;
    fs->readdir = h_readdir; fs->mkdir = h_mkdir; fs->unlink = h_unlink; fs->rename = h_rename;
    fs->drives = h_drives; fs->drive_create = h_dcreate; fs->drive_resize = h_dresize;
    fs->drive_destroy = h_ddestroy; fs->ram_info = h_raminfo;
    drv_init();
    /* /sys is created behind the backend's back (it is read-only to the apps) */
    char sys[MAX_PATH];
    snprintf(sys, sizeof sys, "%s\\sys", h->root);
    CreateDirectoryA(sys, NULL);
    snprintf(sys, sizeof sys, "%s\\home", h->root);
    CreateDirectoryA(sys, NULL);
    snprintf(sys, sizeof sys, "%s\\sys", h->root);
    static const char *const files[][2] = { { "README.txt", "NTOS system files.\nThis folder is read-only.\n" }, { "version.txt", "NTOS " NTOS_VERSION "\n" } };
    for (int i = 0; i < 2; i++) {
        char p[MAX_PATH];
        snprintf(p, sizeof p, "%s\\%s", sys, files[i][0]);
        FILE *f = fopen(p, "wb");
        if (f) { fputs(files[i][1], f); fclose(f); }
    }
    return 0;
}

int hostfs_hostpath(const struct app_fs *fs, const char *path, char *out, size_t cap) { return map(fs->ctx, path, out, cap); }

int hostfs_import(struct app_fs *fs, const char *host_dir, const char *dest)
{
    struct hfs *h = fs->ctx;
    char dp[MAX_PATH];
    int r = map(h, dest, dp, sizeof dp);
    if (r) return r;
    mkdirs(dp);
    char pat[MAX_PATH];
    snprintf(pat, sizeof pat, "%s\\*", host_dir);
    WIN32_FIND_DATAA fd;
    HANDLE f = FindFirstFileA(pat, &fd);
    if (f == INVALID_HANDLE_VALUE) return -NTOS_ENOENT;
    int n = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char src[MAX_PATH], dst[MAX_PATH];
        snprintf(src, sizeof src, "%s\\%s", host_dir, fd.cFileName);
        snprintf(dst, sizeof dst, "%s\\%s", dp, fd.cFileName);
        if (CopyFileA(src, dst, FALSE)) n++;
    } while (FindNextFileA(f, &fd));
    FindClose(f);
    return n;
}
