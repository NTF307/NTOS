/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Realtek RTL8169 / RTL8168 / RTL8111 gigabit family: MMIO registers, 64-entry RX and TX descriptor rings,
 * interrupt-driven (MSI when the chip has it, else INTx). QEMU has no RTL8169 model: this driver compiles and
 * follows the common programming sequence but is UNTESTED until it runs on real hardware.
 *
 * RTL8125 (2.5 GbE, ids in rtl_ids.h) uses the same descriptor format and most registers, but has its own interrupt
 * mask/status (32-bit, at 0x38/0x3C), its own transmit doorbell (0x90), PHY access through the OCP window (0xE40C) and a
 * stricter reset (RX DMA gate, FIFO drain). That path is gated on the device id; every step logs a "rtl8125:" line so
 * a boot log from a real machine shows where it stops. Also UNTESTED on silicon (QEMU has no model of either). */
#include <ntos/driver.h>
#include <ntos/netdev.h>
#include <string.h>
#include "rtl_ids.h"
#include "nic_guard.h"

#define R_IDR0   0x00
#define R_TNPDS  0x20
#define R_CR     0x37
#define R_TPPOLL 0x38
#define R_IMR    0x3C
#define R_ISR    0x3E
#define R_TCR    0x40
#define R_RCR    0x44
#define R_9346   0x50
#define R_PHYST  0x6C
#define R_RMS    0xDA
#define R_CPCR   0xE0
#define R_RDSAR  0xE4
#define R_MTPS   0xEC
/* RTL8125 */
#define R8125_IMR    0x38            /* 32-bit interrupt mask */
#define R8125_ISR    0x3C            /* 32-bit interrupt status, write 1 to clear */
#define R8125_TPPOLL 0x90            /* transmit doorbell, bit 0 = normal priority queue */
#define R8125_MISC   0xF0            /* bit 19: gate the RX DMA (RXDV) */
#define R8125_MCU    0xD3            /* bits 0,1: TX / RX FIFO empty */
#define R8125_GPHYOCP 0xE40C         /* PHY register window */
#define MISC_RXDV_GATE (1u << 19)
#define PHYST_LINK 0x02
#define PHYST_2500 0x400
#define PHYST_5000 0x1000            /* RTL8126 */
#define R26_INT_CFG0 0x34            /* RTL8126: bits 1 (timeout bypass), 2 (mitigation bypass), 4 (RDU bypass) are cleared */
#define R26_INT_CFG1 0x7A
#define R26_IM       0xE2            /* 16-bit: 0x0103 = the chip finished its internal reset steps */
#define R26_HWREV_MASK 0x7CF00000u
#define R26_RCR      0x41200D00u     /* RX config base of the 8126; the accept bits are or-ed in */
#define R26_CFG_L1   0x890           /* PCI config: bit 0 = L1 timeout, off */
#define PHYST_1000 0x10
#define PHYST_100  0x08

#define IS_ROK 0x0001
#define IS_RER 0x0002
#define IS_TOK 0x0004
#define IS_TER 0x0008
#define IS_RDU 0x0010
#define IS_LNK 0x0020
#define IS_FOV 0x0040
#define IS_TDU 0x0080

#define D_OWN (1u << 31)
#define D_EOR (1u << 30)
#define D_FS  (1u << 29)
#define D_LS  (1u << 28)

#define NRX 64
#define NTX 64
#define BUFSZ 2048

struct desc { uint32_t opts1, opts2; uint64_t addr; };

struct r169 {
    volatile uint8_t *mmio;
    struct ntos_pci_dev *pci;
    struct ntos_netdev dev;
    volatile struct desc *rx, *tx;
    uint8_t *rxbuf, *txbuf;
    paddr_t rx_phys, tx_phys, rxbuf_phys, txbuf_phys;
    const struct rtl_id *id;
    int g25;                                                 /* RTL8125 path (also the 8126) */
    int g26;                                                 /* RTL8126 */
    uint32_t rx_next, tx_cur;
    size_t mmio_len;
    ntos_spinlock lock;
};

