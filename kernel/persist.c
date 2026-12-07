/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Persistence of /config and (opt-in) /home: both live in RAM like the rest of "/", and every change to them is
 * mirrored into /disk/CONFIG and /disk/HOME on the boot medium. At boot persist_restore() copies /disk/CONFIG
 * back into /config before any process starts; /disk/HOME is copied back into /home by a background thread.
 *
 * Rewriting a file never truncates the saved copy in place: the new content goes to "<name>.NEW", the old
 * file is removed and the new one renamed. After a power cut a leftover .NEW next to its original is
 * incomplete (dropped at restore); a .NEW without an original is complete (becomes the original).
 *
 * Files that must not reach the boot medium are listed in `excluded` (relative to /config).
 *
 * Changes are queued and a kernel thread ("persist") mirrors them in the same order, so the caller never waits
 * for the disk. The queue holds paths only; a queued file is copied from RAM when its turn comes, so several
 * writes to one file cost one save. /config operations always go in front of /home operations. vfs_sync() (sync,
 * power-off, restart) calls persist_flush() first. persist-sync on the command line turns the queue off (/config
 * is then saved synchronously and /home is not saved at all).
 *
 * /home is saved only when /config/storage.conf says "home=1" (Settings > Storage). "cap=<KiB>" limits the saved
 * size (default 1 MiB on a floppy, 64 MiB elsewhere); a save that would pass the cap, or leave less than 128 KiB
 * free on the disk for /config, fails with "full" and the saved copy keeps its old state. */
#include "vfs.h"
#include "blk.h"

/* ---- THE switch for what is NOT saved: names relative to /config, NULL terminated.
 * Empty: everything is saved, including claude.conf (the API key, in plain text: the user chose to keep it across
 * restarts; the Claude settings sheet says where it is stored). Add a name here to keep that file RAM-only. */
static const char *const excluded[] = { 0 };

enum { R_CFG, R_HOME };
static const struct { const char *src; const char *disk; uint64_t maxfile; } roots[2] = {
    { "/config/", "/disk/CONFIG", 1u << 20 },           /* /config holds small text files; bigger ones are not mirrored */
    { "/home/",   "/disk/HOME",   8u << 20 },
};
#define PBUF 256
#define HOME_RESERVE (128u * 1024)                      /* kept free on the disk for /config */
#define HOME_DEPTH 12

static struct mutex pmx = MUTEX_INIT;
static int enabled;                     /* /disk is mounted read-write */
static int last_err;                    /* the last /config mirror attempt failed */
static volatile int sync_err;           /* first failed save / disk sync since the last report to a sync call (negative error), 0 = none */
static int op_failed;                   /* the last mirror attempt (any root) failed: the worker re-queues it if the disk went away */
static volatile int ram_track;           /* boot is over: a write under /config now is a change made in RAM (no store yet) */
static volatile int ram_changed, cfg_restoring;
static int async;                       /* write-behind thread in use (default; "persist-sync" turns it off) */

/* /home saving */
static volatile int home_on;            /* storage.conf: home=1 */
static volatile int restoring;          /* the home restore thread is running */
static volatile int home_state_err;     /* 0 = ok, NTOS_HOME_FULL or NTOS_HOME_ERROR after a failed save */
static uint64_t home_cap_cfg;           /* bytes */
static uint64_t home_files, home_bytes; /* saved under /disk/HOME */
static uint64_t home_need;              /* size of the save that did not fit (FULL clears once there is room for it) */
static struct thread *volatile restore_thr;
static uint32_t restore_delay_ms;       /* tests: homerestoredelay=<ms> per restored file */

/* Paths deleted (or renamed away) in RAM while the restore runs: the restore thread must not bring them back */
#define DEL_MAX 32
static char del_set[DEL_MAX][128];
static unsigned del_n;
static ntos_spinlock del_lock = SPINLOCK_INIT;

static void note_deleted(const char *abs)
{
    if (!restoring || strlen(abs) >= sizeof del_set[0]) return;
    spin_lock(&del_lock);
    if (del_n < DEL_MAX) strcpy(del_set[del_n++], abs);
    spin_unlock(&del_lock);
}

