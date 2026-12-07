/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* VMware vmxnet3 (PCI 15AD:07B0; VMware Workstation/ESXi "vmxnet3" adapter, QEMU -device vmxnet3), device revision 1.
 * The driver hands the device one shared block (DriverShared) describing one TX queue and one RX queue; packets move
 * through descriptor rings whose ownership is tracked with generation bits, and completion rings report what is done.
 * BAR0 holds the doorbells (interrupt mask, TX/RX producer), BAR1 the configuration registers (command, MAC, shared
 * block address). Layouts follow the public vmxnet3 interface definition. One interrupt (vector 0) carries RX and
 * device events; TX completions are collected when sending. */
#include <ntos/driver.h>
#include <ntos/netdev.h>
#include <string.h>
#include "nic_guard.h"

/* BAR0 */
#define PT_IMR      0x000                    /* vector 0 mask: 1 masked, 0 unmasked */
#define PT_TXPROD   0x600
#define PT_RXPROD   0x800
#define PT_RXPROD2  0xA00
/* BAR1 */
#define VD_VRRS     0x00
#define VD_UVRS     0x08
#define VD_DSAL     0x10
#define VD_DSAH     0x18
#define VD_CMD      0x20
#define VD_MACL     0x28
#define VD_MACH     0x30
#define VD_ICR      0x38
#define VD_ECR      0x40

#define CMD_ACTIVATE      0xCAFE0000u
#define CMD_RESET         0xCAFE0002u
#define CMD_RX_MODE       0xCAFE0003u
#define CMD_VLAN_FILTERS  0xCAFE0005u
#define CMD_GET_LINK      0xF00D0002u

#define RXM_UCAST   1u
#define RXM_MCAST   2u
#define RXM_BCAST   4u
#define RXM_ALL_MULTI 8u
#define ECR_LINK    4u

#define NTX   64
#define NRX   128
#define NRX2  32
#define NRXC  (NRX + NRX2)
#define BUFSZ 2048
#define TXDATA 128                            /* bytes per TX data-ring entry (revision 1 requires the ring) */

#define P __attribute__((packed))
struct P drv_info { uint32_t version, gos, rev_spt, upt_spt; };
struct P misc_conf {
    struct drv_info di;
    uint64_t upt_features, dd_pa, queue_desc_pa;
    uint32_t dd_len, queue_desc_len, mtu;
    uint16_t max_rx_sg;
    uint8_t ntxq, nrxq;
    uint32_t reserved[4];
};
struct P intr_conf { uint8_t auto_mask, nintrs, event_idx, mod_levels[25]; uint32_t ctrl, reserved[2]; };
struct P rx_filter { uint32_t rx_mode; uint16_t mf_len, pad; uint64_t mf_pa; uint32_t vf_table[128]; };
struct P var_conf { uint32_t ver, len; uint64_t pa; };
struct P shared {
    uint32_t magic, pad;
    struct misc_conf misc;
    struct intr_conf intr;
    struct rx_filter rxf;
    struct var_conf rss, pm, plugin;
    uint32_t ecr, reserved[5];
};
struct P txq_desc {
    uint32_t num_deferred, threshold; uint64_t reserved0;
    uint64_t ring_pa, data_pa, comp_pa, dd_pa, reserved1;
    uint32_t ring_size, data_size, comp_size, dd_len;
    uint8_t intr_idx, pad1; uint16_t data_desc_size; uint8_t pad2[4];
    uint8_t stopped, pad3[3]; uint32_t error;
    uint64_t stats[10];
    uint8_t pad4[88];
};
struct P rxq_desc {
    uint8_t update_prod, pad0[7]; uint64_t reserved0;
    uint64_t ring_pa[2], comp_pa, dd_pa, data_pa;
    uint32_t ring_size[2], comp_size, dd_len;
    uint8_t intr_idx, pad1; uint16_t data_desc_size; uint8_t pad2[4];
    uint8_t stopped, pad3[3]; uint32_t error;
    uint64_t stats[10];
    uint8_t pad4[88];                         /* 256 bytes, like the TX entry (VMware checks the table length) */
};
struct P qdesc { struct txq_desc tx; struct rxq_desc rx; };
_Static_assert(sizeof(struct shared) == 720, "DriverShared layout");
_Static_assert(sizeof(struct txq_desc) == 256 && sizeof(struct rxq_desc) == 256, "queue descriptor layout");

/* descriptors: dword 2 and 3 carry the bit fields */
struct desc { uint64_t addr; uint32_t d2, d3; };
#define TX_GEN   (1u << 14)                   /* d2: len 0-13, gen 14 */
#define TX_EOP   (1u << 12)                   /* d3 */
#define TX_CQ    (1u << 13)
#define RX_BODY  (1u << 14)                   /* d2: len 0-13, btype 14, gen 31 */
#define RX_GEN   (1u << 31)
struct comp { uint32_t d0, d1, d2, d3; };    /* gen is bit 31 of d3 in both completion kinds */
#define C_GEN    (1u << 31)

