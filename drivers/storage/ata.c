/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* ATA PIO (IDE) disks on the legacy channels 0x1F0/0x170: polled, interrupts masked (nIEN),
 * LBA28 and LBA48. Serialised by blk.c's mutex. Non-512-byte sectors are ignored. ATAPI drives (CD/DVD) are "cdN": the drive is registered
 * with or without a disc, poll_media (about once a second, kernel/diskfs.c) notices discs coming and going. */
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
    uint8_t slave, lba48, atapi;
    uint8_t noevent;                    /* ATAPI: GET EVENT STATUS NOTIFICATION is not supported */
    uint8_t known, lost;                /* ATAPI: poll_media has reported the disc / a read found it gone */
    uint32_t sectors28;
    uint32_t cd_blocks;                 /* ATAPI: 2048-byte blocks on the medium */
    uint8_t *cd_buf;                    /* ATAPI: 64 KiB bounce buffer */
};

static struct ata_dev devs[4];
static int ndev, ncd;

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
    if (inb(d->io + R_LBA1) == 0x14 && inb(d->io + R_LBA2) == 0xEB) return 1;     /* ATAPI signature */
    if (inb(d->io + R_LBA1) || inb(d->io + R_LBA2)) return -1;       /* SATA signature: not a plain ATA disk */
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

/* ---- ATAPI (CD-ROM / DVD): PACKET command, PIO. The medium is exposed as 512-byte sectors (4 per 2048-byte block). ---- */
#define R_FEAT 1

/* one packet command with a 12-byte CDB; up to buflen bytes of the data phase go to buf (the rest is discarded). 0 = ok */
static int atapi_cmd(struct ata_dev *d, const uint8_t *cdb, void *buf, uint32_t buflen, uint32_t *got)
{
    if (wait_not_busy(d, 2000)) return -1;
    outb(d->ctl, 2);
    outb(d->io + R_DEV, 0xA0 | (d->slave << 4));
    delay400(d);
    outb(d->io + R_FEAT, 0);
    outb(d->io + R_COUNT, 0);
    outb(d->io + R_LBA1, 0xFE); outb(d->io + R_LBA2, 0xFF);          /* byte count limit 65534 */
    outb(d->io + R_CMD, 0xA0);
    delay400(d);
    if (wait(d, ST_BSY | ST_DRQ, ST_DRQ, 3000)) return -1;
    for (int i = 0; i < 6; i++) outw(d->io + R_DATA, (uint16_t)(cdb[2 * i] | cdb[2 * i + 1] << 8));
    uint8_t *p = buf;
    uint32_t n = 0;
    for (;;) {
        delay400(d);
        uint64_t t0 = time_ms();
        uint8_t st;
        while ((st = altstatus(d)) & ST_BSY) if (time_ms() - t0 > 10000) return -1;
        if (st & ST_ERR) return -1;
        if (!(st & ST_DRQ)) break;                                   /* command complete */
        uint32_t len = inb(d->io + R_LBA1) | (uint32_t)inb(d->io + R_LBA2) << 8;
        for (uint32_t i = 0; i < len; i += 2) {
            uint16_t w = inw(d->io + R_DATA);
            if (n + 1 < buflen) { p[n] = (uint8_t)w; p[n + 1] = (uint8_t)(w >> 8); }
            n += 2;
        }
    }
    if (got) *got = n < buflen ? n : buflen;
    return 0;
}

static int atapi_lost(struct ata_dev *d);

static int atapi_read(struct blkdev *b, uint64_t lba, uint32_t n, void *buf)
{
    struct ata_dev *d = b->drv;
    uint8_t *o = buf;
    while (n) {
        uint64_t blk0 = lba / 4;
        uint32_t skip = (uint32_t)(lba % 4) * 512;
        uint32_t nb = (skip + n * 512 + 2047) / 2048;
        if (nb > 32) nb = 32;                                        /* 64 KiB per command */
        uint8_t cdb[12] = { 0x28, 0, (uint8_t)(blk0 >> 24), (uint8_t)(blk0 >> 16), (uint8_t)(blk0 >> 8), (uint8_t)blk0, 0,
                            (uint8_t)(nb >> 8), (uint8_t)nb, 0, 0, 0 };
        uint32_t got = 0;
        int r = -1;
        for (int tries = 0; tries < 3 && r; tries++) {
            r = atapi_cmd(d, cdb, d->cd_buf, nb * 2048, &got);
            if (r && atapi_lost(d)) return -1;
        }
        if (r || got != nb * 2048) return -1;
        uint32_t avail = nb * 2048 - skip;
        uint32_t take = avail < n * 512 ? avail : n * 512;
        memcpy(o, d->cd_buf + skip, take);
        o += take; lba += take / 512; n -= take / 512;
    }
    return 0;
}