static int was_deleted(const char *ram)               /* the path or one of its parent directories */
{
    int hit = 0;
    spin_lock(&del_lock);
    for (unsigned i = 0; i < del_n && !hit; i++) {
        size_t n = strlen(del_set[i]);
        hit = !strncmp(ram, del_set[i], n) && (ram[n] == 0 || ram[n] == '/');
    }
    spin_unlock(&del_lock);
    return hit;
}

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

static int is_excluded(int ri, const char *rel)
{
    if (ri != R_CFG) return 0;
    for (int i = 0; excluded[i]; i++) if (ci_eq(rel, excluded[i])) return 1;
    return 0;
}

static const char *rel_of(const char *abs, int *ri)     /* "/config/x/y" -> "x/y" (ri = R_CFG), "/home/x" -> "x" (R_HOME), else NULL */
{
    for (int i = 0; i < 2; i++) {
        size_t n = strlen(roots[i].src);
        if (strncmp(abs, roots[i].src, n) == 0 && abs[n]) { *ri = i; return abs + n; }
    }
    return 0;
}

static int exists(const char *p, struct ntos_stat *st)
{
    struct ntos_stat s;
    return vfs_stat(0, p, st ? st : &s) == 0;
}

static void dpath(char *out, size_t n, int ri, const char *rel, const char *suffix)
{
    ksnprintf(out, n, "%s%s%s%s", roots[ri].disk, rel[0] ? "/" : "", rel, suffix);
}

static void mkdirs(int ri, const char *rel)             /* the disk root and every parent of rel */
{
    char p[PBUF];
    vfs_mkdir(0, roots[ri].disk);
    size_t base = strlen(roots[ri].disk);
    size_t n = ksnprintf(p, sizeof p, "%s/%s", roots[ri].disk, rel);
    for (size_t i = base + 1; i < n && i < sizeof p; i++)
        if (p[i] == '/') { p[i] = 0; vfs_mkdir(0, p); p[i] = '/'; }
}

/* ---- /home accounting ---- */
static uint64_t home_headroom(uint64_t extra_old)       /* how many bytes more a save may take: cap and free disk space */
{
    uint64_t h = home_cap_cfg > home_bytes ? home_cap_cfg - home_bytes : 0;
    struct ntos_persist_status ps;
    diskfs_persist_status(&ps);
    uint64_t f = ps.bytes_free + extra_old > HOME_RESERVE + 4096 ? ps.bytes_free + extra_old - HOME_RESERVE - 4096 : 0;
    return (f < h + extra_old ? f : h + extra_old);
}

static void sub_home(uint64_t files, uint64_t bytes)
{
    home_files = home_files > files ? home_files - files : 0;
    home_bytes = home_bytes > bytes ? home_bytes - bytes : 0;
}

static int copy_stream(const char *src, const char *dst)
{
    struct file *in, *out;
    int r = vfs_open(0, src, NTOS_O_READ, &in);
    if (r) return r;
    r = vfs_open(0, dst, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &out);
    if (r) { file_unref(in); return r; }
    uint8_t *buf = kmalloc(4096);
    if (!buf) r = -NTOS_ENOMEM;
    while (!r) {
        ssize_t n = file_read(in, buf, 4096, 0);
        if (n < 0) { r = (int)n; break; }
        if (n == 0) break;
        for (ssize_t o = 0; o < n;) {
            ssize_t w = file_write(out, buf + o, (size_t)(n - o), 0);
            if (w <= 0) { r = w < 0 ? (int)w : -NTOS_EIO; break; }
            o += w;
        }
    }
    kfree(buf);
    file_unref(out);
    file_unref(in);
    return r;
}