static inline uint8_t  rd8(struct r169 *r, uint32_t o) { return *(volatile uint8_t *)(r->mmio + o); }
static inline uint16_t rd16(struct r169 *r, uint32_t o) { return *(volatile uint16_t *)(r->mmio + o); }
static inline void wr8(struct r169 *r, uint32_t o, uint8_t v) { *(volatile uint8_t *)(r->mmio + o) = v; }
static inline void wr16(struct r169 *r, uint32_t o, uint16_t v) { *(volatile uint16_t *)(r->mmio + o) = v; }
static inline uint32_t rd32(struct r169 *r, uint32_t o) { return *(volatile uint32_t *)(r->mmio + o); }
static inline void wr32(struct r169 *r, uint32_t o, uint32_t v) { *(volatile uint32_t *)(r->mmio + o) = v; }

static int r169_xmit(struct ntos_netdev *dev, const void *frame, size_t len)
{
    struct r169 *r = dev->priv;
    if (len < 14 || len > NTOS_ETH_FRAME_MAX) return -NTOS_EINVAL;
    spin_lock(&r->lock);
    uint32_t i = r->tx_cur;
    volatile struct desc *d = &r->tx[i];
    if (d->opts1 & D_OWN) { dev->tx_dropped++; spin_unlock(&r->lock); return -NTOS_EAGAIN; }
    size_t n = len < 60 ? 60 : len;
    memcpy(r->txbuf + (size_t)i * BUFSZ, frame, len);
    if (n > len) memset(r->txbuf + (size_t)i * BUFSZ + len, 0, n - len);
    d->addr = r->txbuf_phys + (uint64_t)i * BUFSZ;
    d->opts2 = 0;
    __asm__ volatile("mfence" ::: "memory");
    d->opts1 = D_OWN | D_FS | D_LS | (i == NTX - 1 ? D_EOR : 0) | (uint32_t)n;
    __asm__ volatile("mfence" ::: "memory");
    r->tx_cur = (i + 1) % NTX;
    dev->tx_packets++;
    if (r->g25) wr8(r, R8125_TPPOLL, 0x01);
    else wr8(r, R_TPPOLL, 0x40);                             /* normal-priority queue poll */
    spin_unlock(&r->lock);
    return 0;
}

static void r169_rx(struct r169 *r)
{
    for (;;) {
        volatile struct desc *d = &r->rx[r->rx_next];
        uint32_t o = d->opts1;
        if (o & D_OWN) break;
        uint32_t len = o & 0x3FFF;
        if ((o & (D_FS | D_LS)) == (D_FS | D_LS) && !(o & (1u << 21)) && len > 18 && len <= BUFSZ)
            netdev_rx(&r->dev, r->rxbuf + (size_t)r->rx_next * BUFSZ, len - 4);   /* minus CRC */
        else r->dev.rx_dropped++;
        d->opts2 = 0;
        __asm__ volatile("mfence" ::: "memory");
        d->opts1 = D_OWN | (r->rx_next == NRX - 1 ? D_EOR : 0) | BUFSZ;
        r->rx_next = (r->rx_next + 1) % NRX;
    }
}

static void r169_irq(void *ctx)
{
    struct r169 *r = ctx;
    uint32_t isr = r->g25 ? rd32(r, R8125_ISR) : rd16(r, R_ISR);
    if (!isr || isr == 0xFFFF || isr == 0xFFFFFFFFu) return;
    if (r->g25) wr32(r, R8125_ISR, isr); else wr16(r, R_ISR, (uint16_t)isr);
    if (isr & (IS_ROK | IS_RER | IS_RDU | IS_FOV)) r169_rx(r);
    if (isr & IS_LNK) {
        uint8_t st = rd8(r, R_PHYST);
        uint32_t full = r->g25 ? rd32(r, R_PHYST) : st;
        netdev_link_changed(&r->dev, !!(st & PHYST_LINK), (r->g26 && (full & PHYST_5000)) ? 5000 : (full & PHYST_2500) ? 2500 : (st & PHYST_1000) ? 1000 : (st & PHYST_100) ? 100 : 10);
    }
}

