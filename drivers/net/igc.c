/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Intel igc: I225 / I226 2.5 GbE (ids in igc_ids.h). Written from the Intel datasheets' register descriptions and the public
 * register layout, not tested on hardware: QEMU has no igc model. The queue registers, advanced descriptors and
 * interrupt routing are the igb ones (queue 0 only, one buffer per packet, MSI-X vector 0 for every cause). What differs:
 *   - reset is a device reset (CTRL.DEV_RST) followed by waiting for the NVM auto-read (EECD.AUTO_RD) and the port reset
 *     (STATUS.PF_RST_DONE); there is no PHY access through MDIC (the internal PHY autonegotiates on its own, up to 2.5 Gb/s)
 *   - the link speed field has a 2.5 Gb/s bit (STATUS bit 22)
 *   - the MAC comes from RAL0/RAH0 (loaded by hardware); blank-NVM parts get a locally administered address from the PCI slot.
 * Every init step logs one "igc:" line so a failing board shows where it stopped. */
#include <ntos/driver.h>
#include <ntos/netdev.h>
#include <string.h>
#include "igc_ids.h"
#include "nic_guard.h"

#define R_CTRL      0x0000
#define R_STATUS    0x0008
#define R_EECD      0x0010
#define R_CTRL_EXT  0x0018
#define R_ICR       0x1500
#define R_ICS       0x1504
#define R_IMS       0x1508
#define R_IMC       0x150C
#define R_GPIE      0x1514
#define R_EICS      0x1520
#define R_EIMS      0x1524
#define R_EIMC      0x1528
#define R_EIAC      0x152C
#define R_EIAM      0x1530
#define R_EICR      0x1580
#define R_IVAR0     0x1700
#define R_IVAR_MISC 0x1740
#define R_RCTL      0x0100
#define R_TCTL      0x0400
#define R_RDBAL     0xC000                  /* queue 0 (the 0x2800 aliases exist on 82576 but not on every model) */
#define R_RDBAH     0xC004
#define R_RDLEN     0xC008
#define R_SRRCTL    0xC00C
#define R_RDH       0xC010
#define R_RDT       0xC018
#define R_RXDCTL    0xC028
#define R_TDBAL     0xE000
#define R_TDBAH     0xE004
#define R_TDLEN     0xE008
#define R_TDH       0xE010
#define R_TDT       0xE018
#define R_TXDCTL    0xE028
#define R_MTA       0x5200
#define R_RAL0      0x5400
#define R_RAH0      0x5404

#define CTRL_SLU   (1u << 6)
#define CTRL_DEV_RST (1u << 29)
#define EECD_AUTO_RD (1u << 9)
#define ST_PF_RST_DONE (1u << 21)
#define CTRL_EXT_DRV_LOAD (1u << 28)
#define ST_LU      (1u << 1)
#define RCTL_EN    (1u << 1)
#define RCTL_BAM   (1u << 15)
#define RCTL_SECRC (1u << 26)
#define TCTL_EN    (1u << 1)
#define TCTL_PSP   (1u << 3)
#define QCTL_EN    (1u << 25)               /* RXDCTL / TXDCTL queue enable */
#define IC_LSC     (1u << 2)
#define IC_RXDMT0  (1u << 4)
#define IC_RXO     (1u << 6)
#define IC_RXT0    (1u << 7)
#define GPIE_NSICR (1u << 0)
#define GPIE_MSIX  (1u << 4)
#define GPIE_EIAME (1u << 30)
#define GPIE_PBA   (1u << 31)
#define IVAR_VALID 0x80u

#define NRX 128
#define NTX 64
#define BUFSZ 2048

