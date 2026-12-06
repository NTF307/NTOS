/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Removable media: the table behind SYS_MEDIA_LIST, auto-mount at /usb, /usb2, ..., and NTOS_EV_MEDIA for the desktop shell. */
#include "blk.h"
#include "proc.h"
#include "vfs.h"
#include <ntos/gfx.h>

void gfxsrv_shell_event(const struct ntos_event *ev);

#define GONE_MS 30000
static struct media {
    struct ntos_media_info i;
    struct blkdev *b;                   /* NULL once gone */
    uint64_t gone_at;
    uint8_t  used;
} tab[NTOS_MEDIA_MAX];
static struct mutex mx = MUTEX_INIT;
static uint32_t next_id = 1;
static volatile int ready;              /* the VFS and the boot volume exist: sticks found earlier are picked up by media_start() */

static void post(int what, uint32_t id)
{
    struct ntos_event e;
    memset(&e, 0, sizeof e);
    e.type = NTOS_EV_MEDIA;
    e.window = -1;
    e.button = (uint8_t)what;
    e.key = id;
    gfxsrv_shell_event(&e);
}

static void expire(void)                                                    /* mx held */
{
    uint64_t now = time_ms();
    for (int i = 0; i < NTOS_MEDIA_MAX; i++)
        if (tab[i].used && !tab[i].b && now - tab[i].gone_at > GONE_MS) tab[i].used = 0;
}

void media_inserted(struct blkdev *b)
{
    char mnt[16] = "", label[16] = "";
    int ro = b->ro, mounted = 0;
    char path[20];
    if (!ready) return;
    mutex_lock(&mx);
    for (int i = 0; i < NTOS_MEDIA_MAX; i++) if (tab[i].used && tab[i].b == b) { mutex_unlock(&mx); return; }
    mutex_unlock(&mx);
    int mr = diskfs_media_mount(b, mnt, sizeof mnt - 1, label, sizeof label, &ro);
    if (mr == 1) return;                                                    /* the boot volume of a hard disk */
    int boot = mr >= 2;
    mounted = mr == 0 || boot;
    if (boot) { diskfs_boot_device(label, sizeof label); strcpy(mnt, "disk"); ro = b->ro; }
    mutex_lock(&mx);
    expire();
    struct media *m = 0;
    for (int i = 0; i < NTOS_MEDIA_MAX && !m; i++) if (!tab[i].used) m = &tab[i];
    if (!m) {                                                               /* full: drop the oldest gone entry */
        for (int i = 0; i < NTOS_MEDIA_MAX; i++) if (!tab[i].b && (!m || tab[i].gone_at < m->gone_at)) m = &tab[i];
    }
    if (!m) { mutex_unlock(&mx); if (mounted) diskfs_media_unmount(b, 0); return; }   /* 16 media at once: not tracked */
    memset(m, 0, sizeof *m);
    m->used = 1; m->b = b;
    m->i.id = next_id++;
    m->i.size = b->nsect * 512;
    strncpy(m->i.dev, b->name, sizeof m->i.dev - 1);
    if (mounted) {
        path[0] = '/'; strncpy(path + 1, mnt, sizeof path - 2); path[sizeof path - 1] = 0;
        strncpy(m->i.mount, path, sizeof m->i.mount - 1);
        strncpy(m->i.label, label, sizeof m->i.label - 1);
    }
    m->i.flags = (mounted ? NTOS_MEDIA_MOUNTED : NTOS_MEDIA_NOFS) | (ro || b->ro ? NTOS_MEDIA_RO : 0) | (boot ? NTOS_MEDIA_BOOT : 0);
    uint32_t id = m->i.id;
    mutex_unlock(&mx);
    kprintf("NTOS: media: %s inserted%s%s%s\n", b->name, mounted ? ", mounted at " : ", no FAT volume", mounted ? m->i.mount : "", boot ? " (the NTOS disk)" : "");
    if (mr != 2) post(NTOS_MEDIA_INSERTED, id);                              /* the boot disk found at start-up is no news; coming back is */
    int se = diskfs_store_event();                                          /* a stick became the settings store while the CD is /disk */
    if (se) post(se, id);
}

static void gone(struct blkdev *b, int what, int flush)
{
    struct media *m = 0;
    mutex_lock(&mx);
    for (int i = 0; i < NTOS_MEDIA_MAX; i++) if (tab[i].used && tab[i].b == b) m = &tab[i];
    if (m) { m->b = 0; m->gone_at = time_ms(); }
    mutex_unlock(&mx);
    if (!m) return;
    diskfs_media_unmount(b, flush);
    mutex_lock(&mx);
    m->i.flags = (m->i.flags & ~NTOS_MEDIA_MOUNTED) | NTOS_MEDIA_GONE;
    uint32_t id = m->i.id;
    mutex_unlock(&mx);
    kprintf("NTOS: media: %s %s\n", b->name, what == NTOS_MEDIA_EJECTED ? "ejected, unmounted" : "removed, unmounted");
    post(what, id);
}

