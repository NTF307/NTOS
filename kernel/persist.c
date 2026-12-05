/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Persistence of /config: the directory lives in RAM like the rest of "/", and every change to it is
 * mirrored synchronously into /disk/CONFIG on the boot medium (write-through, so nothing is lost if the
 * power goes). At boot persist_restore() copies /disk/CONFIG back into /config before any process starts.
 *
 * Rewriting a file never truncates the saved copy in place: the new content goes to "<name>.NEW", the old
 * file is removed and the new one renamed. After a power cut a leftover .NEW next to its original is
 * incomplete (dropped at restore); a .NEW without an original is complete (becomes the original).
 *
 * Files that must not reach the boot medium are listed in `excluded` (relative to /config).
 *
 * Slow media (the floppy: about 2 s per file): changes are queued and a kernel thread ("persist") mirrors them in
 * the same order, so the caller never waits for the disk. The queue holds paths only; a queued file is copied from
 * RAM when its turn comes, so several writes to one file cost one save. vfs_sync() (sync, power-off, restart)
 * calls persist_flush() first. The on-disk protocol (.NEW + remove + rename) is unchanged. */
#include "vfs.h"

/* ---- THE switch for what is NOT saved: names relative to /config, NULL terminated.
 * Empty: everything is saved, including claude.conf (the API key, in plain text: the user chose to keep it across
 * restarts; the Claude settings sheet says where it is stored). Add a name here to keep that file RAM-only. */
static const char *const excluded[] = { 0 };

#define DISK_CFG "/disk/CONFIG"
#define MAX_FILE (1u << 20)             /* /config holds small text files; bigger ones are not mirrored */
#define PBUF 256

static struct mutex pmx = MUTEX_INIT;
static int enabled;                     /* /disk is mounted read-write */
static int last_err;                    /* the last mirror attempt failed */
static int async;                       /* write-behind thread in use (default; "persist-sync" turns it off) */

static int ci_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return *a == *b;
}

static int is_excluded(const char *rel)
{
    for (int i = 0; excluded[i]; i++) if (ci_eq(rel, excluded[i])) return 1;
    return 0;
}

static const char *rel_of(const char *abs)              /* "/config/x/y" -> "x/y", else NULL */
{
    return strncmp(abs, "/config/", 8) == 0 && abs[8] ? abs + 8 : 0;
}

static int exists(const char *p, struct ntos_stat *st)
{
    struct ntos_stat s;
    return vfs_stat(0, p, st ? st : &s) == 0;
}

static void mkdirs(const char *rel)                     /* /disk/CONFIG and every parent of rel */
{
    char p[PBUF];
    vfs_mkdir(0, DISK_CFG);
    size_t n = ksnprintf(p, sizeof p, DISK_CFG "/%s", rel);
    for (size_t i = sizeof DISK_CFG; i < n && i < sizeof p; i++)
        if (p[i] == '/') { p[i] = 0; vfs_mkdir(0, p); p[i] = '/'; }
}

static int write_new(const char *dst, const uint8_t *data, size_t n)
{
    struct file *f;
    int r = vfs_open(0, dst, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &f);
    if (r) return r;
    for (size_t o = 0; o < n; ) {
        size_t c = n - o < 4096 ? n - o : 4096;
        ssize_t w = file_write(f, data + o, c, 0);
        if (w <= 0) { r = w < 0 ? (int)w : -NTOS_EIO; break; }
        o += (size_t)w;
    }
    file_unref(f);
    return r;
}

static int mirror_file(const char *abs, const char *rel)
{
    size_t n = 0;
    uint8_t *data = vfs_read_all(0, abs, &n);
    if (!data) return -NTOS_ENOENT;
    if (n > MAX_FILE) { kfree(data); kprintf("NTOS: persist: %s is too big to save (%zu bytes)\n", abs, n); return 0; }
    char dst[PBUF], tmp[PBUF];
    mkdirs(rel);
    ksnprintf(dst, sizeof dst, DISK_CFG "/%s", rel);
    ksnprintf(tmp, sizeof tmp, DISK_CFG "/%s.NEW", rel);
    vfs_unlink(0, tmp);                                  /* leftover of an earlier failure */
    int r = write_new(tmp, data, n);
    kfree(data);
    if (r) { vfs_unlink(0, tmp); return r; }
    if (exists(dst, 0) && (r = vfs_unlink(0, dst))) { vfs_unlink(0, tmp); return r; }
    return vfs_rename(0, tmp, dst);
}

