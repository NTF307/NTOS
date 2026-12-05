/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Add-on packages: read, check, install, remove, list. Format in addon.h. */
#include "addon.h"
#include <string.h>
#include "../../lib/include/prefs.h"
#include "../../lib/lzma.h"

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static uint32_t crc32_nib(uint32_t crc, const uint8_t *p, size_t n)    /* CRC-32 (zlib), 16-entry table */
{
    static const uint32_t t[16] = { 0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u,
                                    0x4DB26158u, 0x5005713Cu, 0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
                                    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu };
    crc = ~crc;
    while (n--) { crc ^= *p++; crc = (crc >> 4) ^ t[crc & 15]; crc = (crc >> 4) ^ t[crc & 15]; }
    return ~crc;
}

static void cpy(char *d, size_t cap, const char *s, size_t n)
{
    if (!cap) return;
    if (n >= cap) n = cap - 1;
    memcpy(d, s, n);
    d[n] = 0;
}

static int name_ok(const char *s)                       /* a-z 0-9 '-', 1..23 characters, not starting with '-' */
{
    size_t n = strlen(s);
    if (!n || n >= sizeof ((struct addon_info *)0)->name || s[0] == '-') return 0;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-')) return 0;
    return 1;
}

/* a relative file name inside a package: [A-Za-z0-9._-] parts joined by single '/', no "." or ".." parts */
static int rel_ok(const char *s, size_t n)
{
    if (!n || n >= FS_PATH_MAX - 64) return 0;
    size_t part = 0, start = 0;
    for (size_t i = 0; i <= n; i++) {
        char c = i < n ? s[i] : '/';
        if (c == '/') {
            if (!part) return 0;                                         /* leading '/', "a//b", trailing '/' */
            if ((part == 1 && s[start] == '.') || (part == 2 && s[start] == '.' && s[start + 1] == '.')) return 0;
            part = 0; start = i + 1;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return 0;
        if (++part >= FS_NAME_MAX) return 0;
    }
    return 1;
}

int addon_parse_manifest(const char *text, size_t n, struct addon_info *info)
{
    char buf[ADDON_MANIFEST_MAX + 33], v[96];                          /* + the "payload=" line of ADDON.INF */
    memset(info, 0, sizeof *info);
    if (!n || n > ADDON_MANIFEST_MAX + 32) return -NTOS_EINVAL;
    memcpy(buf, text, n);
    buf[n] = 0;
    if (memchr(buf, 0, n)) return -NTOS_EINVAL;
    if (ntos_pref_get(buf, "name", info->name, sizeof info->name) || !name_ok(info->name)) return -NTOS_EINVAL;
    if (ntos_pref_get(buf, "title", info->title, sizeof info->title) || !info->title[0]) return -NTOS_EINVAL;
    ntos_pref_get(buf, "version", info->version, sizeof info->version);
    ntos_pref_get(buf, "desc", info->desc, sizeof info->desc);
    info->payload = (uint32_t)ntos_pref_int(buf, "payload", 0, (int)ADDON_MAX_PAYLOAD, 0);
    for (int i = 0; i < ADDON_APPS_MAX; i++) {
        char key[8] = "app1";
        key[3] = (char)('1' + i);
        if (ntos_pref_get(buf, key, v, sizeof v)) continue;
        char *bar = strchr(v, '|');
        if (!bar || bar == v || !rel_ok(bar + 1, strlen(bar + 1)) || strlen(bar + 1) >= sizeof info->apps[0].file) return -NTOS_EINVAL;
        struct addon_app *a = &info->apps[info->napps++];
        cpy(a->label, sizeof a->label, v, (size_t)(bar - v));
        cpy(a->file, sizeof a->file, bar + 1, strlen(bar + 1));
    }
    return 0;
}

int addon_read_info(const struct app_fs *fs, const char *path, struct addon_info *info)
{
    uint8_t h[16 + ADDON_MANIFEST_MAX];
    struct fs_stat st;
    memset(info, 0, sizeof *info);
    if (fs->stat(fs->ctx, path, &st) || st.is_dir) return -NTOS_ENOENT;
    int fd = fs->open(fs->ctx, path, FS_READ);
    if (fd < 0) return fd;
    long got = 0, r;
    while (got < (long)sizeof h && (r = fs->read(fs->ctx, fd, h + got, sizeof h - (size_t)got)) > 0) got += r;
    fs->close(fs->ctx, fd);
    if (got < 16 || memcmp(h, "NPK1", 4)) return -NTOS_EINVAL;
    uint32_t m = rd32(h + 4);
    if (!m || m > ADDON_MANIFEST_MAX || 16 + (long)m > got) return -NTOS_EINVAL;
    int e = addon_parse_manifest((const char *)h + 16, m, info);
    if (e) return e;
    info->payload = rd32(h + 8);
    info->packed = st.size > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)st.size;
    return 0;
}