struct vmx {
    struct { void *p; size_t n; } al[12];                  /* DMA blocks taken by the probe (freed again if it fails) */
    int nal;
    volatile uint8_t *pt, *vd;
    struct ntos_netdev dev;
    struct shared *sh; paddr_t sh_pa;
    struct qdesc *qd; paddr_t qd_pa;
    struct desc *tx; struct comp *txc; uint8_t *txdata, *txbuf; paddr_t tx_pa, txc_pa, txdata_pa, txbuf_pa;
    struct desc *rx, *rx2; struct comp *rxc; uint8_t *rxbuf, *rxbuf2; paddr_t rx_pa, rx2_pa, rxc_pa, rxbuf_pa, rxbuf2_pa;
    uint32_t tx_next, tx_clean, tx_free, tx_gen, txc_next, txc_gen;
    uint32_t rx_fill, rx_gen, rx2_fill, rx2_gen, rxc_next, rxc_gen;
    ntos_spinlock tx_lock;
};

static inline void pt_wr(struct vmx *v, uint32_t r, uint32_t x) { mmio_write32(v->pt, r, x); }
static inline uint32_t vd_rd(struct vmx *v, uint32_t r) { return mmio_read32(v->vd, r); }
static inline void vd_wr(struct vmx *v, uint32_t r, uint32_t x) { mmio_write32(v->vd, r, x); }
static uint32_t cmd(struct vmx *v, uint32_t c) { vd_wr(v, VD_CMD, c); return vd_rd(v, VD_CMD); }

static void link_check(struct vmx *v)
{
    uint32_t l = cmd(v, CMD_GET_LINK);
    netdev_link_changed(&v->dev, l & 1, l >> 16);
}

static void tx_reap(struct vmx *v)                   /* tx_lock held */
{
    for (;;) {
        volatile struct comp *c = &v->txc[v->txc_next];
        if (((c->d3 & C_GEN) != 0) != v->txc_gen) break;
        uint32_t done = (c->d0 & 0xFFF) % NTX;
        while (v->tx_clean != (done + 1) % NTX) { v->tx_clean = (v->tx_clean + 1) % NTX; v->tx_free++; }
        if (++v->txc_next == NTX) { v->txc_next = 0; v->txc_gen ^= 1; }
    }
}

static int vmx_xmit(struct ntos_netdev *dev, const void *frame, size_t len)
{
    struct vmx *v = dev->priv;
    if (len < 14 || len > NTOS_ETH_FRAME_MAX) return -NTOS_EINVAL;
    spin_lock(&v->tx_lock);
    if (v->tx_free == 0) tx_reap(v);
    if (v->tx_free == 0) { dev->tx_dropped++; spin_unlock(&v->tx_lock); return -NTOS_EAGAIN; }
    uint32_t i = v->tx_next;
    memcpy(v->txbuf + (size_t)i * BUFSZ, frame, len);
    volatile struct desc *d = &v->tx[i];
    d->addr = v->txbuf_pa + (uint64_t)i * BUFSZ;
    d->d3 = TX_EOP | TX_CQ;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    d->d2 = (uint32_t)len | (v->tx_gen ? TX_GEN : 0);   /* the generation bit last: hands the slot to the device */
    if (++v->tx_next == NTX) { v->tx_next = 0; v->tx_gen ^= 1; }
    v->tx_free--;
    dev->tx_packets++;
    __asm__ volatile("mfence" ::: "memory");
    pt_wr(v, PT_TXPROD, v->tx_next);
    tx_reap(v);
    spin_unlock(&v->tx_lock);
    return 0;
}

static void rx_give(struct desc *ring, uint32_t *fill, uint32_t *gen, uint32_t n, paddr_t buf_pa, uint32_t body)
{
    volatile struct desc *d = &ring[*fill];
    d->addr = buf_pa + (uint64_t)*fill * BUFSZ;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    d->d2 = BUFSZ | body | (*gen ? RX_GEN : 0);
    if (++*fill == n) { *fill = 0; *gen ^= 1; }
}