/* advanced receive descriptor: read format (buffer addresses) / write-back format (status, length) */
struct rxd { union { struct { uint64_t pkt, hdr; } rd; struct { uint32_t info, rss, status; uint16_t len, vlan; } wb; }; };
/* advanced transmit data descriptor; the write-back sets DD (bit 0) in olinfo */
struct txd { uint64_t addr; uint32_t cmd_len, olinfo; };
#define RXS_DD    (1u << 0)
#define RXS_EOP   (1u << 1)
#define RXE_RXE   (1u << 31)
#define TXD_DATA  (3u << 20)                /* DTYP = advanced data */
#define TXD_EOP   (1u << 24)
#define TXD_IFCS  (1u << 25)
#define TXD_RS    (1u << 27)
#define TXD_DEXT  (1u << 29)
#define SRRCTL_ADV_ONEBUF (1u << 25)

struct igc {
    volatile uint8_t *mmio;
    struct ntos_pci_dev *pci;
    struct ntos_netdev dev;
    int msix;
    struct rxd *rx; uint8_t *rxbuf; paddr_t rx_phys, rxbuf_phys;
    struct txd *tx; uint8_t *txbuf; paddr_t tx_phys, txbuf_phys;
    uint32_t rx_next, tx_tail;
    ntos_spinlock tx_lock;
};

static inline uint32_t rd(struct igc *e, uint32_t r) { return mmio_read32(e->mmio, r); }
static inline void wr(struct igc *e, uint32_t r, uint32_t v) { mmio_write32(e->mmio, r, v); }

static int link_speed(struct igc *e) { return igc_status_speed(rd(e, R_STATUS)); }

static int igc_xmit(struct ntos_netdev *dev, const void *frame, size_t len)
{
    struct igc *e = dev->priv;
    if (len < 14 || len > NTOS_ETH_FRAME_MAX) return -NTOS_EINVAL;
    spin_lock(&e->tx_lock);
    uint32_t i = e->tx_tail;
    volatile struct txd *d = &e->tx[i];
    if (!(d->olinfo & 1)) { dev->tx_dropped++; spin_unlock(&e->tx_lock); return -NTOS_EAGAIN; }   /* hardware still owns it */
    memcpy(e->txbuf + (size_t)i * BUFSZ, frame, len);
    if (len < 60) { memset(e->txbuf + (size_t)i * BUFSZ + len, 0, 60 - len); len = 60; }
    d->addr = e->txbuf_phys + (uint64_t)i * BUFSZ;
    d->cmd_len = TXD_DATA | TXD_DEXT | TXD_EOP | TXD_IFCS | TXD_RS | (uint32_t)len;
    d->olinfo = (uint32_t)len << 14;                    /* PAYLEN */
    e->tx_tail = (i + 1) % NTX;
    dev->tx_packets++;
    __asm__ volatile("mfence" ::: "memory");
    wr(e, R_TDT, e->tx_tail);
    spin_unlock(&e->tx_lock);
    return 0;
}

static void igc_rx(struct igc *e)
{
    for (;;) {
        volatile struct rxd *d = &e->rx[e->rx_next];
        uint32_t st = d->wb.status;
        if (!(st & RXS_DD)) break;
        uint16_t len = d->wb.len;
        if ((st & RXS_EOP) && !(st & RXE_RXE) && len >= 14) netdev_rx(&e->dev, e->rxbuf + (size_t)e->rx_next * BUFSZ, len);
        else e->dev.rx_dropped++;
        d->rd.pkt = e->rxbuf_phys + (uint64_t)e->rx_next * BUFSZ;   /* the write-back overwrote the addresses */
        d->rd.hdr = 0;
        wr(e, R_RDT, e->rx_next);                       /* give the slot back */
        e->rx_next = (e->rx_next + 1) % NRX;
    }
}

static void igc_irq(void *ctx)
{
    struct igc *e = ctx;
    if (e->msix) (void)rd(e, R_EICR);                   /* EIAC auto-clears it; read for posted-write ordering */
    uint32_t icr = rd(e, R_ICR);                        /* read clears */
    igc_rx(e);                                          /* RX causes go to EICR, not ICR, in MSI-X mode: always look */
    int up = !!(rd(e, R_STATUS) & ST_LU);               /* in MSI-X mode the link cause is not latched in ICR: compare */
    if ((icr & IC_LSC) || up != e->dev.link_up) netdev_link_changed(&e->dev, up, link_speed(e));
    if (e->msix) wr(e, R_EIMS, 1);
}

