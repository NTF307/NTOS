/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* AHCI (SATA) disks: polled, one command slot, DMA through a 64 KiB bounce buffer per port (callers'
 * buffers need not be physically contiguous). 512-byte sectors; LBA48 when the drive has it. Commands are polled; the only interrupts
 * are the port-change ones (PxIS.PCS / PRCS): a disk plugged into or pulled out of a hot-plug capable port appears as a removable
 * "sataN" (in the media table like a USB stick) or goes away. Every wait has a timeout. Serialised by blk.c's mutex. ATAPI drives (CD/DVD, PACKET command, PIO
 * data phase) show up as read-only "cdN" with 512-byte sectors (the drive stays registered without a disc: poll_media notices discs coming and going); port multipliers are ignored. */
#include <ntos/driver.h>
#include <string.h>
#include "../../kernel/blk.h"

#define HBA_CAP   0x00
#define HBA_GHC   0x04
#define HBA_IS    0x08
#define HBA_PI    0x0C
#define GHC_AE    (1u << 31)
#define PX(p)     (0x100 + (p) * 0x80)
#define PX_CLB    0x00
#define PX_CLBU   0x04
#define PX_FB     0x08
#define PX_FBU    0x0C
#define PX_IS     0x10
#define PX_IE     0x14
#define PX_CMD    0x18
#define PX_TFD    0x20
#define PX_SIG    0x24
#define PX_SSTS   0x28
#define PX_SCTL   0x2C
#define PX_SERR   0x30
#define PX_SACT   0x34
#define PX_CI     0x38
#define CMD_ST    (1u << 0)
#define CMD_FRE   (1u << 4)
#define CMD_FR    (1u << 14)
#define CMD_CR    (1u << 15)
#define TFD_ERR   0x01
#define TFD_DRQ   0x08
#define TFD_BSY   0x80
#define IS_TFES   (1u << 30)
#define IS_PCS    (1u << 6)            /* port connect change */
#define IS_PRCS   (1u << 22)           /* PhyRdy change */
#define GHC_IE    (1u << 1)
#define NPORTS    16
#define NHBA      4
#define BOUNCE    (64 * 1024)

struct ahci_hba {
    volatile uint8_t *abar;
    uint32_t pi;                       /* implemented ports */
    uint8_t irq;                       /* port-change interrupts are on */
};

struct ahci_port {
    struct blkdev blk;
    struct ahci_hba *h;
    uint8_t idx;                       /* port number on the HBA */
    uint8_t state;                     /* 0 free (buffers kept for the next disk), 1 live, 2 dead (a volume still points at blk: never reused), 3 ejected (quiet until unplugged) */
    volatile uint8_t gone;             /* unplugged / ejected: I/O fails at once */
    volatile uint8_t *regs;            /* this port's registers */
    uint8_t *clb, *fis, *ct, *buf;     /* command list, received FIS, command table, bounce buffer */
    paddr_t clb_p, fis_p, ct_p, buf_p;
    uint8_t lba48, atapi;
    uint32_t cd_blocks;                /* ATAPI: 2048-byte blocks on the medium */
    uint8_t noevent;                   /* ATAPI: GET EVENT STATUS NOTIFICATION is not supported */
    uint8_t known, lost;               /* ATAPI: poll_media has reported the disc / a read found it gone */
};

static struct ahci_port ports[NPORTS];
static struct ahci_hba hbas[NHBA];
static int nhba;
static volatile uint32_t sim_off;      /* tests: bit i = port i of the first HBA reads as unplugged */

static uint32_t prd(volatile uint8_t *r, uint32_t off) { return mmio_read32(r, off); }

static int wait_clear(volatile uint8_t *r, uint32_t off, uint32_t mask, uint32_t ms)
{
    uint64_t t0 = time_ms();
    while (prd(r, off) & mask) if (time_ms() - t0 > ms) return -1;
    return 0;
}

