/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Realtek RTL8139 (QEMU `-device rtl8139`): I/O-port register access, one 8 KiB+16 receive ring with
 * WRAP, four transmit slots. Legacy INTx. */
#include <ntos/driver.h>
#include <ntos/netdev.h>
#include <string.h>
#include "nic_guard.h"

#define R_IDR0   0x00
#define R_TSD0   0x10
#define R_TSAD0  0x20
#define R_RBSTART 0x30
#define R_CR     0x37
#define R_CAPR   0x38
#define R_IMR    0x3C
#define R_ISR    0x3E
#define R_TCR    0x40
#define R_RCR    0x44
#define R_CFG1   0x52
#define R_MSR    0x58

#define CR_BUFE  0x01
#define CR_TE    0x04
#define CR_RE    0x08
#define CR_RST   0x10
#define IS_ROK   0x0001
#define IS_RER   0x0002
#define IS_TOK   0x0004
#define IS_TER   0x0008
#define IS_RXOVW 0x0010
#define IS_LINK  0x0020
#define IS_FOVW  0x0040
#define TSD_OWN  (1u << 13)
#define TSD_TOK  (1u << 15)

#define RXLEN    8192
#define RXBUF    (RXLEN + 16 + 1536 + 4)
#define TXSZ     2048

struct rtl {
    uint16_t io;
    struct ntos_pci_dev *pci;
    struct ntos_netdev dev;
    uint8_t *rx; paddr_t rx_phys;
    uint8_t *tx; paddr_t tx_phys;
    uint32_t rx_off, tx_cur;
    uint8_t busy[4];
    ntos_spinlock lock;
};

static void rtl_reclaim(struct rtl *r)
{
    for (int i = 0; i < 4; i++)
        if (r->busy[i] && (inl(r->io + R_TSD0 + 4 * i) & (TSD_OWN | TSD_TOK))) r->busy[i] = 0;
}

static int rtl_xmit(struct ntos_netdev *dev, const void *frame, size_t len)
{
    struct rtl *r = dev->priv;
    if (len < 14 || len > NTOS_ETH_FRAME_MAX) return -NTOS_EINVAL;
    spin_lock(&r->lock);
    rtl_reclaim(r);
    uint32_t i = r->tx_cur;
    if (r->busy[i]) { dev->tx_dropped++; spin_unlock(&r->lock); return -NTOS_EAGAIN; }
    memcpy(r->tx + (size_t)i * TXSZ, frame, len);
    size_t n = len < 60 ? 60 : len;
    if (n > len) memset(r->tx + (size_t)i * TXSZ + len, 0, n - len);
    outl(r->io + R_TSAD0 + 4 * i, (uint32_t)(r->tx_phys + (uint64_t)i * TXSZ));
    outl(r->io + R_TSD0 + 4 * i, (uint32_t)n);              /* size, OWN clear: the chip starts sending */
    r->busy[i] = 1;
    r->tx_cur = (i + 1) & 3;
    dev->tx_packets++;
    spin_unlock(&r->lock);
    return 0;
}

static void rtl_rx(struct rtl *r)
{
    while (!(inb(r->io + R_CR) & CR_BUFE)) {
        uint8_t *h = r->rx + r->rx_off;
        uint16_t status = (uint16_t)(h[0] | (h[1] << 8)), len = (uint16_t)(h[2] | (h[3] << 8));
        if (!(status & 1) || len < 18 || len > 1536 + 4) {   /* bad header: drop everything, restart the ring */
            r->dev.rx_dropped++;
            outb(r->io + R_CR, CR_TE);
            r->rx_off = 0;
            outw(r->io + R_CAPR, 0xFFF0);
            outb(r->io + R_CR, CR_TE | CR_RE);
            return;
        }
        netdev_rx(&r->dev, h + 4, (size_t)len - 4);          /* len includes the CRC; WRAP keeps the frame contiguous */
        r->rx_off = (r->rx_off + len + 4 + 3) & ~3u;
        if (r->rx_off >= RXLEN) r->rx_off -= RXLEN;
        outw(r->io + R_CAPR, (uint16_t)(r->rx_off - 16));
    }
}