static void vmx_irq(void *ctx)
{
    struct vmx *v = ctx;
    (void)vd_rd(v, VD_ICR);                               /* INTx: acknowledges; MSI/MSI-X: harmless */
    int r1 = 0, r2 = 0;
    for (;;) {
        volatile struct comp *c = &v->rxc[v->rxc_next];
        if (((c->d3 & C_GEN) != 0) != v->rxc_gen) break;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t idx = c->d0 & 0xFFF, rq = (c->d0 >> 16) & 0x3FF, len = c->d2 & 0x3FFF;
        int sop = (c->d0 >> 15) & 1, eop = (c->d0 >> 14) & 1, err = (c->d2 >> 14) & 1;
        if (rq == 0 && idx < NRX) {
            if (sop && eop && !err && len >= 14) netdev_rx(&v->dev, v->rxbuf + (size_t)idx * BUFSZ, len);
            else v->dev.rx_dropped++;
            rx_give(v->rx, &v->rx_fill, &v->rx_gen, NRX, v->rxbuf_pa, 0);
            r1 = 1;
        } else {                                          /* ring 2 (body buffers): only used for oversized frames */
            v->dev.rx_dropped++;
            rx_give(v->rx2, &v->rx2_fill, &v->rx2_gen, NRX2, v->rxbuf2_pa, RX_BODY);
            r2 = 1;
        }
        if (++v->rxc_next == NRXC) { v->rxc_next = 0; v->rxc_gen ^= 1; }
    }
    if (r1) pt_wr(v, PT_RXPROD, v->rx_fill);
    if (r2) pt_wr(v, PT_RXPROD2, v->rx2_fill);
    if (v->sh->ecr) {                                     /* device events: acknowledge by writing them back */
        uint32_t ecr = vd_rd(v, VD_ECR);
        vd_wr(v, VD_ECR, ecr);
        if (ecr & ECR_LINK) link_check(v);
    }
    pt_wr(v, PT_IMR, 0);                                  /* auto-masked by the device: unmask */
}

static const struct ntos_netdev_ops ops = { vmx_xmit, 0 };

/* reset the device when it was started (it stops using our memory), then give back everything the probe took */
static void vmx_release(struct vmx *v, int started)
{
    if (started) cmd(v, CMD_RESET);
    for (int i = 0; i < v->nal; i++) nic_dma_free(v->al[i].p, v->al[i].n);
    nic_unmap(v->pt, 4096);
    nic_unmap(v->vd, 4096);
    kfree(v);
}

#define ALLOC(ptr, pa, size) do { (ptr) = dma_alloc((size), 4096, &(pa)); if (!(ptr)) { vmx_release(v, 1); return -NTOS_ENOMEM; }     memset((ptr), 0, (size)); v->al[v->nal].p = (ptr); v->al[v->nal++].n = (size); } while (0)