static int engine_stop(volatile uint8_t *r)
{
    uint32_t c = prd(r, PX_CMD);
    if (c & (CMD_ST | CMD_CR | CMD_FRE | CMD_FR)) {
        mmio_write32(r, PX_CMD, c & ~(CMD_ST | CMD_FRE));
        if (wait_clear(r, PX_CMD, CMD_CR | CMD_FR, 1000)) return -1;
    }
    return 0;
}

static void engine_start(volatile uint8_t *r)
{
    wait_clear(r, PX_CMD, CMD_CR, 500);
    mmio_write32(r, PX_CMD, prd(r, PX_CMD) | CMD_FRE);
    mmio_write32(r, PX_CMD, prd(r, PX_CMD) | CMD_FRE | CMD_ST);
}

static int issue(struct ahci_port *p, uint32_t flags, uint32_t bytes);

/* After a task-file error (or a command that never finishes) the port is stalled until the engine is restarted (AHCI 1.3.1, 6.2.2.1). A CD drive
 * whose disc was just taken out answers like this, and the next command (TEST UNIT READY, REQUEST SENSE) must find a working port. */
static void recover(struct ahci_port *p)
{
    volatile uint8_t *r = p->regs;
    if (p->gone || engine_stop(r)) return;
    if (prd(r, PX_TFD) & (TFD_BSY | TFD_DRQ)) {                    /* the device is stuck in a data phase: COMRESET (a CD drive that lost its disc under a read) */
        uint32_t sctl = prd(r, PX_SCTL);
        mmio_write32(r, PX_SCTL, (sctl & ~0xFu) | 1);
        for (uint64_t t0 = time_ms(); time_ms() - t0 < 2; ) __asm__ volatile("pause");
        mmio_write32(r, PX_SCTL, sctl & ~0xFu);
        for (uint64_t t0 = time_ms(); (prd(r, PX_SSTS) & 0xF) != 3 && time_ms() - t0 < 1000; ) __asm__ volatile("pause");
        wait_clear(r, PX_TFD, TFD_BSY | TFD_DRQ, 3000);
    }
    mmio_write32(r, PX_SERR, 0xFFFFFFFFu);
    mmio_write32(r, PX_IS, ~(IS_PCS | IS_PRCS));
    engine_start(r);
}

/* one command: FIS in the command table, optional data through the bounce buffer. 0 = ok */
static int run(struct ahci_port *p, uint8_t cmd, uint64_t lba, uint32_t n, int write, uint32_t bytes)
{
    volatile uint8_t *r = p->regs;
    if (p->gone) return -4;
    if (wait_clear(r, PX_TFD, TFD_BSY | TFD_DRQ, 2000)) return -1;
    uint8_t *ct = p->ct;
    memset(ct, 0, 128 + 16);
    ct[0] = 0x27; ct[1] = 0x80; ct[2] = cmd; ct[3] = 0;           /* host-to-device register FIS, command bit */
    ct[4] = (uint8_t)lba; ct[5] = (uint8_t)(lba >> 8); ct[6] = (uint8_t)(lba >> 16);
    ct[7] = 0x40;                                                  /* LBA mode */
    ct[8] = (uint8_t)(lba >> 24); ct[9] = (uint8_t)(lba >> 32); ct[10] = (uint8_t)(lba >> 40);
    if (!p->lba48) { ct[7] = (uint8_t)(0x40 | ((lba >> 24) & 0x0F)); ct[8] = ct[9] = ct[10] = 0; }   /* 28-bit: LBA 24..27 live in the device byte */
    ct[12] = (uint8_t)n; ct[13] = (uint8_t)(n >> 8);
    return issue(p, write ? 1u << 6 : 0, bytes);
}