/* After the boot volume is mounted: removable media that showed up during device enumeration */
void media_start(void)
{
    ready = 1;
    for (int i = 0; i < blk_count(); i++) {
        struct blkdev *b = blk_get(i);
        if (b && b->removable && (b->eject || b->changed) && !b->nomedia) media_inserted(b);
    }
    diskfs_floppy_start();
}

void media_removed(struct blkdev *b)
{
    diskfs_boot_removed(b);                                                 /* the boot stick: /disk goes away until it is back */
    gone(b, NTOS_MEDIA_REMOVED, 0);
}

int media_list(struct ntos_media_info *out, int max)
{
    int n = 0;
    mutex_lock(&mx);
    expire();
    for (int i = 0; i < NTOS_MEDIA_MAX && n < max; i++) if (tab[i].used) out[n++] = tab[i].i;
    /* oldest first */
    for (int a = 1; a < n; a++)
        for (int c = a; c > 0 && out[c].id < out[c - 1].id; c--) { struct ntos_media_info t = out[c]; out[c] = out[c - 1]; out[c - 1] = t; }
    int cd = diskfs_booted_from_cd();
    for (int i = 0; i < n; i++)                                            /* a stick that could be the settings store */
        if (cd && (out[i].flags & NTOS_MEDIA_MOUNTED) && !(out[i].flags & (NTOS_MEDIA_RO | NTOS_MEDIA_BOOT | NTOS_MEDIA_GONE))) out[i].flags |= NTOS_MEDIA_CAN_STORE;
    mutex_unlock(&mx);
    return n;
}

/* SYS_MEDIA_STORE: "Use this stick for settings" */
int media_store(const char *mount)
{
    struct blkdev *b = 0;
    uint32_t id = 0;
    mutex_lock(&mx);
    for (int i = 0; i < NTOS_MEDIA_MAX; i++)
        if (tab[i].used && tab[i].b && (tab[i].i.flags & NTOS_MEDIA_MOUNTED) && !strcmp(tab[i].i.mount, mount)) { b = tab[i].b; id = tab[i].i.id; break; }
    mutex_unlock(&mx);
    if (!b) return -NTOS_ENOENT;
    int r = diskfs_store_adopt(b);
    if (r) return r;
    mutex_lock(&mx);
    for (int i = 0; i < NTOS_MEDIA_MAX; i++)
        if (tab[i].used && tab[i].i.id == id) { strcpy(tab[i].i.mount, "/disk"); tab[i].i.flags |= NTOS_MEDIA_BOOT; }
    mutex_unlock(&mx);
    int se = diskfs_store_event();
    if (se) post(se, id);
    return 0;
}

/* The NTOS disk is ejected from the desktop: the queued /config and /home saves are written first (minutes on a floppy), so this runs
 * in a thread. The entry is BUSY meanwhile; when it is done /disk is unmounted (saves wait for the disk from now on) and EJECTED is sent. */
static volatile int ej_running;                                             /* 1 = writing the queue (cancellable), 2 = unmounting (not any more) */
static volatile int ej_cancel;

static uint32_t cmd_ms(const char *key, uint32_t def)                       /* tests: ejectstall=<ms>, ejecttimeout=<ms> */
{
    const char *v = cmdline_get(key);
    if (!v || *v < '0' || *v > '9') return def;
    uint32_t n = 0;
    while (*v >= '0' && *v <= '9') n = n * 10 + (uint32_t)(*v++ - '0');
    return n;
}

static void eject_failed(uint32_t id, const char *why)
{
    mutex_lock(&mx);
    for (int i = 0; i < NTOS_MEDIA_MAX; i++) if (tab[i].used && tab[i].i.id == id) tab[i].i.flags &= ~NTOS_MEDIA_BUSY;
    mutex_unlock(&mx);
    kprintf("NTOS: media: eject of the NTOS disk %s: /disk stays mounted, the saves go on as usual\n", why);
    ej_running = 0;
    post(NTOS_MEDIA_EJECT_FAILED, id);
}

