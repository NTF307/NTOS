/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* ATA PIO (IDE) disks on the legacy channels 0x1F0/0x170: polled, interrupts masked (nIEN),
 * LBA28 and LBA48. Serialised by blk.c's mutex. ATAPI and non-512-byte sectors are ignored. */
#include <ntos/driver.h>
#include <string.h>
#include "../../kernel/blk.h"

#define R_DATA 0
#define R_ERR  1
#define R_COUNT 2
#define R_LBA0 3
#define R_LBA1 4
#define R_LBA2 5
#define R_DEV  6
#define R_CMD  7          /* status on read */
#define ST_ERR 0x01
#define ST_DRQ 0x08
#define ST_DF  0x20
#define ST_BSY 0x80

struct ata_dev {
    struct blkdev blk;
    uint16_t io, ctl;
    uint8_t slave, lba48;
    uint32_t sectors28;
};

static struct ata_dev devs[4];
static int ndev;

static uint8_t altstatus(const struct ata_dev *d) { return inb(d->ctl); }
static void delay400(const struct ata_dev *d) { for (int i = 0; i < 4; i++) (void)altstatus(d); }

static int wait(const struct ata_dev *d, uint8_t mask, uint8_t want, uint32_t ms)
{
    uint64_t t0 = time_ms();
    for (;;) {
        uint8_t s = altstatus(d);
        if (s & (ST_ERR | ST_DF)) return -1;
        if ((s & mask) == want) return 0;
        if (time_ms() - t0 > ms) return -2;
    }
}

static int wait_not_busy(const struct ata_dev *d, uint32_t ms)
{
    uint64_t t0 = time_ms();
    while (altstatus(d) & ST_BSY) if (time_ms() - t0 > ms) return -2;
    return 0;
}

static void select(const struct ata_dev *d, uint64_t lba, uint32_t n, int lba48)
{
    outb(d->ctl, 2);                                                 /* nIEN: no interrupts */
    if (lba48) {
        outb(d->io + R_DEV, 0x40 | (d->slave << 4));
        delay400(d);
        outb(d->io + R_COUNT, (uint8_t)(n >> 8));
        outb(d->io + R_LBA0, (uint8_t)(lba >> 24));
        outb(d->io + R_LBA1, (uint8_t)(lba >> 32));
        outb(d->io + R_LBA2, (uint8_t)(lba >> 40));
        outb(d->io + R_COUNT, (uint8_t)n);
        outb(d->io + R_LBA0, (uint8_t)lba);
        outb(d->io + R_LBA1, (uint8_t)(lba >> 8));
        outb(d->io + R_LBA2, (uint8_t)(lba >> 16));
    } else {
        outb(d->io + R_DEV, 0xE0 | (d->slave << 4) | ((lba >> 24) & 0x0F));
        delay400(d);
        outb(d->io + R_COUNT, (uint8_t)n);
        outb(d->io + R_LBA0, (uint8_t)lba);
        outb(d->io + R_LBA1, (uint8_t)(lba >> 8));
        outb(d->io + R_LBA2, (uint8_t)(lba >> 16));
    }
}

static int ata_read(struct blkdev *b, uint64_t lba, uint32_t n, void *buf)
{
    struct ata_dev *d = b->drv;
    uint16_t *p = buf;
    while (n) {
        uint32_t c = n > 128 ? 128 : n;
        int l48 = d->lba48 && (lba + c > 0x0FFFFFFF);
        if (!d->lba48 && lba + c > 0x0FFFFFFF) return -1;
        if (wait_not_busy(d, 2000)) return -1;
        select(d, lba, c, l48);
        outb(d->io + R_CMD, l48 ? 0x24 : 0x20);
        for (uint32_t s = 0; s < c; s++) {
            delay400(d);
            if (wait(d, ST_BSY | ST_DRQ, ST_DRQ, 3000)) return -1;
            for (int i = 0; i < 256; i++) *p++ = inw(d->io + R_DATA);
        }
        lba += c; n -= c;
    }
    return 0;
}

