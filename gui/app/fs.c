/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "fs.h"

static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

int fs_path_readonly(const char *p)
{
    return p && p[0] == '/' && p[1] == 's' && p[2] == 'y' && p[3] == 's' && (p[4] == 0 || p[4] == '/');
}

const char *fs_base(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++) if (*p == '/' && p[1]) b = p + 1;
    return b;
}

const char *fs_ext(const char *name)
{
    const char *dot = 0;
    for (const char *p = name; *p; p++) if (*p == '.') dot = p;
    return dot && dot != name ? dot + 1 : "";
}

int fs_dirname(const char *path, char *out, size_t cap)
{
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') n--;
    while (n > 1 && path[n - 1] != '/') n--;
    if (n > 1) n--;                     /* drop the slash unless it is the root */
    if (n + 1 > cap) return -NTOS_EINVAL;
    memcpy(out, path, n); out[n] = 0;
    if (!n) { out[0] = '/'; out[1] = 0; }
    return 0;
}

int fs_join(char *out, size_t cap, const char *dir, const char *name)
{
    size_t d = strlen(dir), n = strlen(name);
    int slash = !(d == 1 && dir[0] == '/') && d > 0;
    if (d + (size_t)slash + n + 1 > cap) return -NTOS_EINVAL;
    memcpy(out, dir, d);
    if (slash) out[d++] = '/';
    memcpy(out + d, name, n + 1);
    return 0;
}

int fs_ext_is(const char *name, const char *list)
{
    const char *e = fs_ext(name);
    size_t n = strlen(e);
    if (!n) return 0;
    const char *p = list;
    while (*p) {
        const char *q = p;
        while (*q && *q != ',') q++;
        if ((size_t)(q - p) == n) {
            size_t i = 0;
            while (i < n && lc((unsigned char)e[i]) == lc((unsigned char)p[i])) i++;
            if (i == n) return 1;
        }
        p = *q ? q + 1 : q;
    }
    return 0;
}

int fs_read_file(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *path, char **data, size_t *len)
{
    struct fs_stat st;
    int r = fs->stat(fs->ctx, path, &st);
    if (r < 0) return r;
    if (st.is_dir) return -NTOS_EISDIR;
    if (st.size > (1u << 30)) return -NTOS_ENOMEM;
    int fd = fs->open(fs->ctx, path, FS_READ);
    if (fd < 0) return fd;
    size_t cap = (size_t)st.size + 1, got = 0;
    char *buf = ra(rctx, 0, cap);
    if (!buf) { fs->close(fs->ctx, fd); return -NTOS_ENOMEM; }
    for (;;) {
        if (got + 1 >= cap) {                          /* file grew while reading */
            char *nb = ra(rctx, buf, cap * 2);
            if (!nb) { ra(rctx, buf, 0); fs->close(fs->ctx, fd); return -NTOS_ENOMEM; }
            buf = nb; cap *= 2;
        }
        long n = fs->read(fs->ctx, fd, buf + got, cap - 1 - got);
        if (n < 0) { ra(rctx, buf, 0); fs->close(fs->ctx, fd); return (int)n; }
        if (n == 0) break;
        got += (size_t)n;
    }
    fs->close(fs->ctx, fd);
    buf[got] = 0;
    *data = buf; *len = got;
    return 0;
}

int fs_write_file(const struct app_fs *fs, const char *path, const void *data, size_t len)
{
    if (fs_path_readonly(path)) return -NTOS_EPERM;
    int fd = fs->open(fs->ctx, path, FS_WRITE);
    if (fd < 0) return fd;
    const char *p = data;
    while (len) {
        long n = fs->write(fs->ctx, fd, p, len);
        if (n <= 0) { fs->close(fs->ctx, fd); return n < 0 ? (int)n : -NTOS_EIO; }
        p += n; len -= (size_t)n;
    }
    fs->close(fs->ctx, fd);
    return 0;
}

/* ---- directory listing ---- */
struct list_ctx { fs_realloc_fn ra; void *rctx; struct fs_dirent *v; int n, cap, err; };

static int list_cb(void *u, const struct fs_dirent *e)
{
    struct list_ctx *c = u;
    if (c->n == c->cap) {
        int nc = c->cap ? c->cap * 2 : 32;
        struct fs_dirent *nv = c->ra(c->rctx, c->v, (size_t)nc * sizeof *nv);
        if (!nv) { c->err = -NTOS_ENOMEM; return 1; }
        c->v = nv; c->cap = nc;
    }
    c->v[c->n++] = *e;
    return 0;
}

static int cmp_ent(const struct fs_dirent *a, const struct fs_dirent *b)
{
    if (a->st.is_dir != b->st.is_dir) return a->st.is_dir ? -1 : 1;
    const char *x = a->name, *y = b->name;
    while (*x && lc((unsigned char)*x) == lc((unsigned char)*y)) { x++; y++; }
    int d = lc((unsigned char)*x) - lc((unsigned char)*y);
    return d ? d : (int)(unsigned char)*x - (int)(unsigned char)*y;
}