static void boot_eject_thread(void *arg)
{
    uint32_t id = (uint32_t)(uintptr_t)arg;
    struct blkdev *b = 0;
    static int stall_used;
    uint64_t t0 = time_ms(), last = t0, stall = stall_used ? 0 : cmd_ms("ejectstall", 0), limit = cmd_ms("ejecttimeout", 60000);
    stall_used = 1;                                                         /* the test stall applies to the first eject only */
    unsigned prev = ~0u;
    for (;;) {                                                              /* the queue first: /config, then /home; no progress for a minute = give up */
        struct ntos_persist_status ps;
        persist_status(&ps);
        uint64_t now = time_ms();
        if (now - t0 >= stall && (!ps.pending || diskfs_boot_away())) break;
        if (ps.pending < prev) { prev = ps.pending; last = now; }
        if (ej_cancel) { ej_cancel = 0; eject_failed(id, "was cancelled"); return; }
        if (now - last > limit) { eject_failed(id, "gave up: the saves made no progress"); return; }
        sleep_ms(50);
    }
    mutex_lock(&mx);                                                        /* the point of no return: a cancel that got in before it still wins */
    int late = ej_cancel;
    if (!late) ej_running = 2;
    mutex_unlock(&mx);
    if (late) { ej_cancel = 0; eject_failed(id, "was cancelled"); return; }
    vfs_sync();                                                             /* and the FAT with the "clean" mark */
    mutex_lock(&mx);
    for (int i = 0; i < NTOS_MEDIA_MAX; i++) if (tab[i].used && tab[i].i.id == id) b = tab[i].b;
    mutex_unlock(&mx);
    if (!b) { ej_running = 0; return; }                                     /* pulled meanwhile: REMOVED was sent */
    kprintf("NTOS: media: the NTOS disk is saved, ejecting %s\n", b->name);
    diskfs_boot_removed(b);                                                 /* /disk away, saves wait for it */
    mutex_lock(&mx);
    for (int i = 0; i < NTOS_MEDIA_MAX; i++) if (tab[i].used && tab[i].i.id == id) {
        tab[i].b = 0; tab[i].gone_at = time_ms();
        tab[i].i.flags = (tab[i].i.flags & ~(NTOS_MEDIA_MOUNTED | NTOS_MEDIA_BUSY)) | NTOS_MEDIA_GONE;
    }
    mutex_unlock(&mx);
    if (b->eject) b->eject(b);
    ej_running = 0;
    post(NTOS_MEDIA_EJECTED, id);
}

static int refuse_open(const char *mount, int skip)
{
    char p[96];
    char nm[16];
    strncpy(nm, mount + 1, sizeof nm - 1); nm[sizeof nm - 1] = 0;
    if (!vfs_disk_busy(nm, skip, p, sizeof p)) return 0;
    kprintf("NTOS: media: eject %s refused: %s is open\n", mount, p);
    return -NTOS_EBUSY;
}

/* A drive's eject button (optical drives): the same as the desktop's eject of its volume; a disc without a mounted volume is just released */
int media_eject_dev(struct blkdev *b)
{
    char mount[sizeof tab[0].i.mount] = "";
    uint32_t id = 0;
    mutex_lock(&mx);
    for (int i = 0; i < NTOS_MEDIA_MAX; i++)
        if (tab[i].used && tab[i].b == b && (tab[i].i.flags & NTOS_MEDIA_MOUNTED)) { strncpy(mount, tab[i].i.mount, sizeof mount - 1); id = tab[i].i.id; break; }
    mutex_unlock(&mx);
    if (mount[0]) {
        int r = media_eject(mount, 0);
        if (r) post(NTOS_MEDIA_EJECT_FAILED, id);                           /* the button was pressed but a file is open: the desktop says so */
        return r;
    }
    gone(b, NTOS_MEDIA_EJECTED, 0);
    if (b->eject) b->eject(b);
    return 0;
}

/* Only a mount point of a listed, present medium: never /config or anything else; /disk only as the listed NTOS disk */
int media_eject(const char *mount, uint32_t flags)
{
    if (flags & NTOS_MEDIA_EJECT_CANCEL) {                                  /* only a running eject of the NTOS disk */
        if (strcmp(mount, "/disk") || !ej_running) return -NTOS_ENOENT;
        mutex_lock(&mx);
        int ok = ej_running == 1;
        if (ok) ej_cancel = 1;
        mutex_unlock(&mx);
        return ok ? 0 : -NTOS_EBUSY;                                        /* already unmounting: too late */
    }
    struct blkdev *b = 0;
    int boot = 0;
    uint32_t id = 0;
    mutex_lock(&mx);
    for (int i = 0; i < NTOS_MEDIA_MAX; i++)
        if (tab[i].used && tab[i].b && (tab[i].i.flags & NTOS_MEDIA_MOUNTED) && !strcmp(tab[i].i.mount, mount)) {
            b = tab[i].b; boot = (tab[i].i.flags & NTOS_MEDIA_BOOT) != 0; id = tab[i].i.id;
            if (boot && (ej_running || (tab[i].i.flags & NTOS_MEDIA_BUSY))) { mutex_unlock(&mx); return -NTOS_EBUSY; }
        }
    mutex_unlock(&mx);
    if (!b) return -NTOS_ENOENT;
    int r = refuse_open(mount, boot);
    if (r) return r;
    if (diskfs_cd_is_boot(b)) { kprintf("NTOS: media: eject %s refused: NTOS was started from this disc\n", mount); return -NTOS_EBUSY; }
    if (!boot) {
        gone(b, NTOS_MEDIA_EJECTED, 1);
        if (b->eject) b->eject(b);                                          /* the driver keeps the medium quiet until re-plug */
        return 0;
    }
    mutex_lock(&mx);
    if (ej_running) { mutex_unlock(&mx); return -NTOS_EBUSY; }
    ej_running = 1;
    ej_cancel = 0;
    for (int i = 0; i < NTOS_MEDIA_MAX; i++) if (tab[i].used && tab[i].i.id == id) tab[i].i.flags |= NTOS_MEDIA_BUSY;
    mutex_unlock(&mx);
    kprintf("NTOS: media: ejecting the NTOS disk %s: writing the queued saves first\n", b->name);
    thread_create("eject", boot_eject_thread, (void *)(uintptr_t)id);
    return 0;
}
