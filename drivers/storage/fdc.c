/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Floppy disk controller (Intel 82077 / PC standard, ports 0x3F0..0x3F7): drive A only, 1.44 MB 3.5" (CMOS type 4),
 * polled (no IRQ 6), ISA DMA channel 2 through a 16 KiB bounce buffer below 16 MiB. One command moves up to the end
 * of a track so sequential sectors cost one revolution, not one each. The motor is kept on while the driver is in
 * use and stopped by flush (the VFS sync path calls it). Serialised by blk.c's mutex. */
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

static struct blkdev fd;
static uint8_t *buf;
static paddr_t buf_p;
static int motor, cur_cyl = -1;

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
    outb(DOR, 0x0C);                                                         /* controller enabled, DMA on, drive A selected, motor off */
    motor = 0; cur_cyl = -1;
    uint64_t t0 = time_ms();
    while (!(inb(MSR) & MSR_RQM)) if (time_ms() - t0 > 500) return -1;
    for (int i = 0; i < 4; i++) { int a, b; if (sense_int(&a, &b)) return -1; }
    outb(CCR, 0);                                                            /* 500 kbit/s */
    if (wr(0x03) || wr(0xDF) || wr(0x02)) return -1;                         /* SPECIFY: SRT 3 ms, HUT/HLT, DMA mode */
    return 0;
}

static void motor_on(void)
{
    if (!motor) {
        outb(DOR, 0x1C);
        motor = 1;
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
        if (wr(0x07) || wr(0x00)) return -1;
        if (wait_seek(0) == 0) { cur_cyl = 0; return 0; }
    }
    cur_cyl = -1;
    return -1;
}

static int seek(int cyl)
{
    if (cur_cyl == cyl) return 0;
    if (cur_cyl < 0 && recalibrate()) return -1;
    if (cur_cyl == cyl) return 0;
    if (wr(0x0F) || wr(0x00) || wr((uint8_t)cyl)) return -1;
    if (wait_seek(cyl)) { cur_cyl = -1; return -1; }
    cur_cyl = cyl;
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
    uint8_t c[9] = { write ? 0x45 : 0x46, (uint8_t)(head << 2), (uint8_t)cyl, (uint8_t)head, (uint8_t)(s + 1), 2,
                     (uint8_t)(s + n), 0x1B, 0xFF };                         /* MFM, no multi-track, no skip; EOT = last sector of the run */
    for (int i = 0; i < 9; i++) if (wr(c[i])) return -1;
    int r[7];
    for (int i = 0; i < 7; i++) { r[i] = rd(i ? 500 : 4000); if (r[i] < 0) return -1; }
    if (r[0] & 0xC0) { if (write && (r[1] & 0x02)) return -2; return -1; }   /* -2: write protected */
    return 0;
}

static int run(uint64_t lba, uint32_t n, uint8_t *data, int write)
{
    motor_on();
    while (n) {
        int cyl = (int)(lba / (SPT * HEADS)), head = (int)(lba / SPT) % HEADS, s = (int)(lba % SPT);
        int c = SPT - s < (int)n ? SPT - s : (int)n;
        int r = -1;
        for (int tries = 0; tries < 4 && r; tries++) {
            if (tries) { cur_cyl = -1; if (tries == 3) reset(); motor_on(); }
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

static int fd_read(struct blkdev *b, uint64_t lba, uint32_t n, void *p) { (void)b; return run(lba, n, p, 0); }
static int fd_write(struct blkdev *b, uint64_t lba, uint32_t n, const void *p) { (void)b; return run(lba, n, (uint8_t *)(uintptr_t)p, 1); }

static int fd_flush(struct blkdev *b)                                         /* writes are synchronous: all that is left is to stop the motor */
{
    (void)b;
    if (motor) { outb(DOR, 0x0C); motor = 0; }
    return 0;
}

void fdc_probe(void)
{
    outb(0x70, 0x10);
    if ((inb(0x71) >> 4) != 4) return;                                       /* CMOS: no 1.44 MB drive A */
    if (inb(MSR) == 0xFF) return;                                            /* no controller */
    buf = blk_dma_low(BUFSZ, &buf_p);
    if (!buf) return;
    if (reset()) { kprintf("NTOS: fdc: controller reset failed\n"); return; }
    motor_on();
    if (recalibrate()) { fd_flush(0); kprintf("NTOS: fdc: no usable drive\n"); return; }
    int wp = 0;
    if (!wr(0x04) && !wr(0x00)) { int st3 = rd(500); wp = st3 >= 0 && (st3 & 0x40); }   /* SENSE DRIVE STATUS: write protect */
    fd_flush(0);
    memset(&fd, 0, sizeof fd);
    strcpy(fd.name, "fd0");
    fd.nsect = NSECT; fd.removable = 1; fd.slow = 1; fd.ro = (uint8_t)wp;
    fd.read = fd_read; fd.write = wp ? 0 : fd_write; fd.flush = fd_flush;
    blk_register(&fd);
}