static int vmx_probe(struct ntos_pci_dev *pd)
{
    int g = nic_guard(pd, 0, 0, 4096, "vmxnet3");
    if (!g) g = nic_guard(pd, 1, 0, 4096, "vmxnet3");
    if (g) return g;
    if (pd->bar_is_io[0] || pd->bar_is_io[1] || !pd->bar[0] || !pd->bar[1]) {
        kprintf("vmxnet3: unexpected BARs (%llx%s, %llx%s)\n", (unsigned long long)pd->bar[0], pd->bar_is_io[0] ? " io" : "",
                (unsigned long long)pd->bar[1], pd->bar_is_io[1] ? " io" : "");
        return -NTOS_ENOENT;
    }
    struct vmx *v = kzalloc(sizeof *v);
    if (!v) return -NTOS_ENOMEM;
    pci_enable_bus_master(pd);
    v->pt = mmio_map(pd->bar[0], 4096);
    v->vd = mmio_map(pd->bar[1], 4096);
    if (!v->pt || !v->vd) { vmx_release(v, 0); return -NTOS_ENOMEM; }
    uint32_t rev = vd_rd(v, VD_VRRS), upt = vd_rd(v, VD_UVRS);
    if (!(rev & 1) || !(upt & 1)) { kprintf("vmxnet3: revision 1 not offered (vrrs=%x uvrs=%x)\n", rev, upt); vmx_release(v, 0); return -NTOS_ENODEV; }
    vd_wr(v, VD_VRRS, 1);
    vd_wr(v, VD_UVRS, 1);
    cmd(v, CMD_RESET);

    uint32_t ml = vd_rd(v, VD_MACL), mh = vd_rd(v, VD_MACH);
    for (int i = 0; i < 4; i++) v->dev.mac[i] = (uint8_t)(ml >> (8 * i));
    v->dev.mac[4] = (uint8_t)mh; v->dev.mac[5] = (uint8_t)(mh >> 8);

    ALLOC(v->sh, v->sh_pa, sizeof *v->sh);
    ALLOC(v->qd, v->qd_pa, sizeof *v->qd);
    ALLOC(v->tx, v->tx_pa, NTX * sizeof(struct desc));
    ALLOC(v->txc, v->txc_pa, NTX * sizeof(struct comp));
    ALLOC(v->txdata, v->txdata_pa, NTX * TXDATA);
    ALLOC(v->txbuf, v->txbuf_pa, (size_t)NTX * BUFSZ);
    ALLOC(v->rx, v->rx_pa, NRX * sizeof(struct desc));
    ALLOC(v->rx2, v->rx2_pa, NRX2 * sizeof(struct desc));
    ALLOC(v->rxc, v->rxc_pa, NRXC * sizeof(struct comp));
    ALLOC(v->rxbuf, v->rxbuf_pa, (size_t)NRX * BUFSZ);
    ALLOC(v->rxbuf2, v->rxbuf2_pa, (size_t)NRX2 * BUFSZ);

    v->tx_gen = v->txc_gen = 1; v->tx_free = NTX - 1;
    v->rx_gen = v->rx2_gen = v->rxc_gen = 1;
    for (int i = 0; i < NRX; i++) rx_give(v->rx, &v->rx_fill, &v->rx_gen, NRX, v->rxbuf_pa, 0);
    for (int i = 0; i < NRX2; i++) rx_give(v->rx2, &v->rx2_fill, &v->rx2_gen, NRX2, v->rxbuf2_pa, RX_BODY);

    struct txq_desc *t = &v->qd->tx;
    t->ring_pa = v->tx_pa; t->data_pa = v->txdata_pa; t->comp_pa = v->txc_pa;
    t->ring_size = NTX; t->data_size = NTX; t->comp_size = NTX; t->data_desc_size = TXDATA; t->intr_idx = 0;
    struct rxq_desc *r = &v->qd->rx;
    r->ring_pa[0] = v->rx_pa; r->ring_pa[1] = v->rx2_pa; r->comp_pa = v->rxc_pa;
    r->ring_size[0] = NRX; r->ring_size[1] = NRX2; r->comp_size = NRXC; r->intr_idx = 0;

    struct shared *s = v->sh;
    s->magic = 0xBABEFEE1u;
    s->misc.di.version = 0x00010000u;
    s->misc.di.gos = 2 | (1u << 2);                     /* 64-bit; type 1: VMware rejects activation with type 0 (unknown) */
    s->misc.di.rev_spt = 1; s->misc.di.upt_spt = 1;
    s->misc.queue_desc_pa = v->qd_pa; s->misc.queue_desc_len = sizeof *v->qd;
    s->misc.mtu = NTOS_ETH_MTU; s->misc.max_rx_sg = 1; s->misc.ntxq = 1; s->misc.nrxq = 1;
    s->intr.auto_mask = 1; s->intr.nintrs = 1; s->intr.event_idx = 0; s->intr.ctrl = 1;   /* all disabled until ready */
    s->rxf.rx_mode = RXM_UCAST | RXM_BCAST | RXM_MCAST | RXM_ALL_MULTI;
    s->rxf.vf_table[0] = 1;                               /* VLAN 0 entry: accept untagged frames */

    vd_wr(v, VD_DSAL, (uint32_t)v->sh_pa);
    vd_wr(v, VD_DSAH, (uint32_t)(v->sh_pa >> 32));
    uint32_t act = cmd(v, CMD_ACTIVATE);
    if (act) { kprintf("vmxnet3: activation failed (%x)\n", act); vmx_release(v, 1); return -NTOS_EIO; }
    pt_wr(v, PT_RXPROD, v->rx_fill);
    pt_wr(v, PT_RXPROD2, v->rx2_fill);
    cmd(v, CMD_RX_MODE);
    cmd(v, CMD_VLAN_FILTERS);

    v->dev.mtu = NTOS_ETH_MTU;
    v->dev.ops = &ops;
    v->dev.priv = v;
    uint32_t l = cmd(v, CMD_GET_LINK);
    v->dev.link_up = l & 1;
    v->dev.speed_mbps = l >> 16;
    int rc = irq_register(pd, vmx_irq, v);
    if (rc) { kprintf("vmxnet3: no interrupt (%d), driver disabled\n", rc); vmx_release(v, 1); return rc; }
    s->intr.ctrl = 0;                                     /* enable interrupts */
    pt_wr(v, PT_IMR, 0);
    kprintf("NTOS: vmxnet3: link %s %u Mb/s\n", v->dev.link_up ? "up" : "down", v->dev.speed_mbps);
    pd->driver_data = v;
    rc = netdev_register(&v->dev);
    if (rc) { irq_unregister(pd); pd->driver_data = 0; vmx_release(v, 1); }
    return rc;
}

static const struct ntos_pci_id vmx_ids[] = { { 0x15AD, 0x07B0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } };
static const struct ntos_driver vmx_driver = { "vmxnet3", vmx_ids, vmx_probe, 0 };
NTOS_DRIVER(vmx_driver);
