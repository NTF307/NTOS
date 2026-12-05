/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Floppy disk controller (Intel 82077 / PC standard, ports 0x3F0..0x3F7): drives A and B, 1.44 MB 3.5" (CMOS type 4),
 * polled (no IRQ 6), ISA DMA channel 2 through a 16 KiB bounce buffer below 16 MiB. One command moves up to the end
 * of a track so sequential sectors cost one revolution, not one each. The motor is kept on while the driver is in
 * use and stopped by flush (the VFS sync path calls it). Serialised by blk.c's mutex.
 * Disk change: the DIR register's bit 7 (the drive's disk-change line) is watched by changed(): a swapped or removed disk makes
 * every transfer fail ("stale") until the VFS has dropped the old volume and called ack_change, so a write can never land on
 * another disk through the old volume's cached FAT. An empty drive is probed (recalibrate + step) every few seconds. */
#include <ntos/driver.h>
#include <string.h>
#include "../../kernel/blk.h"

#define DOR   0x3F2
#define MSR   0x3F4
#define FIFO  0x3F5
#define CCR   0x3F7        /* write: data rate */
#define DIR_R 0x3F7        /* read: disk change */

#define MSR_RQM  0x80
#define MSR_DIO  0x40
#define MSR_BUSY 0x10

#define SPT   18
#define HEADS 2
#define CYLS  80
#define NSECT (SPT * HEADS * CYLS)
#define BUFSZ (SPT * 512)

struct fdd {
    struct blkdev blk;
    int unit, cyl, motor;
    int empty;                      /* no disk in the drive (last probe) */
    int stale;                      /* the disk changed: refuse I/O until ack_change */
    int unreported;                 /* ... and a transfer noticed it before changed() did: changed() still has to report it */
    int wp;
    uint64_t probe_at;              /* empty drive: next probe */
};
static struct fdd fds[2];
static struct fdd *cur = &fds[0];   /* the drive the next command is for (set under blk.c's mutex) */
static uint8_t *buf;
static paddr_t buf_p;


static void dor_apply(void)
{
    outb(DOR, (uint8_t)(0x0C | cur->unit | (fds[0].motor ? 0x10 : 0) | (fds[1].motor ? 0x20 : 0)));
}

static int wr(uint8_t b)
{
    uint64_t t0 = time_ms();
    while ((inb(MSR) & (MSR_RQM | MSR_DIO)) != MSR_RQM) if (time_ms() - t0 > 500) return -1;
    outb(FIFO, b);
    return 0;
}

static int rd(uint32_t ms)
{
    uint64_t t0 = time_ms();
    while ((inb(MSR) & (MSR_RQM | MSR_DIO)) != (MSR_RQM | MSR_DIO)) if (time_ms() - t0 > ms) return -1;
    return inb(FIFO);
}

static void wait_ms(uint32_t ms) { uint64_t t0 = time_ms(); while (time_ms() - t0 < ms) udelay(50); }

static int sense_int(int *st0, int *pcn)
{
    if (wr(0x08)) return -1;
    int a = rd(500);
    if (a < 0) return -1;
    *st0 = a;
    if (a == 0x80) { *pcn = -1; return 0; }                                  /* invalid: nothing pending */
    *pcn = rd(500);
    return *pcn < 0 ? -1 : 0;
}

static int reset(void)
{
    outb(DOR, 0x00);
    wait_ms(2);
    outb(DOR, 0x0C);                                                         /* controller enabled, DMA on, drive A selected, motors off */
    for (int i = 0; i < 2; i++) { fds[i].motor = 0; fds[i].cyl = -1; }
    uint64_t t0 = time_ms();
    while (!(inb(MSR) & MSR_RQM)) if (time_ms() - t0 > 500) return -1;
    for (int i = 0; i < 4; i++) { int a, b; if (sense_int(&a, &b)) return -1; }
    outb(CCR, 0);                                                            /* 500 kbit/s */
    if (wr(0x03) || wr(0xDF) || wr(0x02)) return -1;                         /* SPECIFY: SRT 3 ms, HUT/HLT, DMA mode */
    return 0;
}

static void motor_on(void)
{
    if (!cur->motor) {
        cur->motor = 1;
        dor_apply();
        wait_ms(500);                                                        /* spin-up */
    }
}