/* ---- RTL8125 helpers: PHY through the OCP window, and the reset sequence ---- */
#define RL(...) kprintf("rtl8125: " __VA_ARGS__)         /* the 8126 logs through this too ("rtl8126:" lines come from g26_*) */
#define R6L(...) kprintf("rtl8126: " __VA_ARGS__)

static int g25_phy_read(struct r169 *r, int reg)                 /* standard MII register 'reg' (page 0) */
{
    wr32(r, R8125_GPHYOCP, (uint32_t)(0xA400 + reg * 2) << 15);
    for (int i = 0; i < 100; i++) { uint32_t v = rd32(r, R8125_GPHYOCP); if (v & 0x80000000u) return (int)(v & 0xFFFF); udelay(10); }
    return -1;
}
static int g25_phy_write(struct r169 *r, int reg, uint16_t val)
{
    wr32(r, R8125_GPHYOCP, 0x80000000u | ((uint32_t)(0xA400 + reg * 2) << 15) | val);
    for (int i = 0; i < 100; i++) { if (!(rd32(r, R8125_GPHYOCP) & 0x80000000u)) return 0; udelay(10); }
    return -1;
}

static void g25_reset(struct r169 *r)
{
    RL("%04x %s, TCR %08x (chip id %03x), status %02x\n", r->pci->device, r->id->name, (unsigned)rd32(r, R_TCR), (unsigned)((rd32(r, R_TCR) >> 20) & 0xFFF), rd8(r, R_PHYST));
    wr32(r, R8125_MISC, rd32(r, R8125_MISC) | MISC_RXDV_GATE);        /* stop the receive DMA first */
    udelay(2000);
    wr8(r, R_CR, rd8(r, R_CR) & ~0x0C);                              /* TE/RE off */
    int i = 0;
    for (; i < 100 && (rd8(r, R8125_MCU) & 0x03) != 0x03; i++) udelay(500);
    RL("FIFOs %s (MCU %02x, %d us)\n", (rd8(r, R8125_MCU) & 0x03) == 0x03 ? "empty" : "NOT empty", rd8(r, R8125_MCU), i * 500);
    wr8(r, R_CR, 0x10);
    for (i = 0; i < 1000 && (rd8(r, R_CR) & 0x10); i++) udelay(100);
    RL("reset %s\n", (rd8(r, R_CR) & 0x10) ? "did not complete" : "complete");
    wr32(r, R8125_MISC, rd32(r, R8125_MISC) & ~MISC_RXDV_GATE);
}

/* RTL8126 on top of the RTL8125 path (register meanings from OpenBSD's rge(4), ISC): after the FIFO drain the chip needs IM & 0x0103 == 0x0103 before the soft
 * reset, the interrupt mitigation / RDU bypass bits in INT_CFG0 are cleared, INT_CFG1 is zeroed, the PCIe L1 timeout is off, and speed 5000 has its own PHYSTAT bit.
 * The vendor microcode (MAC MCU RAM and PHY RAM patches) is NOT loaded: firmware only ever ships on an add-on disk, so link speed may stay below 5 GbE. */
static void g26_prepare(struct r169 *r)
{
    uint32_t rev = rd32(r, R_TCR) & R26_HWREV_MASK;
    R6L("hardware revision %08x (%s)\n", (unsigned)rev, rev == 0x64900000u ? "R26_1" : rev == 0x64A00000u ? "R26_2" : "unknown: running the common path");
    int i = 0;
    for (; i < 3000 && (rd16(r, R26_IM) & 0x0103) != 0x0103; i++) udelay(50);
    R6L("internal reset steps %s (IM %04x, %d us)\n", (rd16(r, R26_IM) & 0x0103) == 0x0103 ? "done" : "NOT done", rd16(r, R26_IM), i * 50);
}

