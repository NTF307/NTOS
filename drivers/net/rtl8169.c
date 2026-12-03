/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Realtek RTL8169 / RTL8168 / RTL8111 gigabit family: MMIO registers, 64-entry RX and TX descriptor rings,
 * interrupt-driven (MSI when the chip has it, else INTx). QEMU has no RTL8169 model: this driver compiles and
 * follows the common programming sequence but is UNTESTED until it runs on real hardware. */
#include <ntos/driver.h>
#include <ntos/netdev.h>
#include <string.h>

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
    uint32_t rx_next, tx_cur;
    ntos_spinlock lock;
};

static inline uint8_t  rd8(struct r169 *r, uint32_t o) { return *(volatile uint8_t *)(r->mmio + o); }
static inline uint16_t rd16(struct r169 *r, uint32_t o) { return *(volatile uint16_t *)(r->mmio + o); }
static inline uint32_t rd32(struct r169 *r, uint32_t o) { return *(volatile uint32_t *)(r->mmio + o); }
static inline void wr8(struct r169 *r, uint32_t o, uint8_t v) { *(volatile uint8_t *)(r->mmio + o) = v; }
static inline void wr16(struct r169 *r, uint32_t o, uint16_t v) { *(volatile uint16_t *)(r->mmio + o) = v; }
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
    wr8(r, R_TPPOLL, 0x40);                                  /* normal-priority queue poll */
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
    uint16_t isr = rd16(r, R_ISR);
    if (!isr || isr == 0xFFFF) return;
    wr16(r, R_ISR, isr);
    if (isr & (IS_ROK | IS_RER | IS_RDU | IS_FOV)) r169_rx(r);
    if (isr & IS_LNK) netdev_link_changed(&r->dev, !!(rd8(r, R_PHYST) & 0x02), 1000);
}

static const struct ntos_netdev_ops ops = { r169_xmit, 0 };

static int r169_probe(struct ntos_pci_dev *pd)
{
    int bar = -1;
    for (int i = 0; i < 6; i++) if (!pd->bar_is_io[i] && pd->bar[i] && pd->bar_size[i] >= 256) { bar = i; break; }
    if (bar < 0) return -NTOS_ENOENT;
    struct r169 *r = kzalloc(sizeof *r);
    if (!r) return -NTOS_ENOMEM;
    r->pci = pd;
    pci_enable_bus_master(pd);
    r->mmio = mmio_map(pd->bar[bar], pd->bar_size[bar]);
    if (!r->mmio) return -NTOS_ENOMEM;

    wr8(r, R_CR, 0x10);                                      /* reset */
    for (int i = 0; i < 1000 && (rd8(r, R_CR) & 0x10); i++) udelay(100);
    for (int i = 0; i < 6; i++) r->dev.mac[i] = rd8(r, R_IDR0 + i);

    r->rx = dma_alloc(NRX * sizeof(struct desc), 256, &r->rx_phys);
    r->tx = dma_alloc(NTX * sizeof(struct desc), 256, &r->tx_phys);
    r->rxbuf = dma_alloc((size_t)NRX * BUFSZ, 4096, &r->rxbuf_phys);
    r->txbuf = dma_alloc((size_t)NTX * BUFSZ, 4096, &r->txbuf_phys);
    if (!r->rx || !r->tx || !r->rxbuf || !r->txbuf) return -NTOS_ENOMEM;
    for (int i = 0; i < NRX; i++) {
        r->rx[i].addr = r->rxbuf_phys + (uint64_t)i * BUFSZ;
        r->rx[i].opts1 = D_OWN | (i == NRX - 1 ? D_EOR : 0) | BUFSZ;
    }

    wr8(r, R_9346, 0xC0);                                    /* unlock config registers */
    wr16(r, R_CPCR, rd16(r, R_CPCR) | 0x0020);               /* PCI multiple read/write, no offloads */
    wr16(r, R_RMS, 0x1FFF);
    wr8(r, R_MTPS, 0x3B);
    wr32(r, R_RDSAR, (uint32_t)r->rx_phys); wr32(r, R_RDSAR + 4, (uint32_t)(r->rx_phys >> 32));
    wr32(r, R_TNPDS, (uint32_t)r->tx_phys); wr32(r, R_TNPDS + 4, (uint32_t)(r->tx_phys >> 32));
    wr8(r, R_CR, 0x0C);                                      /* RE | TE */
    wr32(r, R_TCR, (7u << 8) | (3u << 24));                  /* max DMA burst, standard IFG */
    wr32(r, R_RCR, 0x0Eu | (7u << 8) | (7u << 13));          /* APM | AM | AB, max burst, no FIFO threshold */
    wr8(r, R_9346, 0x00);

    r->dev.mtu = NTOS_ETH_MTU;
    r->dev.ops = &ops;
    r->dev.priv = r;
    r->dev.link_up = !!(rd8(r, R_PHYST) & 0x02);
    r->dev.speed_mbps = 1000;
    int rc = irq_register(pd, r169_irq, r);
    if (rc) { kprintf("rtl8169: no interrupt (%d), driver disabled\n", rc); return rc; }
    wr16(r, R_ISR, 0xFFFF);
    wr16(r, R_IMR, IS_ROK | IS_RER | IS_TOK | IS_TER | IS_RDU | IS_LNK | IS_FOV | IS_TDU);
    pd->driver_data = r;
    return netdev_register(&r->dev);
}

static const struct ntos_pci_id r169_ids[] = {
    { 0x10EC, 0x8169, 0, 0, 0, 0 }, { 0x10EC, 0x8168, 0, 0, 0, 0 }, { 0x10EC, 0x8161, 0, 0, 0, 0 },
    { 0x10EC, 0x8136, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 },
};
static const struct ntos_driver r169_driver = { "rtl8169", r169_ids, r169_probe, 0 };
NTOS_DRIVER(r169_driver);