static int wait_seek(int cyl)
{
    uint64_t t0 = time_ms();
    while (time_ms() - t0 < 1500) {
        int st0, pcn;
        wait_ms(5);
        if (sense_int(&st0, &pcn)) return -1;
        if (st0 == 0x80) continue;
        if ((st0 & 0xE0) != 0x20) return -1;                                 /* not seek-end, or error bits */
        if (cyl >= 0 && pcn != cyl) return -1;
        return 0;
    }
    return -1;
}

static int recalibrate(void)
{
    for (int i = 0; i < 2; i++) {                                            /* the first can stop 77 steps short on a dirty disk */
        if (wr(0x07) || wr((uint8_t)cur->unit)) return -1;
        if (wait_seek(0) == 0) { cur->cyl = 0; return 0; }
    }
    cur->cyl = -1;
    return -1;
}

static int seek(int cyl)
{
    if (cur->cyl == cyl) return 0;
    if (cur->cyl < 0 && recalibrate()) return -1;
    if (cur->cyl == cyl) return 0;
    if (wr(0x0F) || wr((uint8_t)cur->unit) || wr((uint8_t)cyl)) return -1;
    if (wait_seek(cyl)) { cur->cyl = -1; return -1; }
    cur->cyl = cyl;
    wait_ms(15);                                                             /* head settle */
    return 0;
}

static void dma_setup(uint32_t len, int write)
{
    uint32_t a = (uint32_t)buf_p;
    outb(0x0A, 0x06);                                                        /* mask channel 2 */
    outb(0x0C, 0xFF);                                                        /* clear byte flip-flop */
    outb(0x04, (uint8_t)a); outb(0x04, (uint8_t)(a >> 8));
    outb(0x81, (uint8_t)(a >> 16));
    outb(0x0C, 0xFF);
    outb(0x05, (uint8_t)(len - 1)); outb(0x05, (uint8_t)((len - 1) >> 8));
    outb(0x0B, write ? 0x4A : 0x46);                                         /* single mode, channel 2: memory->device / device->memory */
    outb(0x0A, 0x02);                                                        /* unmask */
}

/* one command on one track: n sectors starting at sector s (0-based) of (cyl, head). 0 = ok */
static int xfer(int cyl, int head, int s, int n, int write)
{
    if (seek(cyl)) return -1;
    dma_setup((uint32_t)n * 512, write);
    uint8_t c[9] = { write ? 0x45 : 0x46, (uint8_t)(head << 2 | cur->unit), (uint8_t)cyl, (uint8_t)head, (uint8_t)(s + 1), 2,
                     (uint8_t)(s + n), 0x1B, 0xFF };                         /* MFM, no multi-track, no skip; EOT = last sector of the run */
    for (int i = 0; i < 9; i++) if (wr(c[i])) return -1;
    int r[7];
    for (int i = 0; i < 7; i++) { r[i] = rd(i ? 500 : 4000); if (r[i] < 0) return -1; }
    if (r[0] & 0xC0) { if (write && (r[1] & 0x02)) return -2; return -1; }   /* -2: write protected */
    return 0;
}

static int run(struct fdd *f, uint64_t lba, uint32_t n, uint8_t *data, int write)
{
    cur = f;
    if (f->stale || f->empty) return -1;
    motor_on();
    if (inb(DIR_R) & 0x80) { f->stale = f->unreported = 1; return -1; }                      /* the disk was changed behind our back */
    while (n) {
        int cyl = (int)(lba / (SPT * HEADS)), head = (int)(lba / SPT) % HEADS, s = (int)(lba % SPT);
        int c = SPT - s < (int)n ? SPT - s : (int)n;
        int r = -1;
        for (int tries = 0; tries < 4 && r; tries++) {
            if (tries) { cur->cyl = -1; if (tries == 3) reset(); motor_on(); }
            if (write) memcpy(buf, data, (size_t)c * 512);
            r = xfer(cyl, head, s, c, write);
            if (r == -2) return -1;
        }
        if (r) return -1;
        if (!write) memcpy(data, buf, (size_t)c * 512);
        data += c * 512; lba += (uint64_t)c; n -= (uint32_t)c;
    }
    return 0;
}

static int fd_read(struct blkdev *b, uint64_t lba, uint32_t n, void *p) { return run(b->drv, lba, n, p, 0); }
static int fd_write(struct blkdev *b, uint64_t lba, uint32_t n, const void *p) { return run(b->drv, lba, n, (uint8_t *)(uintptr_t)p, 1); }

static int fd_flush(struct blkdev *b)                                         /* writes are synchronous: all that is left is to stop the motor */
{
    cur = b->drv;
    if (cur->motor) { cur->motor = 0; dor_apply(); }
    return 0;
}

