/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "hostfs.h"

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

static int h_rename(void *c, const char *from, const char *to)
{
    char a[MAX_PATH], b[MAX_PATH];
    int r = map(c, from, a, sizeof a);
    if (r) return r;
    r = map(c, to, b, sizeof b);
    if (r) return r;
    if (fs_path_readonly(from) || fs_path_readonly(to)) return -NTOS_EPERM;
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
    /* /sys is created behind the backend's back (it is read-only to the apps) */
    char sys[MAX_PATH];
    snprintf(sys, sizeof sys, "%s\\sys", h->root);
    CreateDirectoryA(sys, NULL);
    static const char *const files[][2] = { { "README.txt", "NTOS system files.\nThis folder is read-only.\n" }, { "version.txt", "NTOS 0.0.1\n" } };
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