static int mirror_tree(const char *abs, const char *rel, int depth);

static int mirror_dir(const char *abs, const char *rel, int depth)
{
    char dst[PBUF];
    mkdirs(rel);
    ksnprintf(dst, sizeof dst, DISK_CFG "/%s", rel);
    vfs_mkdir(0, dst);
    if (depth > 4) return 0;
    struct file *f;
    if (vfs_open(0, abs, NTOS_O_READ | NTOS_O_DIR, &f)) return -NTOS_EIO;
    struct ntos_dirent *ents = kmalloc(8 * sizeof *ents);
    int r = ents ? 0 : -NTOS_ENOMEM;
    for (int n; r == 0 && (n = file_readdir(f, ents, 8)) > 0;) {
        for (int i = 0; i < n && r == 0; i++) {
            char a[PBUF], b[PBUF];
            ksnprintf(a, sizeof a, "%s/%s", abs, ents[i].name);
            ksnprintf(b, sizeof b, "%s/%s", rel, ents[i].name);
            r = mirror_tree(a, b, depth + 1);
        }
    }
    kfree(ents);
    file_unref(f);
    return r;
}

static int mirror_tree(const char *abs, const char *rel, int depth)
{
    struct ntos_stat st;
    if (is_excluded(rel)) return 0;
    if (vfs_stat(0, abs, &st)) return -NTOS_ENOENT;
    return (st.mode & NTOS_S_DIR) ? mirror_dir(abs, rel, depth) : mirror_file(abs, rel);
}

static void result(int r, const char *what, const char *abs)
{
    last_err = r != 0;
    if (r) kprintf("NTOS: persist: could not save %s %s (error %d); the saved copy keeps its old state\n", what, abs, r);
    else if (!async) vfs_sync();                         /* also marks the volume cleanly unmounted (async: the worker does it when the queue is empty) */
}

/* ---- hooks called by vfs.c after a change inside /config (no VFS lock held) ---- */
static void do_file(const char *abs)
{
    const char *rel = rel_of(abs);
    if (!rel || !enabled || is_excluded(rel) || diskfs_boot_away()) return;
    mutex_lock(&pmx);
    result(mirror_file(abs, rel), "file", abs);
    mutex_unlock(&pmx);
}

static void do_mkdir(const char *abs)
{
    const char *rel = rel_of(abs);
    if (!rel || !enabled || is_excluded(rel) || diskfs_boot_away()) return;
    mutex_lock(&pmx);
    result(mirror_dir(abs, rel, 5), "directory", abs);
    mutex_unlock(&pmx);
}

static int remove_tree(const char *p, int depth)         /* on the disk side */
{
    struct ntos_stat st;
    if (!exists(p, &st)) return 0;
    if ((st.mode & NTOS_S_DIR) && depth < 6) {
        struct file *f;
        if (vfs_open(0, p, NTOS_O_READ | NTOS_O_DIR, &f) == 0) {
            struct ntos_dirent *ents = kmalloc(8 * sizeof *ents);
            char names[8][64];
            int n;
            while (ents && (n = file_readdir(f, ents, 8)) > 0) {      /* names first: removing while listing shifts positions */
                for (int i = 0; i < n; i++) strncpy(names[i], ents[i].name, 63), names[i][63] = 0;
                file_unref(f);
                for (int i = 0; i < n; i++) { char c[PBUF]; ksnprintf(c, sizeof c, "%s/%s", p, names[i]); remove_tree(c, depth + 1); }
                if (vfs_open(0, p, NTOS_O_READ | NTOS_O_DIR, &f)) { f = 0; break; }
            }
            kfree(ents);
            if (f) file_unref(f);
        }
    }
    return vfs_unlink(0, p);
}

static void do_removed(const char *abs)
{
    const char *rel = rel_of(abs);
    if (!rel || !enabled || diskfs_boot_away()) return;
    char p[PBUF];
    ksnprintf(p, sizeof p, DISK_CFG "/%s", rel);
    mutex_lock(&pmx);
    result(remove_tree(p, 0), "removal of", abs);
    mutex_unlock(&pmx);
}

static void do_renamed(const char *from, const char *to)
{
    if (!enabled) return;
    do_removed(from);
    const char *rel = rel_of(to);
    if (!rel) return;
    mutex_lock(&pmx);
    result(mirror_tree(to, rel, 0), "renamed", to);
    mutex_unlock(&pmx);
}