/* 0 = ready, 1 = no medium, 2 = ready after a change (unit attention), -1 = not ready (yet) or anything else */
static int atapi_state(struct ata_dev *d)
{
    static const uint8_t tur[12] = { 0 };
    if (atapi_cmd(d, tur, 0, 0, 0) == 0) return 0;
    uint8_t sense[18] = { 0 }, rs[12] = { 0x03, 0, 0, 0, 18, 0 };
    uint32_t got = 0;
    if (atapi_cmd(d, rs, sense, 18, &got) || got < 14) return -1;    /* this also clears the unit attention */
    uint8_t key = sense[2] & 15, asc = sense[12];
    if (key == 2 && asc == 0x3A) return 1;                           /* NOT READY, medium not present */
    if (key == 6) return 2;                                          /* UNIT ATTENTION: medium may have changed */
    return -1;
}

/* PREVENT/ALLOW MEDIUM REMOVAL: while a disc is in use the drive's eject button only raises an event (GET EVENT STATUS), see poll_media */
static void atapi_lock(struct ata_dev *d, int on)
{
    uint8_t cdb[12] = { 0x1E, 0, 0, 0, (uint8_t)(on ? 1 : 0), 0 };
    atapi_cmd(d, cdb, 0, 0, 0);
}

/* GET EVENT STATUS NOTIFICATION, media class, polled: the event code (1 = eject requested, 2 = new media, 3 = removal, 4 = changed), 0 = none, -1 = not supported */
static int atapi_event(struct ata_dev *d)
{
    uint8_t cdb[12] = { 0x4A, 1, 0, 0, 0x10, 0, 0, 0, 8, 0 };
    uint32_t got = 0;
    if (d->noevent) return -1;
    uint8_t ev[8] = { 0 };
    if (atapi_cmd(d, cdb, ev, 8, &got)) { d->noevent = 1; return -1; }
    if (got < 8 || (ev[2] & 7) != 4) { d->noevent = 1; return -1; }
    return ev[4] & 15;
}

/* READ CAPACITY of the disc in the drive: 0 = a disc with 2048-byte blocks, now described by blk.nsect */
static int atapi_load(struct ata_dev *d)
{
    uint8_t cap[8], rc[12] = { 0x25 };
    uint32_t got = 0;
    if (atapi_cmd(d, rc, cap, 8, &got) || got != 8) return -1;
    uint32_t last = (uint32_t)cap[0] << 24 | cap[1] << 16 | cap[2] << 8 | cap[3];
    uint32_t bsz = (uint32_t)cap[4] << 24 | cap[5] << 16 | cap[6] << 8 | cap[7];
    if (bsz != 2048 || last >= 0x3FFFFFFFu) return -1;
    d->cd_blocks = last + 1;
    d->blk.nsect = (uint64_t)d->cd_blocks * 4;
    d->blk.nomedia = 0;
    atapi_lock(d, 1);
    return 0;
}

/* A command failed: was it the disc (taken out, or swapped: unit attention)? Then nothing may be read from the new one under the old volume. */
static int atapi_lost(struct ata_dev *d)
{
    uint8_t rs[12] = { 0x03, 0, 0, 0, 18, 0 };
    uint32_t got = 0;
    uint8_t sense[18] = { 0 };
    if (atapi_cmd(d, rs, sense, 18, &got) || got < 14) return 0;
    uint8_t key = sense[2] & 15, asc = sense[12];
    if (key == 6 || (key == 2 && asc == 0x3A)) { d->lost = 1; d->blk.nomedia = 1; d->blk.nsect = 0; return 1; }
    return 0;
}