static int mirror_file(const char *abs, const char *rel, int ri, int skip_same)
{
    struct ntos_stat ss, ds;
    if (vfs_stat(0, abs, &ss)) return 0;                  /* gone again meanwhile: its removal is queued behind this save */
    if (ss.size > roots[ri].maxfile) { kprintf("NTOS: persist: %s is too big to save (%llu bytes)\n", abs, (unsigned long long)ss.size); return 0; }
    char dst[PBUF], tmp[PBUF];
    dpath(dst, sizeof dst, ri, rel, "");
    dpath(tmp, sizeof tmp, ri, rel, ".NEW");
    int have = vfs_stat(0, dst, &ds) == 0;
    uint64_t old = have ? ds.size : 0;
    if (skip_same && have && ds.size == ss.size && ds.mtime + 3 >= ss.mtime) return 0;
    if (ri == R_HOME) {
        uint64_t room = home_headroom(old);
        if (ss.size > room) { home_need = ss.size; return -NTOS_ENOSPC; }
    }
    mkdirs(ri, rel);
    vfs_unlink(0, tmp);                                  /* leftover of an earlier failure */
    int r = copy_stream(abs, tmp);
    if (r) { vfs_unlink(0, tmp); return r; }
    if (have && (r = vfs_unlink(0, dst))) { vfs_unlink(0, tmp); return r; }
    r = vfs_rename(0, tmp, dst);
    if (!r && ri == R_HOME) {
        home_bytes = home_bytes - (old < home_bytes ? old : home_bytes) + ss.size;
        if (!have) home_files++;
    }
    return r;
}

static int mirror_tree(const char *abs, const char *rel, int ri, int depth, int skip_same);

static int mirror_dir(const char *abs, const char *rel, int ri, int depth, int skip_same)
{
    char dst[PBUF];
    if (rel[0]) mkdirs(ri, rel); else vfs_mkdir(0, roots[ri].disk);
    dpath(dst, sizeof dst, ri, rel, "");
    vfs_mkdir(0, dst);
    if (depth > (ri == R_HOME ? HOME_DEPTH : 4)) return 0;
    struct file *f;
    if (vfs_open(0, abs, NTOS_O_READ | NTOS_O_DIR, &f)) return -NTOS_EIO;
    struct ntos_dirent *ents = kmalloc(8 * sizeof *ents);
    int r = ents ? 0 : -NTOS_ENOMEM;
    for (int n; r == 0 && (n = file_readdir(f, ents, 8)) > 0;) {
        for (int i = 0; i < n && r == 0; i++) {
            char a[PBUF], b[PBUF];
            ksnprintf(a, sizeof a, "%s/%s", abs, ents[i].name);
            ksnprintf(b, sizeof b, "%s%s%s", rel, rel[0] ? "/" : "", ents[i].name);
            r = mirror_tree(a, b, ri, depth + 1, skip_same);
        }
    }
    kfree(ents);
    file_unref(f);
    return r;
}

static int mirror_tree(const char *abs, const char *rel, int ri, int depth, int skip_same)
{
    struct ntos_stat st;
    if (is_excluded(ri, rel)) return 0;
    if (vfs_stat(0, abs, &st)) return 0;
    return (st.mode & NTOS_S_DIR) ? mirror_dir(abs, rel, ri, depth, skip_same) : mirror_file(abs, rel, ri, skip_same);
}

static void result(int ri, int r, const char *what, const char *abs)
{
    op_failed = r != 0;
    if (r && !sync_err) sync_err = r;                    /* stays until a sync call has told the user */
    if (ri == R_CFG) last_err = r != 0;
    else if (r) home_state_err = r == -NTOS_ENOSPC ? NTOS_HOME_FULL : NTOS_HOME_ERROR;
    else if (home_state_err == NTOS_HOME_ERROR || (home_state_err == NTOS_HOME_FULL && home_headroom(0) >= home_need)) home_state_err = 0;
    if (r) kprintf("NTOS: persist: could not save %s %s (error %d); the saved copy keeps its old state\n", what, abs, r);
    else if (!async) vfs_sync();                         /* also marks the volume cleanly unmounted (async: the worker does it when the queue is empty) */
}

static int active(int ri) { return enabled && (ri == R_CFG || (home_on && async)); }

/* ---- hooks called by vfs.c after a change inside /config or /home (no VFS lock held) ---- */
static void do_file(const char *abs)
{
    int ri = 0;
    const char *rel = rel_of(abs, &ri);
    if (!rel || !active(ri) || is_excluded(ri, rel) || diskfs_boot_away()) return;
    mutex_lock(&pmx);
    result(ri, mirror_file(abs, rel, ri, 0), "file", abs);
    mutex_unlock(&pmx);
}