static void g26_config(struct r169 *r)
{
    wr8(r, R26_INT_CFG0, (uint8_t)(rd8(r, R26_INT_CFG0) & ~0x16));
    wr16(r, R26_INT_CFG1, 0);
    pci_write32(r->pci, R26_CFG_L1, pci_read32(r->pci, R26_CFG_L1) & ~1u);
    R6L("interrupt config %02x/%04x, L1 timeout off, no microcode loaded (5 GbE needs it on some revisions)\n", rd8(r, R26_INT_CFG0), rd16(r, R26_INT_CFG1));
}

static void g25_phy_up(struct r169 *r)
{
    int bmcr = g25_phy_read(r, 0), id1 = g25_phy_read(r, 2), id2 = g25_phy_read(r, 3);
    RL("PHY BMCR %04x id %04x:%04x\n", bmcr < 0 ? 0xFFFF : bmcr, id1 < 0 ? 0xFFFF : id1, id2 < 0 ? 0xFFFF : id2);
    if (bmcr < 0) { RL("PHY not readable through the OCP window, leaving it as the firmware set it\n"); return; }
    g25_phy_write(r, 0, (uint16_t)((bmcr & ~(1 << 11)) | (1 << 12) | (1 << 9)));        /* power up, autoneg on, restart */
    RL("PHY powered up, autonegotiation restarted\n");
}

static const struct ntos_netdev_ops ops = { r169_xmit, 0 };

/* stop the device (no DMA into memory that is about to be freed) and give back everything the probe took */
static void r169_release(struct r169 *r, int started)
{
    if (started && r->mmio) {
        wr8(r, R_CR, 0);
        if (r->g25) wr32(r, R8125_IMR, 0); else wr16(r, R_IMR, 0);
    }
    nic_dma_free((void *)r->rx, NRX * sizeof(struct desc));
    nic_dma_free((void *)r->tx, NTX * sizeof(struct desc));
    nic_dma_free(r->rxbuf, (size_t)NRX * BUFSZ);
    nic_dma_free(r->txbuf, (size_t)NTX * BUFSZ);
    nic_unmap(r->mmio, r->mmio_len);
    kfree(r);
}