/* ---- write-behind queue ---- */
enum { Q_FILE, Q_MKDIR, Q_REMOVED, Q_RENAMED };
#define QMAX 128
struct qop { struct qop *next; int kind; char a[PBUF], b[PBUF]; };
static struct waitq qwq = WAITQ_INIT;   /* guards the queue; the worker and flushers sleep here (everyone is woken, everyone re-checks) */
static struct qop *qhead, *qtail;
static unsigned qlen;
static int busy;                        /* the worker is executing an op (already off the queue) */
static struct thread *worker_thr;

static void enqueue(int kind, const char *a, const char *b)
{
    struct qop *o = kzalloc(sizeof *o);
    if (!o) {                                            /* no memory: do it now, the slow way */
        if (kind == Q_FILE) do_file(a); else if (kind == Q_MKDIR) do_mkdir(a); else if (kind == Q_REMOVED) do_removed(a); else do_renamed(a, b);
        return;
    }
    o->kind = kind;
    ksnprintf(o->a, sizeof o->a, "%s", a);
    if (b) ksnprintf(o->b, sizeof o->b, "%s", b);
    spin_lock(&qwq.lock);
    if (qtail && qtail->kind == kind && kind != Q_RENAMED && !strcmp(qtail->a, o->a)) {   /* same file again right behind itself: one save is enough */
        spin_unlock(&qwq.lock);
        kfree(o);
        return;
    }
    while (qlen >= QMAX) waitq_wait_timeout(&qwq, 1000);        /* the disk is far behind: slow the writer down instead of growing */
    if (qtail) qtail->next = o; else qhead = o;
    qtail = o;
    qlen++;
    waitq_wake_all(&qwq);
    spin_unlock(&qwq.lock);
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        spin_lock(&qwq.lock);
        while (!qhead) {
            busy = 0;
            waitq_wake_all(&qwq);                        /* flushers: idle now */
            waitq_wait(&qwq);
        }
        if (diskfs_boot_away()) {                        /* the boot floppy is out: saves stay queued until it is back */
            busy = 0;
            waitq_wake_all(&qwq);
            spin_unlock(&qwq.lock);
            sleep_ms(500);
            continue;
        }
        struct qop *o = qhead;
        qhead = o->next;
        if (!qhead) qtail = 0;
        qlen--;
        busy = 1;
        waitq_wake_all(&qwq);                            /* a writer may be waiting for room */
        spin_unlock(&qwq.lock);
        if (o->kind == Q_FILE) do_file(o->a);
        else if (o->kind == Q_MKDIR) do_mkdir(o->a);
        else if (o->kind == Q_REMOVED) do_removed(o->a);
        else do_renamed(o->a, o->b);
        if (last_err && diskfs_boot_removable()) {       /* a floppy swap makes the driver refuse I/O a moment before the swap is noticed */
            for (int i = 0; i < 8 && !diskfs_boot_away(); i++) sleep_ms(500);
            if (diskfs_boot_away()) {                    /* the disk went away under this save: run it again when the boot disk is back */
                last_err = 0;
                spin_lock(&qwq.lock);
                o->next = qhead;
                qhead = o;
                if (!qtail) qtail = o;
                qlen++;
                spin_unlock(&qwq.lock);
                continue;
            }
        }
        kfree(o);
        spin_lock(&qwq.lock);
        int drained = !qhead;
        spin_unlock(&qwq.lock);
        if (drained) vfs_sync();                         /* batch done: flush and mark the volume cleanly unmounted */
    }
}

void persist_kick(void)                                  /* the boot disk is back */
{
    spin_lock(&qwq.lock);
    waitq_wake_all(&qwq);
    spin_unlock(&qwq.lock);
}

/* returns when everything queued so far is on the medium (the persist thread itself never waits for itself) */
void persist_flush(void)
{
    if (!async || current() == worker_thr) return;
    spin_lock(&qwq.lock);
    while ((qhead || busy) && !diskfs_boot_away()) waitq_wait_timeout(&qwq, 1000);     /* boot disk out: nothing can be written */
    spin_unlock(&qwq.lock);
}