static void do_mkdir(const char *abs)
{
    int ri = 0;
    const char *rel = rel_of(abs, &ri);
    if (!rel || !active(ri) || is_excluded(ri, rel) || diskfs_boot_away()) return;
    mutex_lock(&pmx);
    result(ri, mirror_dir(abs, rel, ri, 99, 0), "directory", abs);
    mutex_unlock(&pmx);
}

static uint64_t rm_files, rm_bytes;                      /* what remove_tree took away (under pmx) */

static int remove_tree(const char *p, int depth)         /* on the disk side */
{
    struct ntos_stat st;
    if (!exists(p, &st)) return 0;
    if (st.mode & NTOS_S_DIR) {
        if (depth < HOME_DEPTH) {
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
    } else {
        rm_files++;
        rm_bytes += st.size;
    }
    return vfs_unlink(0, p);
}

static void do_removed(const char *abs)
{
    int ri = 0;
    const char *rel = rel_of(abs, &ri);
    if (!rel || !active(ri) || diskfs_boot_away()) return;
    char p[PBUF];
    dpath(p, sizeof p, ri, rel, "");
    mutex_lock(&pmx);
    rm_files = rm_bytes = 0;
    int r = remove_tree(p, 0);
    if (!r && ri == R_HOME) sub_home(rm_files, rm_bytes);
    result(ri, r, "removal of", abs);
    mutex_unlock(&pmx);
}

static void do_renamed(const char *from, const char *to)
{
    int ri = 0, rj = 0;
    if (!rel_of(from, &ri) && !rel_of(to, &rj)) return;
    do_removed(from);
    const char *rel = rel_of(to, &rj);
    if (!rel || !active(rj) || diskfs_boot_away()) return;
    mutex_lock(&pmx);
    result(rj, mirror_tree(to, rel, rj, 0, 0), "renamed", to);
    mutex_unlock(&pmx);
}

/* ---- storage.conf: home=1 / cap=<KiB> ---- */
static void start_restore(int then_mirror);

static void apply_conf(void)
{
    size_t n = 0;
    uint8_t *d = vfs_read_all(0, "/config/storage.conf", &n);
    int want = 0;
    uint64_t kib = 0;
    if (d) {
        for (size_t i = 0; i < n;) {
            size_t e = i;
            while (e < n && d[e] != '\n') e++;
            const char *l = (const char *)d + i;
            size_t len = e - i;
            while (len && (l[len - 1] == '\r' || l[len - 1] == ' ')) len--;
            if (len == 6 && !strncmp(l, "home=1", 6)) want = 1;
            else if (len > 4 && !strncmp(l, "cap=", 4)) { kib = 0; for (size_t k = 4; k < len && l[k] >= '0' && l[k] <= '9'; k++) kib = kib * 10 + (uint64_t)(l[k] - '0'); }
            i = e + 1;
        }
        kfree(d);
    }
    home_cap_cfg = kib ? kib * 1024 : diskfs_boot_slow() ? (1ull << 20) : (64ull << 20);
    if (!enabled || !async) { home_on = 0; return; }                      /* needs a writable boot disk and the write-behind queue */
    if (want && !home_on) { home_on = 1; start_restore(1); kprintf("NTOS: persist: /home saving is on (cap %llu KiB)\n", (unsigned long long)(home_cap_cfg >> 10)); }
    else if (!want && home_on) { home_on = 0; home_state_err = 0; kprintf("NTOS: persist: /home saving is off\n"); }
}

/* ---- write-behind queue ---- */
enum { Q_FILE, Q_MKDIR, Q_REMOVED, Q_RENAMED, Q_TREE, Q_CONF, Q_CTREE };
#define QMAX 128                        /* /home operations only: /config ones never wait for room */
struct qop { struct qop *next; int kind, home, tries; char a[PBUF], b[PBUF]; };
static struct waitq qwq = WAITQ_INIT;   /* guards the queue; the worker and flushers sleep here (everyone is woken, everyone re-checks) */
static struct qop *qhead, *qtail;
static unsigned qlen;
static int busy;                        /* the worker is executing an op (already off the queue) */
static int tree_queued;
static struct thread *worker_thr;

static void run_op(struct qop *o)
{
    if (o->kind == Q_FILE) do_file(o->a);
    else if (o->kind == Q_MKDIR) do_mkdir(o->a);
    else if (o->kind == Q_REMOVED) do_removed(o->a);
    else if (o->kind == Q_RENAMED) do_renamed(o->a, o->b);
    else if (o->kind == Q_CONF) apply_conf();
    else if (o->kind == Q_CTREE) {                       /* a settings stick took over: what only exists in RAM (and the backup) goes to it too */
        if (enabled && !diskfs_boot_away()) {
            mutex_lock(&pmx);
            int r = mirror_dir("/config", "", R_CFG, 0, 1);
            result(R_CFG, r, "tree", "/config");
            mutex_unlock(&pmx);
        }
    }
    else if (o->kind == Q_TREE) {
        tree_queued = 0;
        if (home_on && enabled && !diskfs_boot_away()) {
            mutex_lock(&pmx);
            result(R_HOME, mirror_dir("/home", "", R_HOME, 0, 1), "tree", "/home");
            mutex_unlock(&pmx);
        }
    }
}

static void enqueue(int kind, const char *a, const char *b, int home)
{
    struct qop *o = kzalloc(sizeof *o);
    if (!o) {                                            /* no memory: do it now, the slow way */
        struct qop t = { 0, kind, home, 1, "", "" };
        ksnprintf(t.a, sizeof t.a, "%s", a);
        if (b) ksnprintf(t.b, sizeof t.b, "%s", b);
        run_op(&t);
        return;
    }
    o->kind = kind;
    o->home = home;
    ksnprintf(o->a, sizeof o->a, "%s", a);
    if (b) ksnprintf(o->b, sizeof o->b, "%s", b);
    spin_lock(&qwq.lock);
    if (qtail && qtail->kind == kind && qtail->home == home && kind != Q_RENAMED && kind != Q_CONF && !strcmp(qtail->a, o->a)) {   /* same file again right behind itself: one save is enough */
        spin_unlock(&qwq.lock);
        kfree(o);
        return;
    }
    while (home && qlen >= QMAX) waitq_wait_timeout(&qwq, 1000);       /* the disk is far behind: slow the writer down instead of growing */
    if (home) {                                          /* /home ops go to the end */
        if (qtail) qtail->next = o; else qhead = o;
        qtail = o;
    } else {                                             /* /config ops go in front of them (after earlier /config ops) */
        struct qop *p = 0, *c = qhead;
        while (c && !c->home) { p = c; c = c->next; }
        o->next = c;
        if (p) p->next = o; else qhead = o;
        if (!c) qtail = o;
    }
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
        if (diskfs_boot_away() || (restoring && qhead->home)) {   /* the boot floppy is out / the restore still counts the disk: saves wait */
            busy = 0;
            waitq_wake_all(&qwq);
            spin_unlock(&qwq.lock);
            sleep_ms(restoring ? 300 : 500);
            continue;
        }
        struct qop *o = qhead;
        qhead = o->next;
        if (!qhead) qtail = 0;
        qlen--;
        busy = 1;
        waitq_wake_all(&qwq);                            /* a writer may be waiting for room */
        spin_unlock(&qwq.lock);
        op_failed = 0;
        run_op(o);
        if (op_failed && diskfs_boot_removable()) {      /* a floppy swap makes the driver refuse I/O a moment before the swap is noticed */
            for (int i = 0; i < 8 && !diskfs_boot_away(); i++) sleep_ms(500);
            if (diskfs_boot_away()) {                    /* the disk went away under this save: run it again when the boot disk is back */
                last_err = 0;
                home_state_err = 0;
                spin_lock(&qwq.lock);
                o->next = qhead;
                qhead = o;
                if (!qtail) qtail = o;
                qlen++;
                busy = 0;                                /* back on the queue: counted once, not as queued and running */
                spin_unlock(&qwq.lock);
                continue;
            }
        }
        if (op_failed && !o->tries && !diskfs_boot_away()) {      /* a failed save is tried once more at once (a one-off disk error must not lose it); the error itself stays reported */
            o->tries = 1;
            spin_lock(&qwq.lock);
            o->next = qhead;
            qhead = o;
            if (!qtail) qtail = o;
            qlen++;
            busy = 0;
            spin_unlock(&qwq.lock);
            continue;
        }
        kfree(o);
        spin_lock(&qwq.lock);
        int drained = !qhead;
        spin_unlock(&qwq.lock);
        if (drained) vfs_sync();                         /* batch done: flush and mark the volume cleanly unmounted */
    }
}