static int r169_probe(struct ntos_pci_dev *pd)
{
    int bar = -1;
    for (int i = 0; i < 6; i++) if (!pd->bar_is_io[i] && pd->bar[i] && pd->bar_size[i] >= 256) { bar = i; break; }
    if (bar < 0) return -NTOS_ENOENT;
    int g = nic_guard(pd, bar, 0, 256, "rtl8169");
    if (g) return g;
    struct r169 *r = kzalloc(sizeof *r);
    if (!r) return -NTOS_ENOMEM;
    r->pci = pd;
    r->id = rtl_lookup(pd->device);
    r->g25 = r->id && r->id->gen >= RTL_GEN_2G5;
    r->g26 = r->id && r->id->gen == RTL_GEN_5G;
    pci_enable_bus_master(pd);
    r->mmio = mmio_map(pd->bar[bar], pd->bar_size[bar]);
    if (!r->mmio) { kfree(r); return -NTOS_ENOMEM; }
    r->mmio_len = pd->bar_size[bar];

    if (r->g25) {
        g25_reset(r);
        if (r->g26) g26_prepare(r);
    } else {
        wr8(r, R_CR, 0x10);                                  /* reset */
        for (int i = 0; i < 1000 && (rd8(r, R_CR) & 0x10); i++) udelay(100);
    }
    for (int i = 0; i < 6; i++) r->dev.mac[i] = rd8(r, R_IDR0 + i);
    if (r->g25) RL("MAC %02x:%02x:%02x:%02x:%02x:%02x\n", r->dev.mac[0], r->dev.mac[1], r->dev.mac[2], r->dev.mac[3], r->dev.mac[4], r->dev.mac[5]);

    r->rx = dma_alloc(NRX * sizeof(struct desc), 256, &r->rx_phys);
    r->tx = dma_alloc(NTX * sizeof(struct desc), 256, &r->tx_phys);
    r->rxbuf = dma_alloc((size_t)NRX * BUFSZ, 4096, &r->rxbuf_phys);
    r->txbuf = dma_alloc((size_t)NTX * BUFSZ, 4096, &r->txbuf_phys);
    if (!r->rx || !r->tx || !r->rxbuf || !r->txbuf) { r169_release(r, 0); return -NTOS_ENOMEM; }
    if (r->g25) RL("descriptor rings allocated (rx %d, tx %d)\n", NRX, NTX);
    for (int i = 0; i < NRX; i++) {
        r->rx[i].addr = r->rxbuf_phys + (uint64_t)i * BUFSZ;
        r->rx[i].opts1 = D_OWN | (i == NRX - 1 ? D_EOR : 0) | BUFSZ;
    }

    wr8(r, R_9346, 0xC0);                                    /* unlock config registers */
    wr16(r, R_CPCR, rd16(r, R_CPCR) | 0x0020);               /* PCI multiple read/write, no offloads */
    wr16(r, R_RMS, 0x1FFF);
    wr8(r, R_MTPS, r->g25 ? 0x3F : 0x3B);
    wr32(r, R_RDSAR, (uint32_t)r->rx_phys); wr32(r, R_RDSAR + 4, (uint32_t)(r->rx_phys >> 32));
    wr32(r, R_TNPDS, (uint32_t)r->tx_phys); wr32(r, R_TNPDS + 4, (uint32_t)(r->tx_phys >> 32));
    wr8(r, R_CR, 0x0C);                                      /* RE | TE */
    wr32(r, R_TCR, (7u << 8) | (3u << 24));                  /* max DMA burst, standard IFG */
    wr32(r, R_RCR, r->g26 ? R26_RCR | 0x0Eu : 0x0Eu | (7u << 8) | (r->g25 ? (8u << 27) : (7u << 13)));      /* APM | AM | AB, max burst; 8125: its own fetch setting */
    wr8(r, R_9346, 0x00);
    if (r->g25) { RL("rings, TX/RX enabled, RCR %08x\n", (unsigned)rd32(r, R_RCR)); if (r->g26) g26_config(r); g25_phy_up(r); }

    r->dev.mtu = NTOS_ETH_MTU;
    r->dev.ops = &ops;
    r->dev.priv = r;
    r->dev.link_up = !!(rd8(r, R_PHYST) & PHYST_LINK);
    r->dev.speed_mbps = r->g26 ? 5000 : r->g25 ? 2500 : 1000;
    int rc = irq_register(pd, r169_irq, r);
    if (rc) { kprintf("%s: no interrupt (%d), driver disabled\n", r->g25 ? "rtl8125" : "rtl8169", rc); r169_release(r, 1); return rc; }
    if (r->g25) {
        wr32(r, R8125_ISR, 0xFFFFFFFFu);
        wr32(r, R8125_IMR, IS_ROK | IS_RER | IS_TOK | IS_TER | IS_RDU | IS_LNK | IS_FOV | IS_TDU);
        RL("interrupts on, link %s\n", r->dev.link_up ? "up" : "down");
    } else {
        wr16(r, R_ISR, 0xFFFF);
        wr16(r, R_IMR, IS_ROK | IS_RER | IS_TOK | IS_TER | IS_RDU | IS_LNK | IS_FOV | IS_TDU);
    }
    pd->driver_data = r;
    rc = netdev_register(&r->dev);
    if (rc) { irq_unregister(pd); pd->driver_data = 0; r169_release(r, 1); }
    return rc;
}

static const struct ntos_pci_id r169_ids[] = {
#define X(id, g, n) { 0x10EC, id, 0, 0, 0, 0 },
    RTL_IDS(X)
#undef X
    { 0, 0, 0, 0, 0, 0 },
};
static const struct ntos_driver r169_driver = { "rtl8169", r169_ids, r169_probe, 0 };
NTOS_DRIVER(r169_driver);