static int make_dirs(const struct app_fs *fs, char *path, size_t from)   /* every folder of path after offset from */
{
    for (size_t i = from; path[i]; i++) {
        if (path[i] != '/') continue;
        path[i] = 0;
        struct fs_stat st;
        int r = fs->stat(fs->ctx, path, &st) ? fs->mkdir(fs->ctx, path) : (st.is_dir ? 0 : -NTOS_EEXIST);
        path[i] = '/';
        if (r < 0) return r;
    }
    return 0;
}

static int ensure_dir(const struct app_fs *fs, const char *path)
{
    struct fs_stat st;
    if (!fs->stat(fs->ctx, path, &st)) return st.is_dir ? 0 : -NTOS_EEXIST;
    return fs->mkdir(fs->ctx, path);
}

/* writes the unpacked payload p[0..n) into dir; 0 or -NTOS_E* */
static int unpack(const struct app_fs *fs, const uint8_t *p, size_t n, const char *dir, char *bad, size_t badcap)
{
    if (n < 4) return -NTOS_EINVAL;
    uint32_t count = rd32(p);
    if (count > ADDON_MAX_FILES) return -NTOS_ENOSPC;
    size_t off = 4;
    char path[FS_PATH_MAX];
    size_t dl = strlen(dir);
    for (uint32_t i = 0; i < count; i++) {
        if (n - off < 8) return -NTOS_EINVAL;
        uint16_t nl = rd16(p + off), flags = rd16(p + off + 2);
        uint32_t size = rd32(p + off + 4);
        off += 8;
        if (flags || nl > n - off || !rel_ok((const char *)p + off, nl) || dl + 1 + nl >= sizeof path) {
            if (bad && nl <= n - off) cpy(bad, badcap, (const char *)p + off, nl);
            return -NTOS_EINVAL;
        }
        memcpy(path, dir, dl);
        path[dl] = '/';
        memcpy(path + dl + 1, p + off, nl);
        path[dl + 1 + nl] = 0;
        off += nl;
        if (bad) cpy(bad, badcap, path + dl + 1, nl);
        if (size > n - off) return -NTOS_EINVAL;
        if (!strcmp(path + dl + 1, "ADDON.INF")) return -NTOS_EINVAL;          /* written by us, from the checked manifest */
        int r = make_dirs(fs, path, dl + 1);
        if (r < 0) return r;
        struct fs_stat st;
        if (!fs->stat(fs->ctx, path, &st)) return -NTOS_EEXIST;               /* the same name twice */
        if ((r = fs_write_file(fs, path, p + off, size)) < 0) return r;
        off += size;
    }
    if (off != n) return -NTOS_EINVAL;
    if (bad && badcap) bad[0] = 0;
    return 0;
}