/* the command table is filled: one PRDT entry for `bytes`, command header 0, issue, wait. flags: header bits (W, A) */
static int issue(struct ahci_port *p, uint32_t flags, uint32_t bytes)
{
    volatile uint8_t *r = p->regs;
    uint8_t *ct = p->ct;
    if (bytes) {                                                   /* one PRDT entry */
        uint8_t *e = ct + 0x80;
        uint64_t a = p->buf_p;
        e[0] = (uint8_t)a; e[1] = (uint8_t)(a >> 8); e[2] = (uint8_t)(a >> 16); e[3] = (uint8_t)(a >> 24);
        e[4] = (uint8_t)(a >> 32); e[5] = (uint8_t)(a >> 40); e[6] = (uint8_t)(a >> 48); e[7] = (uint8_t)(a >> 56);
        uint32_t dbc = bytes - 1;
        e[12] = (uint8_t)dbc; e[13] = (uint8_t)(dbc >> 8); e[14] = (uint8_t)(dbc >> 16);
    }
    uint32_t *h = (uint32_t *)p->clb;                              /* command header 0 */
    h[0] = 5u | flags | (bytes ? 1u << 16 : 0);                    /* CFL 5 dwords, W/A, PRDTL */
    h[1] = 0;
    h[2] = (uint32_t)p->ct_p; h[3] = (uint32_t)(p->ct_p >> 32);
    mmio_write32(r, PX_IS, ~(IS_PCS | IS_PRCS));                   /* a port-change status is the interrupt handler's */
    mmio_write32(r, PX_SERR, 0xFFFFFFFFu);
    __asm__ volatile("" ::: "memory");
    mmio_write32(r, PX_CI, 1);
    uint64_t t0 = time_ms();
    for (;;) {
        if (!(prd(r, PX_CI) & 1)) break;
        if (p->gone) return -4;
        if (prd(r, PX_IS) & IS_TFES) { recover(p); return -2; }
        if (time_ms() - t0 > 8000) { recover(p); return -3; }
    }
    if (prd(r, PX_IS) & IS_TFES) { recover(p); return -2; }
    if (prd(r, PX_TFD) & (TFD_ERR | 0x20)) return -2;
    return 0;
}

static int ahci_read(struct blkdev *b, uint64_t lba, uint32_t n, void *buf)
{
    struct ahci_port *p = b->drv;
    uint8_t *o = buf;
    while (n) {
        uint32_t c = n > BOUNCE / 512 ? BOUNCE / 512 : n;
        int r = p->lba48 ? run(p, 0x25, lba, c, 0, c * 512) : run(p, 0xC8, lba, c, 0, c * 512);
        if (r) return -1;
        memcpy(o, p->buf, (size_t)c * 512);
        o += (size_t)c * 512; lba += c; n -= c;
    }
    return 0;
}

static int ahci_write(struct blkdev *b, uint64_t lba, uint32_t n, const void *buf)
{
    struct ahci_port *p = b->drv;
    const uint8_t *s = buf;
    while (n) {
        uint32_t c = n > BOUNCE / 512 ? BOUNCE / 512 : n;
        memcpy(p->buf, s, (size_t)c * 512);
        int r = p->lba48 ? run(p, 0x35, lba, c, 1, c * 512) : run(p, 0xCA, lba, c, 1, c * 512);
        if (r) return -1;
        s += (size_t)c * 512; lba += c; n -= c;
    }
    return 0;
}

static int ahci_flush(struct blkdev *b)
{
    struct ahci_port *p = b->drv;
    return run(p, p->lba48 ? 0xEA : 0xE7, 0, 0, 0, 0) ? -1 : 0;
}

/* ---- ATAPI ---- */
/* PACKET command with a 12-byte CDB; the data phase lands in the bounce buffer. *got = bytes transferred. 0 = ok */
static int packet(struct ahci_port *p, const uint8_t *cdb, uint32_t bytes, uint32_t *got)
{
    volatile uint8_t *r = p->regs;
    if (p->gone) return -4;
    if (wait_clear(r, PX_TFD, TFD_BSY | TFD_DRQ, 2000)) return -1;
    uint8_t *ct = p->ct;
    memset(ct, 0, 128 + 16);
    ct[0] = 0x27; ct[1] = 0x80; ct[2] = 0xA0;                      /* PACKET, PIO data phase */
    ct[5] = 0xFE; ct[6] = 0xFF;                                    /* byte count limit 65534 */
    memcpy(ct + 0x40, cdb, 12);                                    /* ACMD */
    int rc = issue(p, 1u << 5, bytes);                             /* header bit A: ATAPI */
    if (!rc && got) *got = ((volatile uint32_t *)p->clb)[1];       /* PRDBC */
    return rc;
}