void persist_note_error(int err)                          /* a disk sync failed somewhere: the next sync call reports it */
{
    if (err && !sync_err) sync_err = err;
}

int persist_take_error(void)                              /* the error to report to a sync call (and forget) */
{
    int e = sync_err;
    sync_err = 0;
    return e;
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
    if (home_on && !restoring && home_state_err && !tree_queued) {       /* Save now after a full disk / an error: try the whole tree again */
        tree_queued = 1;
        enqueue(Q_TREE, "/home", 0, 1);
    }
    spin_lock(&qwq.lock);
    while ((qhead || busy) && !diskfs_boot_away()) waitq_wait_timeout(&qwq, 1000);     /* boot disk out: nothing can be written */
    spin_unlock(&qwq.lock);
}

/* ---- hooks called by vfs.c after a change inside /config or /home (no VFS lock held) ---- */
static int hook_ok(const char *abs, int *ri, const char **rel)
{
    *rel = rel_of(abs, ri);
    if (!*rel || !active(*ri) || is_excluded(*ri, *rel)) return 0;
    if (*ri == R_HOME && current() == restore_thr) return 0;     /* the restore itself writing into /home */
    return 1;
}

/* a change under /config while there is no store (read-only CD boot): persist_attach keeps those files */
static void note_ram(const char *abs)
{
    int ri = 0;
    const char *rel;
    if (enabled || !ram_track || cfg_restoring) return;
    rel = rel_of(abs, &ri);
    if (rel && ri == R_CFG && strncmp(rel, "ram-backup", 10)) ram_changed = 1;
}