int addon_install(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *pkg, const char *root,
                  struct addon_info *info, char *bad, size_t badcap)
{
    char *data = NULL, dir[FS_PATH_MAX], tmp[FS_PATH_MAX], inf[FS_PATH_MAX];
    size_t len = 0;
    uint8_t *out = NULL;
    void *work = NULL;
    struct fs_stat st;
    if (bad && badcap) bad[0] = 0;
    memset(info, 0, sizeof *info);
    if (fs->stat(fs->ctx, pkg, &st) || st.is_dir) return -NTOS_ENOENT;
    if (st.size > ADDON_MAX_PACKED) return -NTOS_ENOSPC;
    int r = fs_read_file(fs, ra, rctx, pkg, &data, &len);
    if (r < 0) return r;
    const uint8_t *d = (const uint8_t *)data;
    uint32_t m = len >= 16 ? rd32(d + 4) : 0, psize = len >= 16 ? rd32(d + 8) : 0, crc = len >= 16 ? rd32(d + 12) : 0;
    uint64_t unpacked = 0;
    r = -NTOS_EINVAL;
    if (len < 16 || memcmp(d, "NPK1", 4) || !m || m > ADDON_MANIFEST_MAX || m > len - 16) goto done;
    if ((r = addon_parse_manifest((const char *)d + 16, m, info)) < 0) goto done;
    info->payload = psize;
    info->packed = (uint32_t)len;
    r = -NTOS_EINVAL;
    if (!ntlz_probe(d + 16 + m, len - 16 - m, &unpacked) || unpacked != psize) goto done;
    r = -NTOS_ENOSPC;
    if (psize > ADDON_MAX_PAYLOAD) goto done;
    r = -NTOS_ENOMEM;
    if (!(out = ra(rctx, NULL, psize ? psize : 1)) || !(work = ra(rctx, NULL, NTLZ_WORK_SIZE))) goto done;
    r = -NTOS_EINVAL;
    if (ntlz_decode(d + 16 + m, len - 16 - m, out, psize, work) || crc32_nib(0, out, psize) != crc) goto done;
    if ((r = ensure_dir(fs, root)) < 0) goto done;
    r = -NTOS_EINVAL;
    if (fs_join(dir, sizeof dir, root, info->name) < 0 || fs_join(tmp, sizeof tmp, root, ".new") < 0) goto done;
    if (!fs->stat(fs->ctx, tmp, &st)) fs_remove_tree(fs, ra, rctx, tmp);     /* left over from a failed install */
    if ((r = fs->mkdir(fs->ctx, tmp)) < 0) goto done;
    if ((r = unpack(fs, out, psize, tmp, bad, badcap)) < 0) { fs_remove_tree(fs, ra, rctx, tmp); goto done; }
    {   /* ADDON.INF: the size line first, so a "payload=" in the manifest cannot override it */
        char head[24] = "payload=", num[12];
        int k = 0;
        uint32_t v = psize;
        do num[k++] = (char)('0' + v % 10); while ((v /= 10) && k < 11);
        size_t hl = 8;
        while (k) head[hl++] = num[--k];
        head[hl++] = '\n';
        char *body = ra(rctx, NULL, hl + m);
        r = -NTOS_ENOMEM;
        if (!body) { fs_remove_tree(fs, ra, rctx, tmp); goto done; }
        memcpy(body, head, hl);
        memcpy(body + hl, d + 16, m);
        fs_join(inf, sizeof inf, tmp, "ADDON.INF");
        r = fs_write_file(fs, inf, body, hl + m);
        ra(rctx, body, 0);
        if (r < 0) { fs_remove_tree(fs, ra, rctx, tmp); goto done; }
    }
    if (!fs->stat(fs->ctx, dir, &st) && (r = fs_remove_tree(fs, ra, rctx, dir)) < 0) { fs_remove_tree(fs, ra, rctx, tmp); goto done; }
    if ((r = fs->rename(fs->ctx, tmp, dir)) < 0) { fs_remove_tree(fs, ra, rctx, tmp); goto done; }
    r = 0;
done:
    if (work) ra(rctx, work, 0);
    if (out) ra(rctx, out, 0);
    ra(rctx, data, 0);
    return r;
}

int addon_remove(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *root, const char *name)
{
    char dir[FS_PATH_MAX];
    struct fs_stat st;
    if (!name_ok(name) || fs_join(dir, sizeof dir, root, name) < 0) return -NTOS_EINVAL;
    if (fs->stat(fs->ctx, dir, &st) || !st.is_dir) return -NTOS_ENOENT;
    return fs_remove_tree(fs, ra, rctx, dir);
}

