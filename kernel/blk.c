/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Block-device registry and the serialising wrappers around driver read/write. */
#include "kernel.h"
#include "blk.h"

static struct blkdev *devs[BLK_MAX];
static int ndevs;
static struct mutex blk_mx = MUTEX_INIT;

int blk_register(struct blkdev *d)
{
    if (ndevs >= BLK_MAX) return -1;
    devs[ndevs++] = d;
    kprintf("NTOS: blk: %s %llu sectors (%llu MiB)%s\n", d->name, (unsigned long long)d->nsect,
            (unsigned long long)(d->nsect / 2048), d->ro ? " ro" : "");
    return 0;
}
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

int blk_write(struct blkdev *d, uint64_t lba, uint32_t n, const void *buf)
{
    if (!n) return 0;
    if (!d->write || d->ro || lba >= d->nsect || n > d->nsect - lba) return -1;
    mutex_lock(&blk_mx);
    int r = d->write(d, lba, n, buf);
    mutex_unlock(&blk_mx);
    return r;
}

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