void persist_file_closed(const char *abs)
{
    int ri = 0;
    const char *rel = rel_of(abs, &ri);
    note_ram(abs);
    if (!rel) return;
    int conf = ri == R_CFG && enabled && async && ci_eq(rel, "storage.conf");
    if (hook_ok(abs, &ri, &rel)) {
        if (async) enqueue(Q_FILE, abs, 0, ri == R_HOME); else do_file(abs);
    }
    if (conf) enqueue(Q_CONF, "", 0, 0);                 /* after the file itself is saved */
}

void persist_mkdir(const char *abs)
{
    int ri = 0;
    const char *rel;
    note_ram(abs);
    if (!hook_ok(abs, &ri, &rel)) return;
    if (async) enqueue(Q_MKDIR, abs, 0, ri == R_HOME); else do_mkdir(abs);
}

void persist_removed(const char *abs)
{
    int ri = 0;
    const char *rel;
    note_ram(abs);
    if (!hook_ok(abs, &ri, &rel)) return;
    if (ri == R_HOME) note_deleted(abs);
    if (async) enqueue(Q_REMOVED, abs, 0, ri == R_HOME); else do_removed(abs);
}

void persist_renamed(const char *from, const char *to)
{
    int a = 0, b = 0;
    note_ram(from); note_ram(to);
    const char *ra = rel_of(from, &a), *rb = rel_of(to, &b);
    int use = ra ? a : rb ? b : -1;
    if (use < 0 || !active(use)) return;
    if (ra && a == R_HOME) note_deleted(from);
    if (async) enqueue(Q_RENAMED, from, to, use == R_HOME); else do_renamed(from, to);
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
        if (is_excluded(R_CFG, r)) continue;
        struct ntos_stat st;
        if (vfs_stat(0, s, &st)) continue;
        if (st.mode & NTOS_S_DIR) { vfs_mkdir(0, d); restore_dir(s, d, r, depth + 1); continue; }
        size_t sz = 0;
        uint8_t *data = st.size <= roots[R_CFG].maxfile ? vfs_read_all(0, s, &sz) : 0;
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

/* ---- /disk/HOME -> /home (background thread). A file that already exists in RAM is kept (the user wrote it meanwhile). */
static void restore_home(const char *dsrc, const char *ram, int depth, int skip)     /* skip: only count (the tree was deleted meanwhile) */
{
    struct file *f;
    if (depth > HOME_DEPTH || vfs_open(0, dsrc, NTOS_O_READ | NTOS_O_DIR, &f)) return;
    struct ntos_dirent *ents = kmalloc(8 * sizeof *ents);
    if (!ents) { file_unref(f); return; }
    for (int n; (n = file_readdir(f, ents, 8)) > 0;) {
        for (int i = 0; i < n; i++) {
            char s[PBUF], d[PBUF], *nm = ents[i].name;
            size_t l = strlen(nm);
            ksnprintf(s, sizeof s, "%s/%s", dsrc, nm);
            if (l > 4 && !strcmp(nm + l - 4, ".NEW")) {  /* half-done rewrite */
                char base[PBUF];
                ksnprintf(base, sizeof base, "%.*s", (int)(l - 4), s);
                if (exists(base, 0)) { vfs_unlink(0, s); continue; }
                if (vfs_rename(0, s, base)) continue;
                ksnprintf(s, sizeof s, "%s", base);
                nm[l - 4] = 0;
            }
            ksnprintf(d, sizeof d, "%s/%s", ram, nm);
            struct ntos_stat st;
            if (vfs_stat(0, s, &st)) continue;
            int gone = skip || was_deleted(d);
            if (st.mode & NTOS_S_DIR) { if (!gone) vfs_mkdir(0, d); restore_home(s, d, depth + 1, gone); continue; }
            home_files++;
            home_bytes += st.size;
            if (restore_delay_ms) sleep_ms(restore_delay_ms);
            if (gone || was_deleted(d) || exists(d, 0)) continue;
            int r = copy_stream(s, d);
            if (r) kprintf("NTOS: persist: cannot restore %s (error %d)\n", d, r);
        }
    }
    kfree(ents);
    file_unref(f);
}

static void restore_thread(void *arg)
{
    int then_mirror = arg != 0;
    restore_thr = current();
    home_files = home_bytes = 0;
    const char *dl = cmdline_get("homerestoredelay");
    restore_delay_ms = 0;
    for (; dl && *dl >= '0' && *dl <= '9'; dl++) restore_delay_ms = restore_delay_ms * 10 + (uint32_t)(*dl - '0');
    restore_home(roots[R_HOME].disk, "/home", 0, 0);
    restore_thr = 0;
    kprintf("NTOS: persist: home restored %llu files\n", (unsigned long long)home_files);
    restoring = 0;
    spin_lock(&del_lock);
    del_n = 0;
    spin_unlock(&del_lock);
    persist_kick();
    if (then_mirror && home_on && !tree_queued) { tree_queued = 1; enqueue(Q_TREE, "/home", 0, 1); }   /* save what was already in RAM */
}

static void start_restore(int then_mirror)
{
    restoring = 1;
    if (!thread_create("home-restore", restore_thread, (void *)(uintptr_t)then_mirror)) restoring = 0;
}

void persist_restore(void)
{
    struct ntos_persist_status ps;
    diskfs_persist_status(&ps);
    vfs_mkdir(0, "/config");
    if (ps.state == NTOS_PERSIST_NONE) { kprintf("NTOS: persist: no boot volume, /config is RAM only\n"); ram_track = 1; return; }
    restore_dir(roots[R_CFG].disk, "/config", "", 0);
    enabled = ps.state == NTOS_PERSIST_OK;                 /* only now: the copies above must not be written back */
    if (enabled && !worker_thr && !cmdline_has("persist-sync")) {      /* write-behind everywhere (the worker may already run: persist_attach) (persist-sync on the command line: synchronous saves) */
        worker_thr = thread_create("persist", worker, 0);
        async = worker_thr != 0;
    }
    kprintf("NTOS: persist: /config %s (%s)\n", enabled ? "is saved to the boot medium" : "is restored but the boot medium is read-only", ps.dev_name);
    if (cmdline_has("homesave")) {                          /* tests: force /home saving on without storage.conf */
        home_cap_cfg = diskfs_boot_slow() ? (1ull << 20) : (64ull << 20);
        const char *hc = cmdline_get("homecap");              /* KiB */
        if (hc && hc[0] >= '0' && hc[0] <= '9') { uint64_t k = 0; for (; *hc >= '0' && *hc <= '9'; hc++) k = k * 10 + (uint64_t)(*hc - '0'); home_cap_cfg = k * 1024; }
        if (enabled && async) { home_on = 1; start_restore(0); }
    } else {
        apply_conf();
        /* apply_conf started the restore with a tree mirror after it; at boot that is only needed for files created meanwhile */
    }
    ram_track = 1;
}

/* the RAM /config tree copied below /config/ram-backup (the backup itself and its own changes are not counted) */
static void backup_dir(const char *src, const char *dst, int depth)
{
    struct file *f;
    if (depth > 4 || vfs_open(0, src, NTOS_O_READ | NTOS_O_DIR, &f)) return;
    struct ntos_dirent *ents = kmalloc(32 * sizeof *ents);
    int n = ents ? file_readdir(f, ents, 32) : 0;
    file_unref(f);
    vfs_mkdir(0, dst);
    for (int i = 0; i < n; i++) {
        char s[PBUF], d[PBUF];
        if (!depth && !strcmp(ents[i].name, "ram-backup")) continue;
        ksnprintf(s, sizeof s, "%s/%s", src, ents[i].name);
        ksnprintf(d, sizeof d, "%s/%s", dst, ents[i].name);
        struct ntos_stat st;
        if (vfs_stat(0, s, &st)) continue;
        if (st.mode & NTOS_S_DIR) backup_dir(s, d, depth + 1);
        else if (st.size <= roots[R_CFG].maxfile) copy_stream(s, d);
    }
    kfree(ents);
}

/* Booted from a CD, /config was only restored: a USB stick became /disk (diskfs_media_mount: NTOSCFG.TXT, or SYS_MEDIA_STORE). Load its /config and save to it
 * from now on. Files changed in RAM meanwhile are first copied to /config/ram-backup (they are saved to the stick too). Returns NTOS_MEDIA_SETTINGS_LOADED / _KEPT, 0 = no store. */
int persist_attach(void)
{
    struct ntos_persist_status ps;
    if (enabled) return 0;
    diskfs_persist_status(&ps);
    if (ps.state != NTOS_PERSIST_OK) return 0;
    int kept = ram_changed;
    cfg_restoring = 1;
    if (kept) backup_dir("/config", "/config/ram-backup", 0);
    restore_dir(roots[R_CFG].disk, "/config", "", 0);       /* the stick's settings win; enabled is still 0: no write-back */
    cfg_restoring = 0;
    ram_changed = 0;
    enabled = 1;
    if (!cmdline_has("persist-sync") && !worker_thr) {
        worker_thr = thread_create("persist", worker, 0);
        async = worker_thr != 0;
    }
    kprintf("NTOS: persist: /config is saved to the boot medium (%s), the settings store\n", ps.dev_name);
    if (kept) kprintf("NTOS: persist: settings from the stick loaded; changes made before it was plugged in were kept in /config/ram-backup\n");
    if (kept && async) enqueue(Q_CTREE, "", 0, 0);              /* the backup and files only RAM had go to the stick */
    apply_conf();
    return kept ? NTOS_MEDIA_SETTINGS_KEPT : NTOS_MEDIA_SETTINGS_LOADED;
}

void persist_status(struct ntos_persist_status *out)
{
    diskfs_persist_status(out);
    if (out->state == NTOS_PERSIST_OK && last_err) out->state = NTOS_PERSIST_ERROR;
    out->save_failed = (last_err ? 1u : 0u) | (home_state_err == NTOS_HOME_ERROR || home_state_err == NTOS_HOME_FULL ? 2u : 0u);   /* bit 0: /config, bit 1: /home */
    if (diskfs_boot_away()) out->save_failed = 0;               /* a disk that was taken away is not a failed save */
    out->reserved = 0;
    spin_lock(&qwq.lock);
    out->pending = qlen + (unsigned)busy;                   /* changes still to be written; 0 = everything is saved */
    spin_unlock(&qwq.lock);
    out->home_state = !home_on ? NTOS_HOME_OFF : restoring ? NTOS_HOME_RESTORING : home_state_err ? (uint32_t)home_state_err : NTOS_HOME_ON;
    out->home_files = (uint32_t)home_files;
    out->home_bytes = home_bytes;
    out->home_cap = home_on ? home_bytes + home_headroom(0) : 0;
}