/* ---- hooks called by vfs.c after a change inside /config (no VFS lock held) ---- */
void persist_file_closed(const char *abs)
{
    const char *rel = rel_of(abs);
    if (!rel || !enabled || is_excluded(rel)) return;
    if (async) enqueue(Q_FILE, abs, 0); else do_file(abs);
}

void persist_mkdir(const char *abs)
{
    const char *rel = rel_of(abs);
    if (!rel || !enabled || is_excluded(rel)) return;
    if (async) enqueue(Q_MKDIR, abs, 0); else do_mkdir(abs);
}

void persist_removed(const char *abs)
{
    if (!rel_of(abs) || !enabled) return;
    if (async) enqueue(Q_REMOVED, abs, 0); else do_removed(abs);
}

void persist_renamed(const char *from, const char *to)
{
    if (!enabled) return;
    if (async) enqueue(Q_RENAMED, from, to); else do_renamed(from, to);
}

/* ---- boot: disk -> /config ---- */
static void restore_dir(const char *dsrc, const char *ram, const char *rel, int depth)
{
    struct file *f;
    if (depth > 4 || vfs_open(0, dsrc, NTOS_O_READ | NTOS_O_DIR, &f)) return;
    struct ntos_dirent *ents = kmalloc(32 * sizeof *ents);
    int n = ents ? file_readdir(f, ents, 32) : 0;
    file_unref(f);
    for (int i = 0; i < n; i++) {
        char s[PBUF], d[PBUF], r[PBUF], *nm = ents[i].name;
        size_t l = strlen(nm);
        ksnprintf(s, sizeof s, "%s/%s", dsrc, nm);
        if (l > 4 && !strcmp(nm + l - 4, ".NEW")) {      /* half-done rewrite: see the file header */
            char base[PBUF];
            ksnprintf(base, sizeof base, "%.*s", (int)(l - 4), s);
            if (exists(base, 0)) { vfs_unlink(0, s); continue; }
            if (vfs_rename(0, s, base)) continue;
            ksnprintf(s, sizeof s, "%s", base);
            nm[l - 4] = 0;
        }
        ksnprintf(d, sizeof d, "%s/%s", ram, nm);
        ksnprintf(r, sizeof r, "%s%s%s", rel, rel[0] ? "/" : "", nm);
        if (is_excluded(r)) continue;
        struct ntos_stat st;
        if (vfs_stat(0, s, &st)) continue;
        if (st.mode & NTOS_S_DIR) { vfs_mkdir(0, d); restore_dir(s, d, r, depth + 1); continue; }
        size_t sz = 0;
        uint8_t *data = st.size <= MAX_FILE ? vfs_read_all(0, s, &sz) : 0;
        if (!data) { kprintf("NTOS: persist: cannot restore %s\n", s); continue; }
        struct file *o;
        if (vfs_open(0, d, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &o) == 0) {
            for (size_t k = 0; k < sz;) {
                ssize_t w = file_write(o, data + k, sz - k < 4096 ? sz - k : 4096, 0);
                if (w <= 0) break;
                k += (size_t)w;
            }
            file_unref(o);
            kprintf("NTOS: persist: restored /config/%s (%zu bytes)\n", r, sz);
        }
        kfree(data);
    }
    kfree(ents);
}

void persist_restore(void)
{
    struct ntos_persist_status ps;
    diskfs_persist_status(&ps);
    vfs_mkdir(0, "/config");
    if (ps.state == NTOS_PERSIST_NONE) { kprintf("NTOS: persist: no boot volume, /config is RAM only\n"); return; }
    restore_dir(DISK_CFG, "/config", "", 0);
    enabled = ps.state == NTOS_PERSIST_OK;                 /* only now: the copies above must not be written back */
    if (enabled && !cmdline_has("persist-sync")) {      /* write-behind everywhere (persist-sync on the command line: synchronous saves) */
        worker_thr = thread_create("persist", worker, 0);
        async = worker_thr != 0;
    }
    kprintf("NTOS: persist: /config %s (%s)\n", enabled ? "is saved to the boot medium" : "is restored but the boot medium is read-only", ps.dev_name);
}

void persist_status(struct ntos_persist_status *out)
{
    diskfs_persist_status(out);
    if (out->state == NTOS_PERSIST_OK && last_err) out->state = NTOS_PERSIST_ERROR;
    spin_lock(&qwq.lock);
    out->pending = qlen + (unsigned)busy;                   /* changes still to be written; 0 = everything is saved */
    spin_unlock(&qwq.lock);
}