static int atapi_lost(struct ahci_port *d);

static int atapi_read(struct blkdev *b, uint64_t lba, uint32_t n, void *buf)
{
    struct ahci_port *p = b->drv;
    uint8_t *o = buf;
    while (n) {
        uint64_t blk0 = lba / 4;
        uint32_t skip = (uint32_t)(lba % 4) * 512;
        uint32_t nb = (skip + n * 512 + 2047) / 2048;
        if (nb > 32) nb = 32;
        uint8_t cdb[12] = { 0x28, 0, (uint8_t)(blk0 >> 24), (uint8_t)(blk0 >> 16), (uint8_t)(blk0 >> 8), (uint8_t)blk0, 0,
                            (uint8_t)(nb >> 8), (uint8_t)nb, 0, 0, 0 };
        uint32_t got = 0;
        int r = -1;
        for (int tries = 0; tries < 3 && r; tries++) {
            r = packet(p, cdb, nb * 2048, &got);
            if (r && atapi_lost(p)) return -1;
        }
        if (r || got != nb * 2048) return -1;
        uint32_t avail = nb * 2048 - skip;
        uint32_t take = avail < n * 512 ? avail : n * 512;
        memcpy(o, p->buf + skip, take);
        o += take; lba += take / 512; n -= take / 512;
    }
    return 0;
}

/* 0 = ready, 1 = no medium, 2 = ready after a change (unit attention), -1 = not ready (yet) or anything else */
static int atapi_state(struct ahci_port *p)
{
    static const uint8_t tur[12] = { 0 };
    if (packet(p, tur, 0, 0) == 0) return 0;
    uint8_t rs[12] = { 0x03, 0, 0, 0, 18, 0 };
    uint32_t got = 0;
    if (packet(p, rs, 18, &got) || got < 14) return -1;              /* this also clears the unit attention */
    uint8_t key = p->buf[2] & 15, asc = p->buf[12];
    if (key == 2 && asc == 0x3A) return 1;                           /* NOT READY, medium not present */
    if (key == 6) return 2;                                          /* UNIT ATTENTION: medium may have changed */
    return -1;
}

/* PREVENT/ALLOW MEDIUM REMOVAL: while a disc is in use the drive's eject button only raises an event (GET EVENT STATUS), see poll_media */
static void atapi_lock(struct ahci_port *d, int on)
{
    uint8_t cdb[12] = { 0x1E, 0, 0, 0, (uint8_t)(on ? 1 : 0), 0 };
    packet(d, cdb, 0, 0);
}

/* GET EVENT STATUS NOTIFICATION, media class, polled: the event code (1 = eject requested, 2 = new media, 3 = removal, 4 = changed), 0 = none, -1 = not supported */
static int atapi_event(struct ahci_port *d)
{
    uint8_t cdb[12] = { 0x4A, 1, 0, 0, 0x10, 0, 0, 0, 8, 0 };
    uint32_t got = 0;
    if (d->noevent) return -1;
    if (packet(d, cdb, 8, &got)) { d->noevent = 1; return -1; }
    if (got < 8 || (d->buf[2] & 7) != 4) { d->noevent = 1; return -1; }
    return d->buf[4] & 15;
}