static int msix_on(struct ntos_pci_dev *pd)             /* did irq_register pick MSI-X? */
{
    if (!(pci_read32(pd, 0x04) & (1u << 20))) return 0;   /* no capability list */
    uint8_t p = (uint8_t)(pci_read32(pd, 0x34) & 0xFC);
    for (int n = 0; p && n < 48; n++) {
        uint32_t h = pci_read32(pd, p);
        if ((h & 0xFF) == 0x11) return !!(h & (1u << 31));   /* MSI-X enable */
        p = (uint8_t)((h >> 8) & 0xFC);
    }
    return 0;
}

static const struct ntos_netdev_ops ops = { igc_xmit, 0 };

/* stop the device (no DMA into memory that is about to be freed) and give back everything the probe took */
static void igc_release(struct igc *e, int started)
{
    if (started && e->mmio) {
        wr(e, R_IMC, 0xFFFFFFFFu);
    wr(e, R_EIMC, 0xFFFFFFFFu);
    wr(e, R_RXDCTL, 0); wr(e, R_TXDCTL, 0);
        wr(e, R_RCTL, 0); wr(e, R_TCTL, 0);
    }
    nic_dma_free(e->rx, NRX * sizeof(struct rxd));
    nic_dma_free(e->rxbuf, (size_t)NRX * BUFSZ);
    nic_dma_free(e->tx, NTX * sizeof(struct txd));
    nic_dma_free(e->txbuf, (size_t)NTX * BUFSZ);
    nic_unmap(e->mmio, e->pci->bar_size[0] ? e->pci->bar_size[0] : 0x20000);
    kfree(e);
}

