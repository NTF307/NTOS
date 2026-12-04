/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* SD Host Controller (SDHCI, PCI class 08.05) with an SD / SDHC / SDXC card in the slot at boot: polled PIO through the
 * buffer data port (no DMA, no interrupts), 1-bit bus, multi-block reads/writes with auto-CMD12. 512-byte sectors.
 * Registers "mmcN" (a card inserted later is not noticed; eMMC and UHS speed modes are not handled). */
#include <ntos/driver.h>
#include <string.h>
#include "../../kernel/blk.h"

#define R_BLKSZ   0x04
#define R_BLKCNT  0x06
#define R_ARG     0x08
#define R_MODE    0x0C
#define R_CMD     0x0E
#define R_RESP    0x10
#define R_DATA    0x20
#define R_PRES    0x24
#define R_HOST    0x28
#define R_POWER   0x29
#define R_CLOCK   0x2C
#define R_TOUT    0x2E
#define R_RESET   0x2F
#define R_ISTAT   0x30
#define R_ESTAT   0x32
#define R_IENS    0x34
#define R_EENS    0x36
#define R_CAPS    0x40
#define R_VER     0xFE

#define PRES_CMDINH (1u << 0)
#define PRES_DATINH (1u << 1)
#define PRES_CARD   (1u << 16)
#define IS_CMD  (1u << 0)
#define IS_XFER (1u << 1)
#define IS_BWR  (1u << 4)
#define IS_BRD  (1u << 5)
#define IS_ERR  (1u << 15)

#define RSP_NONE 0
#define RSP_136  1
#define RSP_48   2
#define RSP_48B  3
#define RSP_R3   0x12                  /* 48-bit response without CRC / index check (ACMD41) */
#define CMD_CRC  (1u << 3)
#define CMD_IDX  (1u << 4)
#define CMD_DATA (1u << 5)

struct sd {
    struct blkdev blk;
    volatile uint8_t *r;
    uint32_t base_khz;
    uint8_t ver, hc;                    /* host version, card is block-addressed (SDHC/SDXC) */
    uint16_t rca;
    uint32_t resp[4];
};

static struct sd cards[2];
static int ncards;

static inline uint8_t  r8(struct sd *s, uint32_t o) { return *(volatile uint8_t *)(s->r + o); }
static inline uint16_t r16(struct sd *s, uint32_t o) { return *(volatile uint16_t *)(s->r + o); }
static inline uint32_t r32(struct sd *s, uint32_t o) { return *(volatile uint32_t *)(s->r + o); }
static inline void w8(struct sd *s, uint32_t o, uint8_t v) { *(volatile uint8_t *)(s->r + o) = v; }
static inline void w16(struct sd *s, uint32_t o, uint16_t v) { *(volatile uint16_t *)(s->r + o) = v; }
static inline void w32(struct sd *s, uint32_t o, uint32_t v) { *(volatile uint32_t *)(s->r + o) = v; }

static int reset(struct sd *s, uint8_t mask)
{
    w8(s, R_RESET, mask);
    uint64_t t0 = time_ms();
    while (r8(s, R_RESET) & mask) if (time_ms() - t0 > 100) return -1;
    return 0;
}

static void set_clock(struct sd *s, uint32_t khz)
{
    w16(s, R_CLOCK, 0);
    uint16_t div;
    if (s->ver >= 2) {                                   /* v3: 10-bit divided clock mode, SDCLK = base / (2N) */
        uint32_t n = (s->base_khz + 2 * khz - 1) / (2 * khz);
        if (n > 0x3FF) n = 0x3FF;
        div = (uint16_t)(((n & 0xFF) << 8) | ((n >> 8) & 3) << 6);
    } else {                                             /* v1/v2: power-of-two divisor in 8 bits */
        uint32_t d = 1;
        while (d < 256 && s->base_khz / (2 * d) > khz) d <<= 1;
        if (s->base_khz / (2 * (d > 1 ? d : 1)) > khz) d = 256;
        div = (uint16_t)(((d >> 1) & 0xFF) << 8);
    }
    w16(s, R_CLOCK, div | 1);                            /* internal clock enable */
    uint64_t t0 = time_ms();
    while (!(r16(s, R_CLOCK) & 2)) if (time_ms() - t0 > 150) return;
    w16(s, R_CLOCK, div | 1 | 4);                        /* SD clock enable */
}