static int read_small(const struct app_fs *fs, const char *path, char *buf, size_t cap)   /* NUL-terminated, length */
{
    int fd = fs->open(fs->ctx, path, FS_READ);
    if (fd < 0) return fd;
    long got = 0, r;
    while (got < (long)cap - 1 && (r = fs->read(fs->ctx, fd, buf + got, cap - 1 - (size_t)got)) > 0) got += r;
    fs->close(fs->ctx, fd);
    buf[got] = 0;
    return (int)got;
}

struct lister { const struct app_fs *fs; const char *dir; struct addon_info *out; char (*paths)[FS_PATH_MAX]; int max, n, disk; };

static void insert_sorted(struct lister *l, const struct addon_info *ai, const char *path)
{
    int i = l->n;
    while (i > 0 && strcmp(l->out[i - 1].name, ai->name) > 0) {
        l->out[i] = l->out[i - 1];
        if (l->paths) memcpy(l->paths[i], l->paths[i - 1], FS_PATH_MAX);
        i--;
    }
    l->out[i] = *ai;
    if (l->paths) cpy(l->paths[i], FS_PATH_MAX, path, strlen(path));
    l->n++;
}

static int list_cb(void *user, const struct fs_dirent *e)
{
    struct lister *l = user;
    if (l->n >= l->max) return 1;
    char path[FS_PATH_MAX], buf[ADDON_MANIFEST_MAX + 32];
    struct addon_info ai;
    if (fs_join(path, sizeof path, l->dir, e->name) < 0) return 0;
    if (l->disk) {
        if (e->st.is_dir || !fs_ext_is(e->name, "npk") || addon_read_info(l->fs, path, &ai)) return 0;
    } else {
        char inf[FS_PATH_MAX];
        if (!e->st.is_dir || !name_ok(e->name) || fs_join(inf, sizeof inf, path, "ADDON.INF") < 0) return 0;
        int n = read_small(l->fs, inf, buf, sizeof buf);
        if (n <= 0 || addon_parse_manifest(buf, (size_t)n, &ai) || strcmp(ai.name, e->name)) return 0;
    }
    insert_sorted(l, &ai, path);
    return 0;
}

int addon_list_installed(const struct app_fs *fs, const char *root, struct addon_info *out, int max)
{
    struct lister l = { fs, root, out, NULL, max, 0, 0 };
    if (max > 0) fs->readdir(fs->ctx, root, list_cb, &l);
    return l.n;
}

int addon_list_disk(const struct app_fs *fs, const char *mount, struct addon_info *out, char (*paths)[FS_PATH_MAX], int max)
{
    char dir[FS_PATH_MAX];
    if (max <= 0 || fs_join(dir, sizeof dir, mount, ADDON_DIR) < 0) return 0;
    struct lister l = { fs, dir, out, paths, max, 0, 1 };
    fs->readdir(fs->ctx, dir, list_cb, &l);
    return l.n;
}

int addon_app_path(const char *root, const struct addon_info *info, int i, char *out, size_t cap)
{
    char dir[FS_PATH_MAX];
    if (i < 0 || i >= info->napps || fs_join(dir, sizeof dir, root, info->name) < 0) return -NTOS_EINVAL;
    return fs_join(out, cap, dir, info->apps[i].file) < 0 ? -NTOS_EINVAL : 0;
}

int addon_path_ok(const char *root, const char *path)
{
    size_t rl = strlen(root);
    if (strncmp(path, root, rl) || path[rl] != '/') return 0;
    const char *name = path + rl + 1, *slash = strchr(name, '/');
    if (!slash) return 0;
    char nm[sizeof ((struct addon_info *)0)->name];
    if ((size_t)(slash - name) >= sizeof nm) return 0;
    cpy(nm, sizeof nm, name, (size_t)(slash - name));
    return name_ok(nm) && rel_ok(slash + 1, strlen(slash + 1));
}