static int igc_probe(struct ntos_pci_dev *pd)
{
    const struct igc_id *id = igc_lookup(pd->device);
    if (!id) return -NTOS_ENOENT;
    int g = nic_guard(pd, 0, 0, 0x10000, "igc");
    if (g) return g;
    struct igc *e = kzalloc(sizeof *e);
    if (!e) return -NTOS_ENOMEM;
    e->pci = pd;
    kprintf("igc: %04x:%04x %s (%s), BAR0 %llx size %llx\n", pd->vendor, pd->device, id->name, id->part == IGC_PART_I226 ? "I226" : "I225", (unsigned long long)pd->bar[0], (unsigned long long)pd->bar_size[0]);
    pci_enable_bus_master(pd);
    kprintf("igc: step 1 bus master on\n");
    e->mmio = mmio_map(pd->bar[0], pd->bar_size[0] ? pd->bar_size[0] : 0x20000);
    if (!e->mmio) { kprintf("igc: step 2 BAR0 map failed\n"); kfree(e); return -NTOS_ENOMEM; }
    kprintf("igc: step 2 BAR0 mapped\n");

    wr(e, R_IMC, 0xFFFFFFFFu); wr(e, R_EIMC, 0xFFFFFFFFu);
    wr(e, R_RCTL, 0); wr(e, R_TCTL, TCTL_PSP);                       /* receiver and transmitter off before the reset */
    (void)rd(e, R_STATUS);
    sleep_ms(10);
    wr(e, R_CTRL, rd(e, R_CTRL) | CTRL_DEV_RST);
    int t;
    for (t = 0; t < 200 && (rd(e, R_CTRL) & CTRL_DEV_RST); t++) sleep_ms(1);
    kprintf("igc: step 3 device reset %s after %d ms\n", (rd(e, R_CTRL) & CTRL_DEV_RST) ? "did not complete" : "done", t);
    for (t = 0; t < 200 && !(rd(e, R_EECD) & EECD_AUTO_RD); t++) sleep_ms(1);
    kprintf("igc: step 4 NVM auto-read %s (%d ms), PF_RST_DONE %d\n", (rd(e, R_EECD) & EECD_AUTO_RD) ? "done" : "not signalled", t, !!(rd(e, R_STATUS) & ST_PF_RST_DONE));
    wr(e, R_IMC, 0xFFFFFFFFu); wr(e, R_EIMC, 0xFFFFFFFFu);
    (void)rd(e, R_ICR);
    wr(e, R_CTRL_EXT, rd(e, R_CTRL_EXT) | CTRL_EXT_DRV_LOAD);   /* tell the management firmware a driver owns the port */
    wr(e, R_CTRL, (rd(e, R_CTRL) | CTRL_SLU) & ~(1u << 31) & ~(1u << 3));
    kprintf("igc: step 5 driver loaded, link-up forced on in CTRL (autoneg in the PHY)\n");

    uint32_t ral = rd(e, R_RAL0), rah = rd(e, R_RAH0);
    if (!(ral | (rah & 0xFFFF)) || (ral == 0xFFFFFFFFu && (rah & 0xFFFF) == 0xFFFF)) {      /* blank NVM: a locally administered address from the PCI slot */
        ral = 0x544E0002u; rah = (uint32_t)pd->bus | ((uint32_t)(pd->slot << 3 | pd->func) << 8);
        kprintf("igc: step 6 MAC not in the NVM, using a locally administered one\n");
    }
    e->dev.mac[0] = (uint8_t)ral; e->dev.mac[1] = (uint8_t)(ral >> 8); e->dev.mac[2] = (uint8_t)(ral >> 16);
    e->dev.mac[3] = (uint8_t)(ral >> 24); e->dev.mac[4] = (uint8_t)rah; e->dev.mac[5] = (uint8_t)(rah >> 8);
    wr(e, R_RAL0, ral);
    wr(e, R_RAH0, (rah & 0xFFFF) | (1u << 31));
    for (int i = 0; i < 128; i++) wr(e, R_MTA + 4 * i, 0);
    kprintf("igc: step 6 MAC %02x:%02x:%02x:%02x:%02x:%02x\n", e->dev.mac[0], e->dev.mac[1], e->dev.mac[2], e->dev.mac[3], e->dev.mac[4], e->dev.mac[5]);

    e->rx = dma_alloc(NRX * sizeof(struct rxd), 4096, &e->rx_phys);
    e->rxbuf = dma_alloc((size_t)NRX * BUFSZ, 4096, &e->rxbuf_phys);
    e->tx = dma_alloc(NTX * sizeof(struct txd), 4096, &e->tx_phys);
    e->txbuf = dma_alloc((size_t)NTX * BUFSZ, 4096, &e->txbuf_phys);
    if (!e->rx || !e->rxbuf || !e->tx || !e->txbuf) { kprintf("igc: step 7 DMA memory failed\n"); igc_release(e, 1); return -NTOS_ENOMEM; }
    for (int i = 0; i < NRX; i++) e->rx[i].rd.pkt = e->rxbuf_phys + (uint64_t)i * BUFSZ;
    for (int i = 0; i < NTX; i++) e->tx[i].olinfo = 1;  /* DD: free */
    kprintf("igc: step 7 rings allocated (rx %d, tx %d descriptors)\n", NRX, NTX);

    wr(e, R_RXDCTL, 0);                                 /* queue off while the ring is set up */
    wr(e, R_RDBAL, (uint32_t)e->rx_phys); wr(e, R_RDBAH, (uint32_t)(e->rx_phys >> 32));
    wr(e, R_RDLEN, NRX * sizeof(struct rxd));
    wr(e, R_SRRCTL, SRRCTL_ADV_ONEBUF | BUFSZ / 1024);  /* 2 KiB buffers, advanced one-buffer descriptors */
    wr(e, R_RDH, 0); wr(e, R_RDT, 0);
    wr(e, R_RXDCTL, QCTL_EN | (1u << 16) | (8u << 8) | 8u);   /* enable | WTHRESH | HTHRESH | PTHRESH */
    for (t = 0; t < 100 && !(rd(e, R_RXDCTL) & QCTL_EN); t++) udelay(10);
    kprintf("igc: step 8 rx queue 0 %s\n", (rd(e, R_RXDCTL) & QCTL_EN) ? "enabled" : "did not enable");
    wr(e, R_RDT, NRX - 1);
    wr(e, R_TXDCTL, 0);
    wr(e, R_TDBAL, (uint32_t)e->tx_phys); wr(e, R_TDBAH, (uint32_t)(e->tx_phys >> 32));
    wr(e, R_TDLEN, NTX * sizeof(struct txd));
    wr(e, R_TDH, 0); wr(e, R_TDT, 0);
    wr(e, R_TXDCTL, QCTL_EN | (1u << 16) | (1u << 8) | 8u);
    for (t = 0; t < 100 && !(rd(e, R_TXDCTL) & QCTL_EN); t++) udelay(10);
    kprintf("igc: step 9 tx queue 0 %s\n", (rd(e, R_TXDCTL) & QCTL_EN) ? "enabled" : "did not enable");
    wr(e, R_TCTL, TCTL_EN | TCTL_PSP | (0x10u << 4) | (0x40u << 12));
    wr(e, R_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);     /* broadcast + our unicast */
    kprintf("igc: step 10 receiver and transmitter on\n");

    e->dev.mtu = NTOS_ETH_MTU;
    e->dev.ops = &ops;
    e->dev.priv = e;
    for (t = 0; t < 400 && !(rd(e, R_STATUS) & ST_LU); t++) sleep_ms(10);   /* autonegotiation (2.5G can take a few seconds): up to 4 s */
    e->dev.link_up = !!(rd(e, R_STATUS) & ST_LU);
    e->dev.speed_mbps = link_speed(e);
    kprintf("igc: step 11 link %s %d Mb/s after %d ms\n", e->dev.link_up ? "up" : "down", e->dev.speed_mbps, t * 10);
    int r = irq_register(pd, igc_irq, e);
    if (r) { kprintf("igc: step 12 no interrupt (%d), driver disabled\n", r); igc_release(e, 1); return r; }
    e->msix = msix_on(pd);
    if (e->msix) {                                      /* RX 0, TX 0 and "other" (link) all on vector 0 */
        wr(e, R_GPIE, GPIE_MSIX | GPIE_PBA | GPIE_NSICR);
        wr(e, R_IVAR0, (IVAR_VALID | 0) | (IVAR_VALID | 0) << 8);
        wr(e, R_IVAR_MISC, (IVAR_VALID | 0) << 8);
        wr(e, R_EIAC, 1); wr(e, R_EIAM, 0);
        wr(e, R_EIMS, 1);
    }
    wr(e, R_IMS, IC_LSC | IC_RXDMT0 | IC_RXO | IC_RXT0);
    kprintf("igc: step 12 interrupts via %s\n", e->msix ? "MSI-X" : "MSI/INTx");
    kprintf("NTOS: igc: %04x:%04x %s, link %s\n", pd->vendor, pd->device, id->name, e->dev.link_up ? "up" : "down");
    pd->driver_data = e;
    r = netdev_register(&e->dev);
    if (r) { irq_unregister(pd); pd->driver_data = 0; igc_release(e, 1); }
    return r;
}

static const struct ntos_pci_id igc_pci_ids[] = {
#define X(idv, p, n) { 0x8086, idv, 0, 0, 0, 0 },
    IGC_IDS(X)
#undef X
    { 0, 0, 0, 0, 0, 0 },
};
static const struct ntos_driver igc_driver = { "igc", igc_pci_ids, igc_probe, 0 };
NTOS_DRIVER(igc_driver);