static void sort_ents(struct fs_dirent *v, int n)          /* heap-free merge-less shell sort */
{
    for (int gap = n / 2; gap > 0; gap /= 2)
        for (int i = gap; i < n; i++) {
            struct fs_dirent t = v[i];
            int j = i;
            for (; j >= gap && cmp_ent(&v[j - gap], &t) > 0; j -= gap) v[j] = v[j - gap];
            v[j] = t;
        }
}

int fs_list_dir(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *path, struct fs_dirent **out, int *n)
{
    struct list_ctx c = { ra, rctx, 0, 0, 0, 0 };
    int r = fs->readdir(fs->ctx, path, list_cb, &c);
    if (r < 0 || c.err) { if (c.v) ra(rctx, c.v, 0); return r < 0 ? r : c.err; }
    sort_ents(c.v, c.n);
    *out = c.v; *n = c.n;
    return 0;
}

int fs_remove_tree(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *path)
{
    if (fs_path_readonly(path)) return -NTOS_EPERM;
    struct fs_stat st;
    int r = fs->stat(fs->ctx, path, &st);
    if (r < 0) return r;
    if (st.is_dir) {
        struct fs_dirent *v; int n;
        r = fs_list_dir(fs, ra, rctx, path, &v, &n);
        if (r < 0) return r;
        for (int i = 0; i < n && r == 0; i++) {
            char sub[FS_PATH_MAX];
            if (fs_join(sub, sizeof sub, path, v[i].name)) r = -NTOS_EINVAL;
            else r = fs_remove_tree(fs, ra, rctx, sub);
        }
        ra(rctx, v, 0);
        if (r < 0) return r;
    }
    return fs->unlink(fs->ctx, path);
}

static int copy_file(const struct app_fs *fs, const char *from, const char *to)
{
    int in = fs->open(fs->ctx, from, FS_READ);
    if (in < 0) return in;
    int out = fs->open(fs->ctx, to, FS_WRITE);
    if (out < 0) { fs->close(fs->ctx, in); return out; }
    char buf[2048];
    int r = 0;
    for (;;) {
        long n = fs->read(fs->ctx, in, buf, sizeof buf);
        if (n < 0) { r = (int)n; break; }
        if (n == 0) break;
        const char *p = buf;
        long left = n;
        while (left > 0) {
            long w = fs->write(fs->ctx, out, p, (size_t)left);
            if (w <= 0) { r = w < 0 ? (int)w : -NTOS_EIO; left = 0; n = 0; break; }
            p += w; left -= w;
        }
        if (r) break;
    }
    fs->close(fs->ctx, in); fs->close(fs->ctx, out);
    return r;
}

static int copy_tree(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *from, const char *to, int depth)
{
    struct fs_stat st;
    int r = fs->stat(fs->ctx, from, &st);
    if (r < 0) return r;
    if (!st.is_dir) return copy_file(fs, from, to);
    if (depth > 8) return -NTOS_EINVAL;
    r = fs->mkdir(fs->ctx, to);
    if (r < 0) return r;
    struct fs_dirent *v; int n;
    r = fs_list_dir(fs, ra, rctx, from, &v, &n);
    if (r < 0) return r;
    for (int i = 0; i < n && r == 0; i++) {
        char a[FS_PATH_MAX], b[FS_PATH_MAX];
        if (fs_join(a, sizeof a, from, v[i].name) || fs_join(b, sizeof b, to, v[i].name)) r = -NTOS_EINVAL;
        else r = copy_tree(fs, ra, rctx, a, b, depth + 1);
    }
    ra(rctx, v, 0);
    return r;
}

int fs_copy_tree(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *from, const char *to)
{
    if (fs_path_readonly(to)) return -NTOS_EPERM;
    size_t n = strlen(from);
    if (!strncmp(to, from, n) && (to[n] == '/' || to[n] == 0)) return -NTOS_EINVAL;     /* into itself */
    return copy_tree(fs, ra, rctx, from, to, 0);
}

int fs_unique_name(const struct app_fs *fs, const char *dir, const char *base, const char *suffix, char *out, size_t cap)
{
    char stem[FS_NAME_MAX], path[FS_PATH_MAX];
    const char *ext = fs_ext(base);
    size_t blen = strlen(base), elen = strlen(ext), slen = strlen(suffix);
    size_t stem_len = elen ? blen - elen - 1 : blen;
    if (stem_len + slen + elen + 16 > FS_NAME_MAX) return -NTOS_EINVAL;
    memcpy(stem, base, stem_len); stem[stem_len] = 0;
    for (int i = 0; i < 1000; i++) {
        char name[FS_NAME_MAX];
        size_t k = 0;
        memcpy(name, stem, stem_len); k = stem_len;
        if (i == 0 && !slen) { /* try the plain name first when no suffix was requested */ }
        else {
            memcpy(name + k, suffix, slen); k += slen;
            if (i > 1) { char num[12]; int m = 0, v = i; char r[12]; while (v) { r[m++] = (char)('0' + v % 10); v /= 10; }
                         name[k++] = ' '; for (int q = 0; q < m; q++) num[q] = r[m - 1 - q]; memcpy(name + k, num, (size_t)m); k += (size_t)m; }
        }
        if (elen) { name[k++] = '.'; memcpy(name + k, ext, elen); k += elen; }
        name[k] = 0;
        struct fs_stat st;
        if (fs_join(path, sizeof path, dir, name)) return -NTOS_EINVAL;
        if (fs->stat(fs->ctx, path, &st) < 0) {
            if (k + 1 > cap) return -NTOS_EINVAL;
            memcpy(out, name, k + 1);
            return 0;
        }
    }
    return -NTOS_EEXIST;
}

