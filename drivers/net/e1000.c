/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Intel e1000 (82540EM, QEMU's default NIC) and e1000e (82574L, QEMU `-device e1000e`): legacy
 * descriptors, one RX and one TX ring, interrupt-driven RX (MSI-X/MSI/INTx via irq_register).
 * Only the QEMU models have been exercised; real e1000e silicon may need PHY/ASPM/ME handling. */
#include <ntos/driver.h>
#include <ntos/netdev.h>
#include <string.h>

#define R_CTRL   0x0000
#define R_STATUS 0x0008
#define R_EERD   0x0014
#define R_ICR    0x00C0
#define R_IMS    0x00D0
#define R_IMC    0x00D8
#define R_RCTL   0x0100
#define R_TCTL   0x0400
#define R_TIPG   0x0410
#define R_IVAR   0x00E4
#define R_RDBAL  0x2800
#define R_RDBAH  0x2804
#define R_RDLEN  0x2808
#define R_RDH    0x2810
#define R_RDT    0x2818
#define R_RXDCTL 0x2828
#define R_TDBAL  0x3800
#define R_TDBAH  0x3804
#define R_TDLEN  0x3808
#define R_TDH    0x3810
#define R_TDT    0x3818
#define R_TXDCTL 0x3828
#define R_MTA    0x5200
#define R_RAL0   0x5400
#define R_RAH0   0x5404
#define R_MDIC   0x0020

#define CTRL_ASDE (1u << 5)
#define CTRL_SLU  (1u << 6)
#define CTRL_RST  (1u << 26)
#define ST_LU     (1u << 1)
#define RCTL_EN   (1u << 1)
#define RCTL_BAM  (1u << 15)
#define RCTL_SECRC (1u << 26)
#define TCTL_EN   (1u << 1)
#define TCTL_PSP  (1u << 3)
#define IC_LSC    (1u << 2)
#define IC_RXDMT0 (1u << 4)
#define IC_RXO    (1u << 6)
#define IC_RXT0   (1u << 7)
#define IC_RXQ0   (1u << 20)         /* MSI-X causes (82574) */
#define IC_TXQ0   (1u << 22)
#define IC_OTHER  (1u << 24)

#define NRX 128
#define NTX 64
#define BUFSZ 2048

struct rxd { uint64_t addr; uint16_t len, csum; uint8_t status, errors; uint16_t special; };
struct txd { uint64_t addr; uint16_t len; uint8_t cso, cmd, status, css; uint16_t special; };

struct e1k {
    volatile uint8_t *mmio;
    struct ntos_pci_dev *pci;
    struct ntos_netdev dev;
    int e1000e;
    struct rxd *rx; uint8_t *rxbuf; paddr_t rx_phys, rxbuf_phys;
    struct txd *tx; uint8_t *txbuf; paddr_t tx_phys, txbuf_phys;
    uint32_t rx_next, tx_tail;
    ntos_spinlock tx_lock;
};

static inline uint32_t rd(struct e1k *e, uint32_t r) { return mmio_read32(e->mmio, r); }
static inline void wr(struct e1k *e, uint32_t r, uint32_t v) { mmio_write32(e->mmio, r, v); }

static int e1k_xmit(struct ntos_netdev *dev, const void *frame, size_t len)
{
    struct e1k *e = dev->priv;
    if (len < 14 || len > NTOS_ETH_FRAME_MAX) return -NTOS_EINVAL;
    spin_lock(&e->tx_lock);
    uint32_t i = e->tx_tail;
    volatile struct txd *d = &e->tx[i];
    if (!(d->status & 1)) { dev->tx_dropped++; spin_unlock(&e->tx_lock); return -NTOS_EAGAIN; }   /* hardware still owns it */
    memcpy(e->txbuf + (size_t)i * BUFSZ, frame, len);
    if (len < 60) { memset(e->txbuf + (size_t)i * BUFSZ + len, 0, 60 - len); len = 60; }
    d->addr = e->txbuf_phys + (uint64_t)i * BUFSZ;
    d->len = (uint16_t)len;
    d->cso = 0; d->css = 0; d->special = 0;
    d->status = 0;
    d->cmd = 0x01 | 0x02 | 0x08;                        /* EOP | IFCS | RS */
    e->tx_tail = (i + 1) % NTX;
    dev->tx_packets++;
    __asm__ volatile("mfence" ::: "memory");
    wr(e, R_TDT, e->tx_tail);
    spin_unlock(&e->tx_lock);
    return 0;
}

static void e1k_rx(struct e1k *e)
{
    for (;;) {
        volatile struct rxd *d = &e->rx[e->rx_next];
        if (!(d->status & 1)) break;                    /* DD */
        if ((d->status & 2) && !d->errors && d->len >= 14) netdev_rx(&e->dev, e->rxbuf + (size_t)e->rx_next * BUFSZ, d->len);
        else e->dev.rx_dropped++;
        d->status = 0;
        wr(e, R_RDT, e->rx_next);                       /* give the slot back */
        e->rx_next = (e->rx_next + 1) % NRX;
    }
}

static void e1k_irq(void *ctx)
{
    struct e1k *e = ctx;
    uint32_t icr = rd(e, R_ICR);                        /* read clears */
    if (icr & (IC_RXT0 | IC_RXDMT0 | IC_RXO | IC_RXQ0)) e1k_rx(e);
    if (icr & (IC_LSC | IC_OTHER)) netdev_link_changed(&e->dev, !!(rd(e, R_STATUS) & ST_LU), 1000);
}

static uint16_t eeprom_read(struct e1k *e, int word)
{
    wr(e, R_EERD, 1u | ((uint32_t)word << 8));
    for (int i = 0; i < 1000; i++) {
        uint32_t v = rd(e, R_EERD);
        if (v & (1u << 4)) return (uint16_t)(v >> 16);
        udelay(10);
    }
    return 0;
}

/* PHY register access through MDIC (PHY address 1). Returns -1 on error/timeout. */
static int phy_rw(struct e1k *e, int reg, int write, uint16_t val)
{
    wr(e, R_MDIC, (write ? (1u << 26) : (2u << 26)) | (1u << 21) | ((uint32_t)reg << 16) | val);
    for (int i = 0; i < 1000; i++) {
        uint32_t v = rd(e, R_MDIC);
        if (v & (1u << 30)) return -1;
        if (v & (1u << 28)) return (int)(v & 0xFFFF);
        udelay(10);
    }
    return -1;
}

static const struct ntos_netdev_ops ops = { e1k_xmit, 0 };

static int e1k_probe(struct ntos_pci_dev *pd)
{
    if (pd->bar_is_io[0] || !pd->bar[0]) return -NTOS_ENOENT;
    struct e1k *e = kzalloc(sizeof *e);
    if (!e) return -NTOS_ENOMEM;
    e->pci = pd;
    e->e1000e = pd->device == 0x10D3;
    pci_enable_bus_master(pd);
    e->mmio = mmio_map(pd->bar[0], pd->bar_size[0] ? pd->bar_size[0] : 0x20000);
    if (!e->mmio) { kfree(e); return -NTOS_ENOMEM; }

    wr(e, R_IMC, 0xFFFFFFFFu);
    wr(e, R_CTRL, rd(e, R_CTRL) | CTRL_RST);
    sleep_ms(10);
    wr(e, R_IMC, 0xFFFFFFFFu);
    (void)rd(e, R_ICR);
    wr(e, R_CTRL, (rd(e, R_CTRL) | CTRL_SLU | CTRL_ASDE) & ~(1u << 31) & ~(1u << 3));
    /* Emulated copper PHYs (VMware's 82545EM) come out of reset with autonegotiation idle: link stays down until
     * BMCR is powered up and autoneg restarted. QEMU reports link up regardless. The LSC interrupt reports the result. */
    int bmcr = phy_rw(e, 0, 0, 0);
    if (bmcr >= 0) phy_rw(e, 0, 1, (uint16_t)((bmcr & ~(1 << 11)) | (1 << 12) | (1 << 9)));   /* ~PDOWN | ANENABLE | ANRESTART */

    uint32_t ral = rd(e, R_RAL0), rah = rd(e, R_RAH0);
    if (!ral && !(rah & 0xFFFF)) {                      /* not preloaded: read the EEPROM */
        uint16_t w0 = eeprom_read(e, 0), w1 = eeprom_read(e, 1), w2 = eeprom_read(e, 2);
        ral = w0 | ((uint32_t)w1 << 16); rah = w2;
    }
    e->dev.mac[0] = (uint8_t)ral; e->dev.mac[1] = (uint8_t)(ral >> 8); e->dev.mac[2] = (uint8_t)(ral >> 16);
    e->dev.mac[3] = (uint8_t)(ral >> 24); e->dev.mac[4] = (uint8_t)rah; e->dev.mac[5] = (uint8_t)(rah >> 8);
    wr(e, R_RAL0, ral);
    wr(e, R_RAH0, (rah & 0xFFFF) | (1u << 31));
    for (int i = 0; i < 128; i++) wr(e, R_MTA + 4 * i, 0);

    e->rx = dma_alloc(NRX * sizeof(struct rxd), 4096, &e->rx_phys);
    e->rxbuf = dma_alloc((size_t)NRX * BUFSZ, 4096, &e->rxbuf_phys);
    e->tx = dma_alloc(NTX * sizeof(struct txd), 4096, &e->tx_phys);
    e->txbuf = dma_alloc((size_t)NTX * BUFSZ, 4096, &e->txbuf_phys);
    if (!e->rx || !e->rxbuf || !e->tx || !e->txbuf) return -NTOS_ENOMEM;
    for (int i = 0; i < NRX; i++) e->rx[i].addr = e->rxbuf_phys + (uint64_t)i * BUFSZ;
    for (int i = 0; i < NTX; i++) e->tx[i].status = 1;  /* DD: free */

    wr(e, R_RDBAL, (uint32_t)e->rx_phys); wr(e, R_RDBAH, (uint32_t)(e->rx_phys >> 32));
    wr(e, R_RDLEN, NRX * sizeof(struct rxd));
    wr(e, R_RDH, 0); wr(e, R_RDT, NRX - 1);
    wr(e, R_TDBAL, (uint32_t)e->tx_phys); wr(e, R_TDBAH, (uint32_t)(e->tx_phys >> 32));
    wr(e, R_TDLEN, NTX * sizeof(struct txd));
    wr(e, R_TDH, 0); wr(e, R_TDT, 0);
    if (e->e1000e) {
        wr(e, R_RXDCTL, 0x03010020u);                   /* queue enable | granularity | thresholds */
        wr(e, R_TXDCTL, 0x03010020u);
        wr(e, R_IVAR, 0x00080808u);                     /* all causes on vector 0 (used when MSI-X is enabled) */
    }
    wr(e, R_TIPG, 0x0060200Au);
    wr(e, R_TCTL, TCTL_EN | TCTL_PSP | (0x10u << 4) | (0x40u << 12));
    wr(e, R_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);     /* 2048-byte buffers, broadcast + our unicast */

    e->dev.mtu = NTOS_ETH_MTU;
    e->dev.ops = &ops;
    e->dev.priv = e;
    e->dev.link_up = !!(rd(e, R_STATUS) & ST_LU);
    e->dev.speed_mbps = 1000;
    int r = irq_register(pd, e1k_irq, e);
    if (r) { kprintf("e1000: no interrupt (%d), driver disabled\n", r); return r; }
    wr(e, R_IMS, IC_LSC | IC_RXDMT0 | IC_RXO | IC_RXT0 | (e->e1000e ? IC_RXQ0 | IC_OTHER : 0));
    pd->driver_data = e;
    return netdev_register(&e->dev);
}

static const struct ntos_pci_id e1k_ids[] = {
    { 0x8086, 0x100E, 0, 0, 0, 0 }, { 0x8086, 0x100F, 0, 0, 0, 0 }, { 0x8086, 0x10D3, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0 },
};
static const struct ntos_driver e1k_driver = { "e1000", e1k_ids, e1k_probe, 0 };
NTOS_DRIVER(e1k_driver);