static int ata_flush(struct blkdev *b)
{
    struct ata_dev *d = b->drv;
    if (wait_not_busy(d, 2000)) return -1;
    outb(d->io + R_DEV, 0xE0 | (d->slave << 4));
    delay400(d);
    outb(d->io + R_CMD, d->lba48 ? 0xEA : 0xE7);
    return wait(d, ST_BSY, 0, 10000);
}

static int ata_write(struct blkdev *b, uint64_t lba, uint32_t n, const void *buf)
{
    struct ata_dev *d = b->drv;
    const uint16_t *p = buf;
    while (n) {
        uint32_t c = n > 64 ? 64 : n;
        int l48 = d->lba48 && (lba + c > 0x0FFFFFFF);
        if (!d->lba48 && lba + c > 0x0FFFFFFF) return -1;
        if (wait_not_busy(d, 2000)) return -1;
        select(d, lba, c, l48);
        outb(d->io + R_CMD, l48 ? 0x34 : 0x30);
        for (uint32_t s = 0; s < c; s++) {
            delay400(d);
            if (wait(d, ST_BSY | ST_DRQ, ST_DRQ, 3000)) return -1;
            for (int i = 0; i < 256; i++) outw(d->io + R_DATA, *p++);
        }
        if (wait(d, ST_BSY, 0, 5000)) return -1;
        lba += c; n -= c;
    }
    return 0;
}

static int identify(struct ata_dev *d)
{
    outb(d->ctl, 2);
    outb(d->io + R_DEV, 0xA0 | (d->slave << 4));
    delay400(d);
    if (altstatus(d) == 0xFF) return -1;                             /* floating bus: nothing here */
    outb(d->io + R_COUNT, 0); outb(d->io + R_LBA0, 0); outb(d->io + R_LBA1, 0); outb(d->io + R_LBA2, 0);
    outb(d->io + R_CMD, 0xEC);
    delay400(d);
    if (altstatus(d) == 0) return -1;
    if (wait_not_busy(d, 3000)) return -1;
    if (inb(d->io + R_LBA1) || inb(d->io + R_LBA2)) return -1;       /* ATAPI/SATA signature: not a plain ATA disk */
    if (wait(d, ST_DRQ, ST_DRQ, 3000)) return -1;
    uint16_t id[256];
    for (int i = 0; i < 256; i++) id[i] = inw(d->io + R_DATA);
    if (id[0] & 0x8000) return -1;                                   /* not an ATA device */
    d->sectors28 = id[60] | (uint32_t)id[61] << 16;
    d->lba48 = (id[83] & 0x0400) != 0;
    uint64_t n = d->sectors28;
    if (d->lba48) n = (uint64_t)id[100] | (uint64_t)id[101] << 16 | (uint64_t)id[102] << 32 | (uint64_t)id[103] << 48;
    if (!(id[49] & 0x0200) || !n) return -1;                         /* no LBA */
    if ((id[106] & 0xC000) == 0x4000 && (id[106] & 0x1000)) {        /* logical sector size reported */
        uint32_t words = id[117] | (uint32_t)id[118] << 16;
        if (words != 256) return -1;
    }
    d->blk.nsect = n;
    return 0;
}

void ata_probe(void)
{
    static const uint16_t io[2] = { 0x1F0, 0x170 }, ctl[2] = { 0x3F6, 0x376 };
    for (int ch = 0; ch < 2; ch++) {
        if (inb(io[ch] + R_CMD) == 0xFF && inb(ctl[ch]) == 0xFF) continue;   /* no channel */
        for (int sl = 0; sl < 2 && ndev < 4; sl++) {
            struct ata_dev *d = &devs[ndev];
            memset(d, 0, sizeof *d);
            d->io = io[ch]; d->ctl = ctl[ch]; d->slave = (uint8_t)sl;
            if (identify(d)) continue;
            d->blk.name[0] = 'a'; d->blk.name[1] = 't'; d->blk.name[2] = 'a'; d->blk.name[3] = (char)('0' + ndev); d->blk.name[4] = 0;
            d->blk.drv = d;
            d->blk.read = ata_read;
            d->blk.write = ata_write;
            d->blk.flush = ata_flush;
            if (blk_register(&d->blk) == 0) ndev++;
        }
    }
}