/* blkdev.poll_media (blk.c's mutex held). The old disc is "gone" before the new one is looked at, so a volume of the old one never reads the new. */
static int atapi_poll(struct blkdev *b)
{
    struct ata_dev *d = b->drv;
    if (d->known && d->lost) { d->known = d->lost = 0; return 2; }       /* a read ran into the change first */
    if (d->known && atapi_event(d) == 1) return 3;                         /* the eject button was pressed */
    int s = atapi_state(d);
    if (s == 1 || (s == 2 && d->known)) {
        b->nomedia = 1; b->nsect = 0; d->lost = 0;
        if (!d->known) return 0;
        d->known = 0;
        return 2;
    }
    if (s < 0 || (s == 0 && d->known)) return 0;
    if (atapi_load(d)) return 0;
    d->known = 1; d->lost = 0;
    return 1;
}

/* blkdev.eject: after an orderly eject from the desktop: open the tray */
static void atapi_eject(struct blkdev *b)
{
    struct ata_dev *d = b->drv;
    static const uint8_t ss[12] = { 0x1B, 0, 0, 0, 0x02, 0 };        /* START STOP UNIT: LoEj, no start */
    blk_lock();
    atapi_lock(d, 0);
    atapi_cmd(d, ss, 0, 0, 0);
    b->nomedia = 1; b->nsect = 0; d->known = d->lost = 0;
    blk_unlock();
}

static int atapi_init(struct ata_dev *d)
{
    uint16_t id[256];
    outb(d->io + R_DEV, 0xA0 | (d->slave << 4));
    delay400(d);
    outb(d->io + R_CMD, 0xA1);                                       /* IDENTIFY PACKET DEVICE */
    delay400(d);
    if (wait(d, ST_BSY | ST_DRQ, ST_DRQ, 3000)) return -1;
    for (int i = 0; i < 256; i++) id[i] = inw(d->io + R_DATA);
    if (((id[0] >> 8) & 0x1F) != 5) return -1;                       /* not a CD-ROM/DVD */
    if ((id[0] & 3) != 0) return -1;                                 /* 12-byte packets only */
    d->cd_buf = kmalloc(65536);
    if (!d->cd_buf) return -1;
    d->blk.nomedia = 1; d->blk.nsect = 0;
    int ready = 0;
    for (int i = 0; i < 10 && !ready; i++) {
        int s = atapi_state(d);
        if (s == 1) break;                                           /* empty tray: a disc may come later (poll_media) */
        if (s == 0) { ready = 1; break; }
        sleep_ms(100);                                               /* unit attention cleared by the sense, or still spinning up */
    }
    if (ready) {
        if (atapi_load(d)) kprintf("NTOS: ata: %s: the disc cannot be used (no 2048-byte blocks)\n", d->blk.name);
        else d->known = 1;
    }
    d->atapi = 1;
    d->blk.ro = 1;
    d->blk.removable = 1;
    d->blk.optical = 1;
    d->blk.poll_media = atapi_poll;
    d->blk.eject = atapi_eject;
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
            int ir = identify(d);
            if (ir == 1) {                                           /* CD-ROM: "cd0", read only, 512-byte view of 2048-byte blocks */
                if (atapi_init(d) || ncd >= 2) continue;
                d->blk.name[0] = 'c'; d->blk.name[1] = 'd'; d->blk.name[2] = (char)('0' + ncd); d->blk.name[3] = 0;
                d->blk.drv = d;
                d->blk.read = atapi_read;
                if (blk_register(&d->blk) == 0) { ndev++; ncd++; }
                continue;
            }
            if (ir) continue;
            d->blk.name[0] = 'a'; d->blk.name[1] = 't'; d->blk.name[2] = 'a'; d->blk.name[3] = (char)('0' + ndev); d->blk.name[4] = 0;
            d->blk.drv = d;
            d->blk.read = ata_read;
            d->blk.write = ata_write;
            d->blk.panic_ok = 1;
            d->blk.flush = ata_flush;
            if (blk_register(&d->blk) == 0) ndev++;
        }
    }
}