/* READ CAPACITY of the disc in the drive: 0 = a disc with 2048-byte blocks, now described by blk.nsect */
static int atapi_load(struct ahci_port *p)
{
    uint8_t rc[12] = { 0x25 };
    uint32_t got = 0;
    if (packet(p, rc, 8, &got) || got != 8) return -1;
    const uint8_t *c = p->buf;
    uint32_t last = (uint32_t)c[0] << 24 | c[1] << 16 | c[2] << 8 | c[3];
    uint32_t bsz = (uint32_t)c[4] << 24 | c[5] << 16 | c[6] << 8 | c[7];
    if (bsz != 2048 || last >= 0x3FFFFFFFu) return -1;
    p->cd_blocks = last + 1;
    p->blk.nsect = (uint64_t)p->cd_blocks * 4;
    p->blk.nomedia = 0;
    atapi_lock(p, 1);
    return 0;
}

/* A command failed: was it the disc (taken out, or swapped: unit attention)? Then nothing may be read from the new one under the old volume. */
static int atapi_lost(struct ahci_port *d)
{
    uint8_t rs[12] = { 0x03, 0, 0, 0, 18, 0 };
    uint32_t got = 0;
    if (packet(d, rs, 18, &got) || got < 14) return 0;
    const uint8_t *sense = d->buf;
    uint8_t key = sense[2] & 15, asc = sense[12];
    if (key == 6 || (key == 2 && asc == 0x3A)) { d->lost = 1; d->blk.nomedia = 1; d->blk.nsect = 0; return 1; }
    return 0;
}

/* blkdev.poll_media (blk.c's mutex held); see ata.c */
static int atapi_poll(struct blkdev *b)
{
    struct ahci_port *d = b->drv;
    if (d->gone) return 0;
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
    struct ahci_port *p = b->drv;
    static const uint8_t ss[12] = { 0x1B, 0, 0, 0, 0x02, 0 };        /* START STOP UNIT: LoEj, no start */
    blk_lock();
    if (!p->gone) { atapi_lock(p, 0); packet(p, ss, 0, 0); }
    b->nomedia = 1; b->nsect = 0; p->known = p->lost = 0;
    blk_unlock();
}

static int atapi_identify(struct ahci_port *p)
{
    if (run(p, 0xA1, 0, 0, 0, 512)) return -1;                     /* IDENTIFY PACKET DEVICE */
    const uint16_t *id = (const uint16_t *)p->buf;
    if (((id[0] >> 8) & 0x1F) != 5 || (id[0] & 3)) return -1;      /* CD/DVD with 12-byte packets only */
    p->blk.nomedia = 1; p->blk.nsect = 0;
    int ready = 0;
    for (int i = 0; i < 10 && !ready; i++) {
        int s = atapi_state(p);
        if (s == 1) break;                                         /* empty tray: a disc may come later (poll_media) */
        if (s == 0) { ready = 1; break; }
        sleep_ms(100);
    }
    if (ready) {
        if (atapi_load(p)) kprintf("NTOS: ahci: the disc cannot be used (no 2048-byte blocks)\n");
        else p->known = 1;
    }
    return 0;
}

static int identify(struct ahci_port *p)
{
    if (run(p, 0xEC, 0, 0, 0, 512)) return -1;
    const uint16_t *id = (const uint16_t *)p->buf;
    p->lba48 = (id[83] & 0x0400) != 0;
    uint64_t n = id[60] | (uint32_t)id[61] << 16;
    if (p->lba48) n = (uint64_t)id[100] | (uint64_t)id[101] << 16 | (uint64_t)id[102] << 32 | (uint64_t)id[103] << 48;
    if (!n) return -1;
    if ((id[106] & 0xC000) == 0x4000 && (id[106] & 0x1000)) {      /* logical sector size reported: 512 only */
        uint32_t words = id[117] | (uint32_t)id[118] << 16;
        if (words != 256) return -1;
    }
    if (!p->lba48 && n > 0x0FFFFFFF) n = 0x0FFFFFFF;
    p->blk.nsect = n;
    return 0;
}

static int next_cd(void)
{
    int n = 0;
    for (int i = 0; i < blk_count(); i++) {
        struct blkdev *b = blk_get(i);
        if (b && b->name[0] == 'c' && b->name[1] == 'd') n++;
    }
    return n;
}

static void ahci_eject(struct blkdev *b);
static int port_present(struct ahci_hba *h, int i);