/* one command without data (data = 0) or the command part of a data transfer. 0 = ok, -1 timeout/error */
static int cmd(struct sd *s, uint8_t idx, uint32_t arg, uint8_t rsp, int data, uint16_t mode)
{
    uint32_t inhibit = PRES_CMDINH | ((rsp & 3) == RSP_48B || data ? PRES_DATINH : 0);
    uint64_t t0 = time_ms();
    while (r32(s, R_PRES) & inhibit) if (time_ms() - t0 > 1000) return -1;
    w16(s, R_ISTAT, 0xFFFF);
    w16(s, R_ESTAT, 0xFFFF);
    w32(s, R_ARG, arg);
    w16(s, R_MODE, mode);
    uint16_t flags = rsp & 3;
    if (rsp == RSP_R3) {}
    else if (rsp == RSP_136) flags |= CMD_CRC;
    else if (rsp == RSP_48 || rsp == RSP_48B) flags |= CMD_CRC | CMD_IDX;
    if (data) flags |= CMD_DATA;
    w16(s, R_CMD, (uint16_t)(idx << 8) | flags);
    t0 = time_ms();
    for (;;) {
        uint16_t st = r16(s, R_ISTAT);
        if (st & IS_ERR) { w16(s, R_ESTAT, 0xFFFF); w16(s, R_ISTAT, 0xFFFF); reset(s, 2 | 4); return -1; }
        if (st & IS_CMD) break;
        if (time_ms() - t0 > 1000) { reset(s, 2 | 4); return -1; }
    }
    w16(s, R_ISTAT, IS_CMD);
    for (int i = 0; i < 4; i++) s->resp[i] = r32(s, R_RESP + 4 * i);
    if ((rsp & 3) == RSP_48B) {                          /* busy: wait for the transfer-complete bit */
        t0 = time_ms();
        while (!(r16(s, R_ISTAT) & IS_XFER)) if (time_ms() - t0 > 2000) return -1;
        w16(s, R_ISTAT, IS_XFER);
    }
    return 0;
}

static int acmd(struct sd *s, uint8_t idx, uint32_t arg, uint8_t rsp)
{
    if (cmd(s, 55, (uint32_t)s->rca << 16, RSP_48, 0, 0)) return -1;
    return cmd(s, idx, arg, rsp, 0, 0);
}

/* n blocks (n <= 128), read or write, polled PIO */
static int xfer(struct sd *s, uint64_t lba, uint32_t n, int write, void *buf)
{
    uint32_t *p = buf;
    w16(s, R_BLKSZ, 512);
    w16(s, R_BLKCNT, (uint16_t)n);
    w8(s, R_TOUT, 0x0E);
    uint16_t mode = (uint16_t)(0x02 | 0x04 | (n > 1 ? 0x20 : 0) | (write ? 0 : 0x10));   /* block count, auto CMD12, multi, read */
    uint8_t idx = write ? (n > 1 ? 25 : 24) : (n > 1 ? 18 : 17);
    if (n == 1) mode &= (uint16_t)~0x04;
    if (cmd(s, idx, s->hc ? (uint32_t)lba : (uint32_t)(lba * 512), RSP_48, 1, mode)) return -1;
    uint16_t want = write ? IS_BWR : IS_BRD;
    for (uint32_t b = 0; b < n; b++) {
        uint64_t t0 = time_ms();
        for (;;) {
            uint16_t st = r16(s, R_ISTAT);
            if (st & IS_ERR) { w16(s, R_ESTAT, 0xFFFF); w16(s, R_ISTAT, 0xFFFF); reset(s, 2 | 4); return -1; }
            if (st & want) break;
            if (time_ms() - t0 > 1000) { reset(s, 2 | 4); return -1; }
        }
        w16(s, R_ISTAT, want);
        if (write) for (int i = 0; i < 128; i++) w32(s, R_DATA, p[i]);
        else for (int i = 0; i < 128; i++) p[i] = r32(s, R_DATA);
        p += 128;
    }
    uint64_t t0 = time_ms();
    for (;;) {
        uint16_t st = r16(s, R_ISTAT);
        if (st & IS_ERR) { w16(s, R_ESTAT, 0xFFFF); w16(s, R_ISTAT, 0xFFFF); reset(s, 2 | 4); return -1; }
        if (st & IS_XFER) break;
        if (time_ms() - t0 > 2000) { reset(s, 2 | 4); return -1; }
    }
    w16(s, R_ISTAT, IS_XFER);
    if (write) {                                          /* programming: wait until the card leaves the busy state */
        t0 = time_ms();
        while (r32(s, R_PRES) & PRES_DATINH) if (time_ms() - t0 > 3000) return -1;
    }
    return 0;
}

static int sd_rw(struct blkdev *b, uint64_t lba, uint32_t n, void *buf, int write)
{
    struct sd *s = b->drv;
    uint8_t *o = buf;
    uint32_t tmp[128];
    while (n) {
        uint32_t c = n > 64 ? 64 : n;
        if (((uintptr_t)o & 3) == 0) {
            if (xfer(s, lba, c, write, o)) return -1;
        } else {                                          /* unaligned caller buffer: one block at a time through tmp */
            c = 1;
            if (write) memcpy(tmp, o, 512);
            if (xfer(s, lba, 1, write, tmp)) return -1;
            if (!write) memcpy(o, tmp, 512);
        }
        o += (size_t)c * 512; lba += c; n -= c;
    }
    return 0;
}

static int sd_read(struct blkdev *b, uint64_t lba, uint32_t n, void *buf) { return sd_rw(b, lba, n, buf, 0); }
static int sd_write(struct blkdev *b, uint64_t lba, uint32_t n, const void *buf) { return sd_rw(b, lba, n, (void *)buf, 1); }

