/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Removable media: the table behind SYS_MEDIA_LIST, auto-mount at /usb, /usb2, ..., and NTOS_EV_MEDIA for the desktop shell. */
#include "blk.h"
#include "proc.h"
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
    if (mr > 0) return;
    mounted = mr == 0;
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
    m->i.flags = (mounted ? NTOS_MEDIA_MOUNTED : NTOS_MEDIA_NOFS) | (ro || b->ro ? NTOS_MEDIA_RO : 0);
    uint32_t id = m->i.id;
    mutex_unlock(&mx);
    kprintf("NTOS: media: %s inserted%s%s\n", b->name, mounted ? ", mounted at " : ", no FAT volume", mounted ? m->i.mount : "");
    post(NTOS_MEDIA_INSERTED, id);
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
    mutex_unlock(&mx);
    return n;
}

/* Only a mount point of a listed, present medium: never /disk, /config or anything else */
int media_eject(const char *mount)
{
    struct blkdev *b = 0;
    mutex_lock(&mx);
    for (int i = 0; i < NTOS_MEDIA_MAX; i++)
        if (tab[i].used && tab[i].b && (tab[i].i.flags & NTOS_MEDIA_MOUNTED) && !strcmp(tab[i].i.mount, mount)) b = tab[i].b;
    mutex_unlock(&mx);
    if (!b) return -NTOS_ENOENT;
    gone(b, NTOS_MEDIA_EJECTED, 1);
    if (b->eject) b->eject(b);                                              /* the driver keeps the medium quiet until re-plug */
    return 0;
}