static int free_slot(struct ahci_hba *h, int idx)               /* a slot of this very port first: its buffers are still allocated */
{
    for (int s = 0; s < NPORTS; s++) if (ports[s].state == 0 && ports[s].clb && ports[s].h == h && ports[s].idx == idx) return s;
    for (int s = 0; s < NPORTS; s++) if (ports[s].state == 0) return s;
    return -1;
}

/* atapi: 0 = disk, 1 = CD/DVD, -1 = look at the signature once the device is ready (hot plug). hot: show it as a removable medium */
static int setup_port(struct ahci_hba *h, int idx, int slot, int atapi, int hot)
{
    struct ahci_port *p = &ports[slot];
    uint8_t *clb = p->clb, *fis = p->fis, *ct = p->ct, *buf = p->buf;
    paddr_t clb_p = p->clb_p, fis_p = p->fis_p, ct_p = p->ct_p, buf_p = p->buf_p;
    memset(p, 0, sizeof *p);
    p->clb = clb; p->fis = fis; p->ct = ct; p->buf = buf;
    p->clb_p = clb_p; p->fis_p = fis_p; p->ct_p = ct_p; p->buf_p = buf_p;
    p->h = h; p->idx = (uint8_t)idx;
    p->regs = h->abar + PX(idx);
    volatile uint8_t *r = p->regs;
    if (engine_stop(r)) return -1;
    if (!p->clb) p->clb = dma_alloc(1024, 1024, &p->clb_p);
    if (!p->fis) p->fis = dma_alloc(256, 256, &p->fis_p);
    if (!p->ct) p->ct = dma_alloc(256, 128, &p->ct_p);
    if (!p->buf) p->buf = dma_alloc(BOUNCE, 4096, &p->buf_p);
    if (!p->clb || !p->fis || !p->ct || !p->buf) return -1;
    mmio_write32(r, PX_CLB, (uint32_t)p->clb_p); mmio_write32(r, PX_CLBU, 0);        /* dma_alloc stays below 4 GiB */
    mmio_write32(r, PX_FB, (uint32_t)p->fis_p);  mmio_write32(r, PX_FBU, 0);
    mmio_write32(r, PX_SERR, 0xFFFFFFFFu);
    mmio_write32(r, PX_IS, 0xFFFFFFFFu);
    mmio_write32(r, PX_IE, h->irq ? IS_PCS | IS_PRCS : 0);
    engine_start(r);
    if (atapi < 0) {                                                 /* hot plug: the signature is valid once the first FIS came and BSY is clear */
        if (wait_clear(r, PX_TFD, TFD_BSY | TFD_DRQ, 5000)) { engine_stop(r); return -1; }
        uint32_t sig = prd(r, PX_SIG);
        if (sig != 0x00000101 && sig != 0xEB140101) { engine_stop(r); return -1; }
        atapi = sig == 0xEB140101;
    }
    char *nm = p->blk.name;
    if (atapi) {
        int cd = next_cd();
        mmio_write32(r, PX_CMD, prd(r, PX_CMD) | (1u << 24));         /* PxCMD.ATAPI */
        if (cd >= 4 || atapi_identify(p)) { engine_stop(r); return -1; }
        p->atapi = 1;
        p->blk.drv = p;
        p->blk.read = atapi_read;
        p->blk.ro = 1;
        p->blk.removable = 1;
        p->blk.optical = 1;
        p->blk.poll_media = atapi_poll;
        p->blk.eject = atapi_eject;
        nm[0] = 'c'; nm[1] = 'd'; nm[2] = (char)('0' + cd); nm[3] = 0;
    } else {
        if (identify(p)) { engine_stop(r); return -1; }
        p->blk.drv = p;
        p->blk.read = ahci_read;
        p->blk.write = ahci_write;
        p->blk.panic_ok = 1;
        p->blk.flush = ahci_flush;
        if (hot) { p->blk.removable = 1; p->blk.eject = ahci_eject; }  /* a disk that came and goes: listed like a USB stick */
        nm[0] = 's'; nm[1] = 'a'; nm[2] = 't'; nm[3] = 'a';
        if (slot >= 10) { nm[4] = (char)('0' + slot / 10); nm[5] = (char)('0' + slot % 10); nm[6] = 0; }
        else { nm[4] = (char)('0' + slot); nm[5] = 0; }
    }
    if (blk_register(&p->blk)) { engine_stop(r); return -1; }
    p->state = 1;
    return 0;
}