/* ---- drives ---- */
int fs_drive_list(const struct app_fs *fs, struct fs_drive *out, int max)
{
    if (!fs->drives) return 0;
    int n = fs->drives(fs->ctx, out, max);
    return n < 0 ? 0 : n;
}

int fs_drive_of(const struct fs_drive *d, int n, const char *path)
{
    int best = -1;
    size_t bl = 0;
    for (int i = 0; i < n; i++) {
        size_t l = strlen(d[i].path);
        if (strncmp(path, d[i].path, l)) continue;
        if (l > 1 && path[l] && path[l] != '/') continue;
        if (best < 0 || l > bl) { best = i; bl = l; }
    }
    return best;
}

uint64_t fs_ram_budget_left(const struct app_fs *fs, uint64_t *budget)
{
    uint64_t total = 0, fr = 0, used = 0;
    struct fs_drive d[FS_DRIVES_MAX];
    if (!fs->ram_info || fs->ram_info(fs->ctx, &total, &fr) < 0) { if (budget) *budget = 0; return 0; }
    int n = fs_drive_list(fs, d, FS_DRIVES_MAX);
    for (int i = 0; i < n; i++) if (!(d[i].flags & FS_DRV_RO)) used += d[i].total;
    uint64_t b = total / 4 * 3;
    if (budget) *budget = b;
    return used >= b ? 0 : b - used;
}

const char *fs_error_text(int err)
{
    switch (err < 0 ? -err : err) {
    case NTOS_ENOSPC: return "Over the RAM-drive budget";
    case NTOS_ENOMEM: return "Not enough free RAM to reserve";
    case NTOS_EBUSY: return "Files are open or in use";
    case NTOS_EEXIST: return "A drive with that name exists";
    case NTOS_EINVAL: return "Invalid name or size";
    case NTOS_EPERM: return "Not allowed";
    case NTOS_ENOENT: return "No such drive";
    case NTOS_EXDEV: return "Different drive";
    default: return "Operation failed";
    }
}

void fs_format_size(uint64_t n, char *out, size_t cap)
{
    char tmp[32];
    int k = 0;
    const char *unit = " B";
    uint64_t whole = n, frac = 0;
    if (n >= 1024ull * 1024 * 1024) { whole = n >> 30; frac = (n >> 20 & 1023) * 10 / 1024; unit = " GB"; }
    else if (n >= 1024 * 1024) { whole = n >> 20; frac = (n >> 10 & 1023) * 10 / 1024; unit = " MB"; }
    else if (n >= 1024) { whole = n >> 10; frac = (n & 1023) * 10 / 1024; unit = " KB"; }
    char r[24]; int m = 0;
    if (!whole) r[m++] = '0';
    while (whole) { r[m++] = (char)('0' + whole % 10); whole /= 10; }
    while (m) tmp[k++] = r[--m];
    if (unit[1] != 'B' || unit[2]) { tmp[k++] = '.'; tmp[k++] = (char)('0' + frac); }
    for (const char *u = unit; *u; u++) tmp[k++] = *u;
    tmp[k] = 0;
    size_t l = (size_t)k + 1 > cap ? cap - 1 : (size_t)k;
    memcpy(out, tmp, l); out[l] = 0;
}

void fs_format_time(uint32_t t, char *out, size_t cap)
{
    if (cap < 17) { if (cap) out[0] = 0; return; }
    int64_t days = t / 86400;
    uint32_t sod = t % 86400;
    days += 719468;                                     /* civil-from-days (Howard Hinnant) */
    int64_t era = days / 146097;
    int64_t doe = days - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int d = (int)(doy - (153 * mp + 2) / 5 + 1);
    int m = (int)(mp < 10 ? mp + 3 : mp - 9);
    if (m <= 2) y++;
    int hh = (int)(sod / 3600), mm = (int)(sod % 3600 / 60);
    int yy = (int)y;
    char s[17] = { (char)('0' + yy / 1000 % 10), (char)('0' + yy / 100 % 10), (char)('0' + yy / 10 % 10), (char)('0' + yy % 10), '-',
                   (char)('0' + m / 10), (char)('0' + m % 10), '-', (char)('0' + d / 10), (char)('0' + d % 10), ' ',
                   (char)('0' + hh / 10), (char)('0' + hh % 10), ':', (char)('0' + mm / 10), (char)('0' + mm % 10), 0 };
    memcpy(out, s, 17);
}