static int dsk_line(void) { return inb(DIR_R) & 0x80; }

static void select_cur(void) { dor_apply(); }

/* look at the drive's disk-change line; if it is set, step the head to clear it and see whether a disk is in there.
 * 1 = something changed (disk swapped, removed, or inserted) */
static int fd_changed(struct blkdev *b)
{
    struct fdd *f = b->drv;
    cur = f;
    if (f->stale && !f->unreported) return 0;                                /* already reported, waiting for ack_change */
    select_cur();
    int line = dsk_line();
    if (!f->unreported) {
        if (!line && !f->empty) return 0;                                    /* same disk */
        if (f->empty && time_ms() < f->probe_at) return 0;
        if (!line) {                                                         /* the line is clear but we thought it empty */
            f->empty = 0; f->stale = 1; return 1;
        }
    }
    f->unreported = 0;
    motor_on();
    cur->cyl = -1;
    int ok = recalibrate() == 0 && seek(1) == 0;
    if (ok) ok = recalibrate() == 0;
    int still = dsk_line();
    fd_flush(b);
    f->probe_at = time_ms() + 3000;
    if (!ok || still) {                                                      /* no disk (the line stays up without one) */
        if (f->empty) return 0;
        f->empty = 1; f->blk.nomedia = 1; f->stale = 1;
        return 1;
    }
    f->empty = 0; f->blk.nomedia = 0; f->stale = 1;
    return 1;
}

/* panic dump: another CPU may have been in the middle of a command; start from a reset controller */
static int fd_panic_prep(struct blkdev *b)
{
    struct fdd *f = b->drv;
    if (f->stale || f->empty) return -1;
    cur = f;
    return reset();
}

static void fd_ack(struct blkdev *b)
{
    struct fdd *f = b->drv;
    f->stale = 0;
    b->nomedia = (uint8_t)f->empty;
    /* write protect of the (new) disk */
    if (!f->empty) {
        cur = f; motor_on();
        int wp = 0;
        if (!wr(0x04) && !wr((uint8_t)f->unit)) { int st3 = rd(500); wp = st3 >= 0 && (st3 & 0x40); }
        fd_flush(b);
        b->ro = (uint8_t)wp; b->write = wp ? 0 : fd_write;
    }
}

static void probe_drive(int u)
{
    struct fdd *f = &fds[u];
    memset(f, 0, sizeof *f);
    f->unit = u; f->cyl = -1;
    cur = f;
    motor_on();
    if (recalibrate()) { fd_flush(&f->blk); f->blk.drv = 0; kprintf("NTOS: fdc: no usable drive %c\n", 'A' + u); return; }
    int wp = 0;
    if (!wr(0x04) && !wr((uint8_t)u)) { int st3 = rd(500); wp = st3 >= 0 && (st3 & 0x40); }   /* SENSE DRIVE STATUS: write protect */
    f->empty = dsk_line() != 0;                                                              /* the line stays up in an empty drive */
    if (f->empty) { seek(1); recalibrate(); f->empty = dsk_line() != 0; }                    /* a step clears it when there is a disk */
    f->blk.drv = f;
    fd_flush(&f->blk);
    strcpy(f->blk.name, u ? "fd1" : "fd0");
    f->blk.nsect = NSECT; f->blk.removable = 1; f->blk.slow = 1; f->blk.ro = (uint8_t)wp; f->blk.nomedia = (uint8_t)f->empty;
    f->blk.read = fd_read; f->blk.write = wp ? 0 : fd_write; f->blk.flush = fd_flush;
    f->blk.changed = fd_changed; f->blk.ack_change = fd_ack;
    f->blk.panic_ok = 1; f->blk.panic_prep = fd_panic_prep;       /* polled, no locks (the DMA bounce buffer is ours alone) */
    blk_register(&f->blk);
}

void fdc_probe(void)
{
    outb(0x70, 0x10);
    uint8_t types = inb(0x71);
    if ((types >> 4) != 4 && (types & 15) != 4) return;                      /* CMOS: no 1.44 MB drive */
    if (inb(MSR) == 0xFF) return;                                            /* no controller */
    buf = blk_dma_low(BUFSZ, &buf_p);
    if (!buf) return;
    if (reset()) { kprintf("NTOS: fdc: controller reset failed\n"); return; }
    if ((types >> 4) == 4) probe_drive(0);
    if ((types & 15) == 4) probe_drive(1);
}