/* ---- hot plug ---- */
static int port_present(struct ahci_hba *h, int i)
{
    if (h == &hbas[0] && (sim_off >> i & 1)) return 0;
    uint32_t ssts = prd(h->abar + PX(i), PX_SSTS);
    return (ssts & 0xF) == 3 && ((ssts >> 8) & 0xF) == 1;            /* device present, phy communication established */
}

static void port_remove(struct ahci_port *p, const char *what)
{
    kprintf("NTOS: ahci: %s %s\n", p->blk.name, what);
    p->gone = 1;                                                     /* I/O fails at once */
    media_removed(&p->blk);                                          /* unmount, tell the shell */
    blk_unregister(&p->blk);
    engine_stop(p->regs);
    p->state = p->blk.pinned ? 2 : 0;                                /* a mounted volume still points at the structure: never reused */
}

static void scan_all(void)
{
    for (int hi = 0; hi < nhba; hi++) {
        struct ahci_hba *h = &hbas[hi];
        for (int i = 0; i < 32; i++) {
            if (!(h->pi & (1u << i))) continue;
            int present = port_present(h, i), live = -1, quiet = -1;
            for (int s = 0; s < NPORTS; s++) {
                if (ports[s].h != h || ports[s].idx != i) continue;
                if (ports[s].state == 1) live = s;
                if (ports[s].state == 3) quiet = s;
            }
            if (quiet >= 0 && !present) { ports[quiet].state = ports[quiet].blk.pinned ? 2 : 0; quiet = -1; }   /* the ejected disk was unplugged */
            if (live >= 0 && !present) port_remove(&ports[live], "unplugged");
            else if (live < 0 && quiet < 0 && present) {
                for (int tries = 0; tries < 4 && port_present(h, i); tries++) {          /* a disk needs a moment to spin up */
                    int slot = free_slot(h, i);
                    if (slot < 0) { kprintf("NTOS: ahci: no free slot for port %d\n", i); break; }
                    if (setup_port(h, i, slot, -1, 1) == 0) {
                        struct ahci_port *p = &ports[slot];
                        kprintf("NTOS: ahci: %s plugged in (port %d)\n", p->blk.name, i);
                        if (!p->atapi || !p->blk.nomedia) media_inserted(&p->blk);
                        break;
                    }
                    sleep_ms(500);
                }
            }
        }
    }
}

static ntos_spinlock scan_lk;
static volatile int scan_want, scan_active;

static void scan_work(void *arg)
{
    (void)arg;
    for (;;) {
        spin_lock(&scan_lk);
        if (!scan_want) { scan_active = 0; spin_unlock(&scan_lk); return; }
        scan_want = 0;
        spin_unlock(&scan_lk);
        scan_all();
    }
}

static void scan_request(void)
{
    int start = 0;
    spin_lock(&scan_lk);
    scan_want = 1;
    if (!scan_active) { scan_active = 1; start = 1; }
    spin_unlock(&scan_lk);
    if (start) work_queue(scan_work, 0);
}

static void ahci_irq(void *ctx)                                      /* interrupt context: acknowledge, defer the work */
{
    struct ahci_hba *h = ctx;
    uint32_t is = mmio_read32(h->abar, HBA_IS);
    int change = 0;
    for (int i = 0; i < 32; i++) {
        if (!(is & (1u << i)) || !(h->pi & (1u << i))) continue;
        volatile uint8_t *r = h->abar + PX(i);
        uint32_t pis = prd(r, PX_IS);
        if (pis & (IS_PCS | IS_PRCS)) {
            mmio_write32(r, PX_SERR, 0xFFFFFFFFu);                   /* DIAG.N/X first: PRCS stays set while they are */
            mmio_write32(r, PX_IS, pis & (IS_PCS | IS_PRCS));
            change = 1;
        }
    }
    mmio_write32(h->abar, HBA_IS, is);
    if (change) scan_request();
}