static int card_init(struct sd *s, uint64_t *sectors)
{
    if (cmd(s, 0, 0, RSP_NONE, 0, 0)) return -1;
    sleep_ms(2);
    int v2 = cmd(s, 8, 0x1AA, RSP_48, 0, 0) == 0 && (s->resp[0] & 0xFFF) == 0x1AA;
    if (!v2) { cmd(s, 0, 0, RSP_NONE, 0, 0); sleep_ms(2); }       /* a v1 card does not answer CMD8 */
    uint64_t t0 = time_ms();
    for (;;) {
        acmd(s, 41, 0x00FF8000u | (v2 ? 1u << 30 : 0), RSP_R3);
        if (s->resp[0] & 0x80000000u) break;
        if (time_ms() - t0 > 1500) return -1;
        sleep_ms(10);
    }
    s->hc = !!(s->resp[0] & (1u << 30));
    if (cmd(s, 2, 0, RSP_136, 0, 0)) return -1;
    if (cmd(s, 3, 0, RSP_48, 0, 0)) return -1;
    s->rca = (uint16_t)(s->resp[0] >> 16);
    if (cmd(s, 9, (uint32_t)s->rca << 16, RSP_136, 0, 0)) return -1;           /* CSD */
    uint32_t c0 = s->resp[0], c1 = s->resp[1], c2 = s->resp[2], c3 = s->resp[3];
    (void)c0;
    if (((c3 >> 22) & 3) == 1) {                                               /* CSD v2: C_SIZE bits 69:48 */
        *sectors = ((uint64_t)((c1 >> 8) & 0x3FFFFF) + 1) * 1024;
    } else {                                                                   /* CSD v1 */
        uint32_t read_bl = (c2 >> 8) & 0xF, csize = ((c2 & 3) << 10) | (c1 >> 22), mult = (c1 >> 7) & 7;
        *sectors = ((uint64_t)(csize + 1) << (mult + 2)) << read_bl >> 9;
    }
    if (cmd(s, 7, (uint32_t)s->rca << 16, RSP_48B, 0, 0)) return -1;           /* select */
    if (cmd(s, 16, 512, RSP_48, 0, 0)) return -1;
    return *sectors ? 0 : -1;
}

static int sd_probe(struct ntos_pci_dev *pd)
{
    if (ncards >= 2 || pd->bar_is_io[0] || !pd->bar[0]) return -1;
    struct sd *s = &cards[ncards];
    memset(s, 0, sizeof *s);
    pci_enable_bus_master(pd);
    pci_write32(pd, 4, pci_read32(pd, 4) | 0x6);
    s->r = mmio_map(pd->bar[0], pd->bar_size[0] >= 0x100 ? pd->bar_size[0] : 0x100);
    if (!s->r) return -1;
    s->ver = (uint8_t)r16(s, R_VER);
    if (reset(s, 1)) return -1;
    uint32_t caps = r32(s, R_CAPS);
    s->base_khz = ((s->ver >= 2 ? (caps >> 8) & 0xFF : (caps >> 8) & 0x3F)) * 1000;
    if (!s->base_khz) s->base_khz = 50000;
    if (!(r32(s, R_PRES) & PRES_CARD)) return -1;                              /* no card: hot insertion is not supported */
    w8(s, R_POWER, 0);
    uint8_t volt = (caps & (1u << 24)) ? 7 : (caps & (1u << 25)) ? 6 : 5;      /* 3.3 V, 3.0 V, 1.8 V */
    w8(s, R_POWER, (uint8_t)(volt << 1));
    w8(s, R_POWER, (uint8_t)(volt << 1 | 1));
    w16(s, R_IENS, 0x01FF & ~0x100);                                           /* status bits on (polled), no card interrupt */
    w16(s, R_EENS, 0xFFFF);
    w16(s, R_ISTAT, 0xFFFF);
    w8(s, R_HOST, 0);                                                          /* 1-bit bus, no high speed, no DMA */
    set_clock(s, 400);
    sleep_ms(5);
    uint64_t sectors = 0;
    if (card_init(s, &sectors)) { kprintf("NTOS: sdhci: card did not initialise\n"); return -1; }
    set_clock(s, 25000);
    s->blk.drv = s;
    s->blk.nsect = sectors;
    s->blk.removable = 1;
    s->blk.read = sd_read; s->blk.write = sd_write;
    s->blk.panic_ok = 1;
    s->blk.name[0] = 'm'; s->blk.name[1] = 'm'; s->blk.name[2] = 'c'; s->blk.name[3] = (char)('0' + ncards); s->blk.name[4] = 0;
    if (blk_register(&s->blk)) return -1;
    ncards++;
    return 0;
}

static const struct ntos_pci_id sd_ids[] = { { NTOS_PCI_ANY, NTOS_PCI_ANY, 0x08, 0x05, 0x00, 1 }, { NTOS_PCI_ANY, NTOS_PCI_ANY, 0x08, 0x05, 0x01, 1 }, { 0, 0, 0, 0, 0, 0 } };
static const struct ntos_driver sd_driver = { "sdhci", sd_ids, sd_probe, 0 };
NTOS_DRIVER(sd_driver);