static void rtl_irq(void *ctx)
{
    struct rtl *r = ctx;
    uint16_t isr = inw(r->io + R_ISR);
    if (!isr) return;
    outw(r->io + R_ISR, isr);                                /* write 1 to clear */
    if (isr & (IS_ROK | IS_RER | IS_RXOVW | IS_FOVW)) rtl_rx(r);
    if (isr & IS_LINK) netdev_link_changed(&r->dev, !(inb(r->io + R_MSR) & 0x04), 100);
}

static const struct ntos_netdev_ops ops = { rtl_xmit, 0 };

/* stop the device (no DMA into memory that is about to be freed) and give back everything the probe took */
static void rtl_release(struct rtl *r, int started)
{
    if (started) { outb(r->io + R_CR, 0); outw(r->io + R_IMR, 0); }
    nic_dma_free(r->rx, RXBUF);
    nic_dma_free(r->tx, 4 * TXSZ);
    kfree(r);
}

static int rtl_probe(struct ntos_pci_dev *pd)
{
    int g = nic_guard(pd, 0, 1, 0x100, "rtl8139");
    if (g) return g;
    struct rtl *r = kzalloc(sizeof *r);
    if (!r) return -NTOS_ENOMEM;
    r->pci = pd;
    r->io = (uint16_t)pd->bar[0];
    pci_enable_bus_master(pd);
    outb(r->io + R_CFG1, 0);                                 /* power on */
    outb(r->io + R_CR, CR_RST);
    for (int i = 0; i < 1000 && (inb(r->io + R_CR) & CR_RST); i++) udelay(10);
    for (int i = 0; i < 6; i++) r->dev.mac[i] = inb(r->io + R_IDR0 + i);
    r->rx = dma_alloc(RXBUF, 4096, &r->rx_phys);
    r->tx = dma_alloc(4 * TXSZ, 4096, &r->tx_phys);
    if (!r->rx || !r->tx) { rtl_release(r, 0); return -NTOS_ENOMEM; }
    outl(r->io + R_RBSTART, (uint32_t)r->rx_phys);
    outb(r->io + R_CR, CR_RE | CR_TE);
    outl(r->io + R_TCR, (3u << 24) | (7u << 8));             /* standard IFG, max DMA burst */
    outl(r->io + R_RCR, 0x0Eu | (1u << 7) | (7u << 8) | (7u << 13));   /* APM|AM|AB, WRAP, no FIFO threshold */
    outw(r->io + R_CAPR, 0xFFF0);
    r->dev.mtu = NTOS_ETH_MTU;
    r->dev.ops = &ops;
    r->dev.priv = r;
    r->dev.link_up = !(inb(r->io + R_MSR) & 0x04);
    r->dev.speed_mbps = 100;
    int rc = irq_register(pd, rtl_irq, r);
    if (rc) { kprintf("rtl8139: no interrupt (%d), driver disabled\n", rc); rtl_release(r, 1); return rc; }
    outw(r->io + R_ISR, 0xFFFF);
    outw(r->io + R_IMR, IS_ROK | IS_RER | IS_TOK | IS_TER | IS_RXOVW | IS_LINK | IS_FOVW);
    pd->driver_data = r;
    rc = netdev_register(&r->dev);
    if (rc) { irq_unregister(pd); pd->driver_data = 0; rtl_release(r, 1); }
    return rc;
}

static const struct ntos_pci_id rtl_ids[] = { { 0x10EC, 0x8139, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } };
static const struct ntos_driver rtl_driver = { "rtl8139", rtl_ids, rtl_probe, 0 };
NTOS_DRIVER(rtl_driver);
