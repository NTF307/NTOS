/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Block-device registry and the serialising wrappers around driver read/write. */
#include "kernel.h"
#include "blk.h"

static struct blkdev *devs[BLK_MAX];
static int ndevs;                                 /* highest used slot + 1 */
static struct mutex blk_mx = MUTEX_INIT;
static struct mutex reg_mx = MUTEX_INIT;         /* the registry itself (not held during I/O) */

int blk_register(struct blkdev *d)
{
    mutex_lock(&reg_mx);
    int i = 0;
    while (i < ndevs && devs[i]) i++;
    if (i >= BLK_MAX) { mutex_unlock(&reg_mx); return -1; }
    devs[i] = d;
    if (i == ndevs) ndevs++;
    mutex_unlock(&reg_mx);
    kprintf("NTOS: blk: %s %llu sectors (%llu MiB)%s\n", d->name, (unsigned long long)d->nsect,
            (unsigned long long)(d->nsect / 2048), d->ro ? " ro" : "");
    return 0;
}
void blk_unregister(struct blkdev *d)
{
    mutex_lock(&reg_mx);
    for (int i = 0; i < ndevs; i++)
        if (devs[i] == d) { devs[i] = 0; break; }
    while (ndevs && !devs[ndevs - 1]) ndevs--;
    mutex_unlock(&reg_mx);
}

int blk_pin(struct blkdev *d)
{
    int r = -1;
    mutex_lock(&reg_mx);
    for (int i = 0; i < ndevs; i++)
        if (devs[i] == d) { d->pinned = 1; r = 0; break; }
    mutex_unlock(&reg_mx);
    return r;
}

void blk_unpin(struct blkdev *d) { d->pinned = 0; }

int blk_count(void) { return ndevs; }
struct blkdev *blk_get(int i) { return i >= 0 && i < ndevs ? devs[i] : 0; }

int blk_read(struct blkdev *d, uint64_t lba, uint32_t n, void *buf)
{
    if (!n) return 0;
    if (lba >= d->nsect || n > d->nsect - lba) return -1;
    mutex_lock(&blk_mx);
    int r = d->read(d, lba, n, buf);
    mutex_unlock(&blk_mx);
    return r;
}

static long inj_left;                              /* failure injection (command line "failinject"): the nth write from now fails, once */
int blk_inject_write(long n)
{
    if (!cmdline_has("failinject")) { kprintf("NTOS: blk: failure injection needs failinject on the command line\n"); return -1; }
    inj_left = n;
    kprintf("NTOS: blk: the write number %ld from now will fail\n", n);
    return 0;
}

int blk_write(struct blkdev *d, uint64_t lba, uint32_t n, const void *buf)
{
    if (!n) return 0;
    if (!d->write || d->ro || lba >= d->nsect || n > d->nsect - lba) return -1;
    mutex_lock(&blk_mx);
    if (inj_left > 0 && --inj_left == 0) { mutex_unlock(&blk_mx); kprintf("NTOS: blk: injected write failure on %s lba %llu\n", d->name, (unsigned long long)lba); return -1; }
    int r = d->write(d, lba, n, buf);
    mutex_unlock(&blk_mx);
    return r;
}

int blk_changed(struct blkdev *d)
{
    if (!d->changed) return 0;
    mutex_lock(&blk_mx);
    int r = d->changed(d);
    mutex_unlock(&blk_mx);
    return r;
}

void blk_ack_change(struct blkdev *d)
{
    if (!d->ack_change) return;
    mutex_lock(&blk_mx);
    d->ack_change(d);
    mutex_unlock(&blk_mx);
}

int blk_poll_media(struct blkdev *d)
{
    if (!d->poll_media) return 0;
    mutex_lock(&blk_mx);
    int r = d->poll_media(d);
    mutex_unlock(&blk_mx);
    return r;
}

void blk_lock(void) { mutex_lock(&blk_mx); }
void blk_unlock(void) { mutex_unlock(&blk_mx); }

int blk_flush(struct blkdev *d)
{
    if (!d->flush) return 0;
    mutex_lock(&blk_mx);
    int r = d->flush(d);
    mutex_unlock(&blk_mx);
    return r;
}

void *blk_dma_low(size_t size, paddr_t *phys)
{
    size_t pages = (size + 4095) / 4096;
    paddr_t p = pmm_alloc_contig(pages, 16, 16 * MIB);
    if (!p) return 0;
    void *v = P2V(p);
    memset(v, 0, pages * 4096);
    *phys = p;
    return v;
}

void blk_init(void)
{
    ata_probe();
    fdc_probe();
    if (!ndevs) kprintf("NTOS: blk: no block devices\n");
}