static void ahci_eject(struct blkdev *b)                             /* "Safely remove" of a SATA disk: flush, stay quiet until it is unplugged */
{
    struct ahci_port *p = b->drv;
    if (p->state != 1) return;
    run(p, p->lba48 ? 0xEA : 0xE7, 0, 0, 0, 0);
    p->gone = 1;
    blk_unregister(b);
    engine_stop(p->regs);
    p->state = 3;
}

void ahci_sim_plug(int port, int plugged)                            /* tests: pretend port `port` of the first HBA lost / got its disk */
{
    if (plugged) sim_off &= ~(1u << port); else sim_off |= 1u << port;
    scan_request();
}

static int ahci_probe(struct ntos_pci_dev *pd)
{
    if (pd->bar_is_io[5] || !pd->bar[5]) return -1;
    pci_enable_bus_master(pd);
    uint32_t cmd = pci_read32(pd, 4);
    pci_write32(pd, 4, cmd | 0x6);                                 /* memory space + bus master */
    volatile uint8_t *abar = mmio_map(pd->bar[5], pd->bar_size[5] ? pd->bar_size[5] : 0x2000);
    if (!abar) return -1;
    mmio_write32(abar, HBA_GHC, mmio_read32(abar, HBA_GHC) | GHC_AE);
    mmio_write32(abar, HBA_GHC, mmio_read32(abar, HBA_GHC) & ~GHC_IE);   /* no interrupts until the ports are set up */
    uint32_t pi = mmio_read32(abar, HBA_PI);
    if (nhba >= NHBA) return -1;
    struct ahci_hba *h = &hbas[nhba];
    memset(h, 0, sizeof *h);
    h->abar = abar;
    h->pi = pi;
    int found = 0;
    for (int i = 0; i < 32; i++) {
        if (!(pi & (1u << i))) continue;
        volatile uint8_t *r = abar + PX(i);
        uint32_t ssts = prd(r, PX_SSTS);
        if ((ssts & 0xF) != 3 || ((ssts >> 8) & 0xF) != 1) continue;   /* no device, or no phy communication */
        uint32_t sig = prd(r, PX_SIG);
        if (sig != 0x00000101 && sig != 0xEB140101) continue;          /* port multiplier, enclosure: not handled */
        int slot = free_slot(h, i);
        if (slot >= 0 && setup_port(h, i, slot, sig == 0xEB140101, 0) == 0) found++;
    }
    nhba++;
    if (irq_register(pd, ahci_irq, h) == 0) {                           /* port-change interrupts: hot plug */
        h->irq = 1;
        for (int i = 0; i < 32; i++) {
            if (!(pi & (1u << i))) continue;
            volatile uint8_t *r = abar + PX(i);
            mmio_write32(r, PX_SERR, 0xFFFFFFFFu);
            mmio_write32(r, PX_IS, IS_PCS | IS_PRCS);
            mmio_write32(r, PX_IE, mmio_read32(r, PX_IE) | IS_PCS | IS_PRCS);
        }
        mmio_write32(abar, HBA_IS, 0xFFFFFFFFu);
        mmio_write32(abar, HBA_GHC, mmio_read32(abar, HBA_GHC) | GHC_IE);
    }
    return found ? 0 : -1;
}

static const struct ntos_pci_id ahci_ids[] = { { NTOS_PCI_ANY, NTOS_PCI_ANY, 0x01, 0x06, 0x01, 1 }, { 0, 0, 0, 0, 0, 0 } };
static const struct ntos_driver ahci_driver = { "ahci", ahci_ids, ahci_probe, 0 };
NTOS_DRIVER(ahci_driver);
