/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* virtio-net over modern (virtio 1.0) PCI: common/notify/ISR/device capabilities, one RX and one TX
 * split virtqueue (no mergeable buffers, no offloads). Also binds QEMU's transitional device (1af4:1000),
 * which exposes the same modern capabilities. Interrupts: MSI-X vector 0 for everything when the device
 * has MSI-X, otherwise the legacy line + the ISR register. */
#include <ntos/driver.h>
#include <ntos/netdev.h>
#include <string.h>
#include "nic_guard.h"

#define QS      64                      /* queue size for both queues */
#define BUFSZ   2048
#define HDR     12                      /* struct virtio_net_hdr incl. num_buffers (VERSION_1) */

#define ST_ACK 1
#define ST_DRIVER 2
#define ST_DRIVER_OK 4
#define ST_FEATURES_OK 8
#define ST_FAILED 0x80

#define F_MAC    (1u << 5)
#define F_STATUS (1u << 16)

struct vq {
    uint8_t *mem; paddr_t phys;
    volatile uint8_t *desc, *avail, *used;
    uint16_t avail_idx, used_seen;
    volatile uint16_t *notify;
};

struct vnet {
    struct ntos_pci_dev *pci;
    struct ntos_netdev dev;
    volatile uint8_t *common, *isr, *devcfg;
    uint8_t *rxbuf; paddr_t rxbuf_phys;
    uint8_t *txbuf; paddr_t txbuf_phys;
    struct vq rxq, txq;
    uint8_t txbusy[QS];
    uint32_t tx_next;
    int has_status;
    ntos_spinlock lock;
};

static inline uint8_t  rd8(volatile uint8_t *b, uint32_t o) { return *(volatile uint8_t *)(b + o); }
static inline uint16_t rd16(volatile uint8_t *b, uint32_t o) { return *(volatile uint16_t *)(b + o); }
static inline void wr8(volatile uint8_t *b, uint32_t o, uint8_t v) { *(volatile uint8_t *)(b + o) = v; }
static inline void wr16(volatile uint8_t *b, uint32_t o, uint16_t v) { *(volatile uint16_t *)(b + o) = v; }
static inline void wr32(volatile uint8_t *b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; }
static inline void wr64(volatile uint8_t *b, uint32_t o, uint64_t v) { wr32(b, o, (uint32_t)v); wr32(b, o + 4, (uint32_t)(v >> 32)); }

/* descriptor: addr u64, len u32, flags u16, next u16 */
static void desc_set(struct vq *q, int i, uint64_t addr, uint32_t len, uint16_t flags)
{
    volatile uint8_t *d = q->desc + 16 * i;
    wr64(d, 0, addr); wr32(d, 8, len); wr16(d, 12, flags); wr16(d, 14, 0);
}

static void avail_push(struct vq *q, uint16_t head)
{
    wr16(q->avail, 4 + 2 * (q->avail_idx % QS), head);
    __asm__ volatile("" ::: "memory");
    q->avail_idx++;
    wr16(q->avail, 2, q->avail_idx);
    __asm__ volatile("mfence" ::: "memory");
}

static void vq_notify(struct vq *q, uint16_t index) { *q->notify = index; }

static void tx_reclaim(struct vnet *v)
{
    while (v->txq.used_seen != rd16(v->txq.used, 2)) {
        uint32_t id = *(volatile uint32_t *)(v->txq.used + 4 + 8 * (v->txq.used_seen % QS));
        if (id < QS) v->txbusy[id] = 0;
        v->txq.used_seen++;
    }
}

static int vnet_xmit(struct ntos_netdev *dev, const void *frame, size_t len)
{
    struct vnet *v = dev->priv;
    if (len < 14 || len > NTOS_ETH_FRAME_MAX) return -NTOS_EINVAL;
    spin_lock(&v->lock);
    tx_reclaim(v);
    int slot = -1;
    for (uint32_t k = 0; k < QS; k++) {
        uint32_t i = (v->tx_next + k) % QS;
        if (!v->txbusy[i]) { slot = (int)i; break; }
    }
    if (slot < 0) { dev->tx_dropped++; spin_unlock(&v->lock); return -NTOS_EAGAIN; }
    uint8_t *b = v->txbuf + (size_t)slot * BUFSZ;
    memset(b, 0, HDR);
    memcpy(b + HDR, frame, len);
    desc_set(&v->txq, slot, v->txbuf_phys + (uint64_t)slot * BUFSZ, (uint32_t)(HDR + len), 0);
    v->txbusy[slot] = 1;
    v->tx_next = (uint32_t)slot + 1;
    avail_push(&v->txq, (uint16_t)slot);
    vq_notify(&v->txq, 1);
    dev->tx_packets++;
    spin_unlock(&v->lock);
    return 0;
}

static void vnet_rx(struct vnet *v)
{
    struct vq *q = &v->rxq;
    int pushed = 0;
    while (q->used_seen != rd16(q->used, 2)) {
        uint32_t e = 4 + 8 * (q->used_seen % QS);
        uint32_t id = *(volatile uint32_t *)(q->used + e), len = *(volatile uint32_t *)(q->used + e + 4);
        q->used_seen++;
        if (id >= QS) continue;
        if (len > HDR + 14 && len <= BUFSZ) netdev_rx(&v->dev, v->rxbuf + (size_t)id * BUFSZ + HDR, len - HDR);
        else v->dev.rx_dropped++;
        avail_push(q, (uint16_t)id);                         /* same descriptor goes back to the device */
        pushed = 1;
    }
    if (pushed) vq_notify(q, 0);
}

static void vnet_link(struct vnet *v)
{
    if (!v->has_status) return;
    bool up = rd16(v->devcfg, 6) & 1;
    if (up != v->dev.link_up) netdev_link_changed(&v->dev, up, 10000);
}

static void vnet_irq(void *ctx)
{
    struct vnet *v = ctx;
    if (v->isr) (void)rd8(v->isr, 0);                        /* read acks the legacy line */
    vnet_rx(v);
    spin_lock(&v->lock);
    tx_reclaim(v);
    spin_unlock(&v->lock);
    vnet_link(v);
}

static int vq_setup(struct vnet *v, struct vq *q, int index, volatile uint8_t *notify_base, uint32_t notify_mult)
{
    volatile uint8_t *c = v->common;
    wr16(c, 0x16, (uint16_t)index);
    if (rd16(c, 0x18) < QS) return -NTOS_EINVAL;
    wr16(c, 0x18, QS);
    size_t used_off = NTOS_ALIGN_UP(16 * QS + 6 + 2 * QS, 4096);
    q->mem = dma_alloc(used_off + 6 + 8 * QS, 4096, &q->phys);
    if (!q->mem) return -NTOS_ENOMEM;
    q->desc = q->mem; q->avail = q->mem + 16 * QS; q->used = q->mem + used_off;
    wr64(c, 0x20, q->phys); wr64(c, 0x28, q->phys + 16 * QS); wr64(c, 0x30, q->phys + used_off);
    q->notify = (volatile uint16_t *)(notify_base + (uint32_t)rd16(c, 0x1E) * notify_mult);
    return 0;
}

static const struct ntos_netdev_ops ops = { vnet_xmit, 0 };

static size_t vq_bytes(void) { return NTOS_ALIGN_UP(16 * QS + 6 + 2 * QS, 4096) + 6 + 8 * QS; }

/* reset the device (it stops using our memory), then give back everything the probe took */
static void vnet_release(struct vnet *v, struct ntos_pci_dev *pd, volatile uint8_t *const *bars)
{
    if (v->common) wr8(v->common, 0x14, 0);
    nic_dma_free(v->rxq.mem, vq_bytes());
    nic_dma_free(v->txq.mem, vq_bytes());
    nic_dma_free(v->rxbuf, (size_t)QS * BUFSZ);
    nic_dma_free(v->txbuf, (size_t)QS * BUFSZ);
    for (int b = 0; b < 6; b++) nic_unmap(bars[b], pd->bar_size[b]);
    kfree(v);
}

static int vnet_probe(struct ntos_pci_dev *pd)
{
    struct { int found; uint8_t bar; uint32_t off, len, mult; } cap[5];
    memset(cap, 0, sizeof cap);
    int has_msix = 0;
    uint8_t ptr = (uint8_t)(pci_read32(pd, 0x34) & 0xFC);
    for (int guard = 0; ptr >= 0x40 && guard < 48; guard++) {
        uint32_t h = pci_read32(pd, ptr);
        uint8_t id = (uint8_t)h, next = (uint8_t)((h >> 8) & 0xFC);
        if (id == 0x11) has_msix = 1;
        if (id == 0x09) {
            uint8_t type = (uint8_t)(h >> 24);
            if (type >= 1 && type <= 4) {
                cap[type].found = 1;
                cap[type].bar = (uint8_t)pci_read32(pd, ptr + 4);
                cap[type].off = pci_read32(pd, ptr + 8);
                cap[type].len = pci_read32(pd, ptr + 12);
                if (type == 2) cap[type].mult = pci_read32(pd, ptr + 16);
            }
        }
        ptr = next;
    }
    if (!cap[1].found || !cap[2].found || !cap[4].found) return -NTOS_ENOENT;        /* legacy-only device: not supported */
    if (pd->class_code != NIC_PCI_CLASS_NETWORK) { kprintf("virtio-net: %04x:%04x at %02x:%02x.%x ignored: not a network controller (class %02x)\n", pd->vendor, pd->device, pd->bus, pd->slot, pd->func, pd->class_code); return -NTOS_ENOENT; }
    for (int t = 1; t <= 4; t++)
        if (cap[t].found && (cap[t].bar > 5 || pd->bar_is_io[cap[t].bar] || !pd->bar[cap[t].bar] ||
            (pd->bar_size[cap[t].bar] && ((uint64_t)cap[t].off + cap[t].len > pd->bar_size[cap[t].bar] || pd->bar_size[cap[t].bar] > NIC_BAR_MAX)))) return -NTOS_ENOENT;   /* the capability must lie inside its BAR */

    struct vnet *v = kzalloc(sizeof *v);
    if (!v) return -NTOS_ENOMEM;
    v->pci = pd;
    pci_enable_bus_master(pd);
    volatile uint8_t *bars[6] = { 0 };
    for (int t = 1; t <= 4; t++) {
        if (!cap[t].found) continue;
        uint8_t b = cap[t].bar;
        if (!bars[b]) bars[b] = mmio_map(pd->bar[b], pd->bar_size[b]);
        if (!bars[b]) { vnet_release(v, pd, bars); return -NTOS_ENOMEM; }
    }
    v->common = bars[cap[1].bar] + cap[1].off;
    volatile uint8_t *notify_base = bars[cap[2].bar] + cap[2].off;
    if (cap[3].found) v->isr = bars[cap[3].bar] + cap[3].off;
    v->devcfg = bars[cap[4].bar] + cap[4].off;
    volatile uint8_t *c = v->common;

    wr8(c, 0x14, 0);                                          /* reset */
    for (int i = 0; i < 100 && rd8(c, 0x14); i++) sleep_ms(1);
    wr8(c, 0x14, ST_ACK);
    wr8(c, 0x14, ST_ACK | ST_DRIVER);
    wr32(c, 0x00, 0);
    uint32_t lo = *(volatile uint32_t *)(c + 4);
    wr32(c, 0x00, 1);
    uint32_t hi = *(volatile uint32_t *)(c + 4);
    if (!(hi & 1)) { wr8(c, 0x14, ST_FAILED); kprintf("virtio-net: device lacks VERSION_1\n"); vnet_release(v, pd, bars); return -NTOS_ENOENT; }
    uint32_t want_lo = lo & (F_MAC | F_STATUS);
    v->has_status = !!(want_lo & F_STATUS);
    wr32(c, 0x08, 0); wr32(c, 0x0C, want_lo);
    wr32(c, 0x08, 1); wr32(c, 0x0C, 1);                      /* VERSION_1 */
    wr8(c, 0x14, ST_ACK | ST_DRIVER | ST_FEATURES_OK);
    if (!(rd8(c, 0x14) & ST_FEATURES_OK)) { wr8(c, 0x14, ST_FAILED); vnet_release(v, pd, bars); return -NTOS_EIO; }

    int r;
    if ((r = vq_setup(v, &v->rxq, 0, notify_base, cap[2].mult)) || (r = vq_setup(v, &v->txq, 1, notify_base, cap[2].mult))) { vnet_release(v, pd, bars); return r; }
    v->rxbuf = dma_alloc((size_t)QS * BUFSZ, 4096, &v->rxbuf_phys);
    v->txbuf = dma_alloc((size_t)QS * BUFSZ, 4096, &v->txbuf_phys);
    if (!v->rxbuf || !v->txbuf) { vnet_release(v, pd, bars); return -NTOS_ENOMEM; }
    for (int i = 0; i < QS; i++) {
        desc_set(&v->rxq, i, v->rxbuf_phys + (uint64_t)i * BUFSZ, BUFSZ, 2);     /* device-writable */
        wr16(v->rxq.avail, 4 + 2 * i, (uint16_t)i);
    }
    v->rxq.avail_idx = QS;
    wr16(v->rxq.avail, 2, QS);

    if (cap[4].found && (want_lo & F_MAC)) for (int i = 0; i < 6; i++) v->dev.mac[i] = rd8(v->devcfg, (uint32_t)i);
    else { v->dev.mac[0] = 0x52; v->dev.mac[1] = 0x54; v->dev.mac[2] = 0; v->dev.mac[3] = 0x12; v->dev.mac[4] = 0x34; v->dev.mac[5] = 0x57; }
    v->dev.mtu = NTOS_ETH_MTU;
    v->dev.ops = &ops;
    v->dev.priv = v;
    v->dev.link_up = v->has_status ? (rd16(v->devcfg, 6) & 1) : 1;
    v->dev.speed_mbps = 10000;

    if ((r = irq_register(pd, vnet_irq, v))) { kprintf("virtio-net: no interrupt (%d)\n", r); wr8(c, 0x14, ST_FAILED); vnet_release(v, pd, bars); return r; }
    if (has_msix) {
        wr16(c, 0x10, 0);                                     /* config changes -> vector 0 */
        for (int q = 0; q < 2; q++) { wr16(c, 0x16, (uint16_t)q); wr16(c, 0x1A, 0); }
        wr16(c, 0x16, 0);
        if (rd16(c, 0x10) == 0xFFFF || rd16(c, 0x1A) == 0xFFFF) { wr8(c, 0x14, ST_FAILED); irq_unregister(pd); vnet_release(v, pd, bars); return -NTOS_EIO; }
    }
    for (int q = 0; q < 2; q++) { wr16(c, 0x16, (uint16_t)q); wr16(c, 0x1C, 1); }   /* queue_enable */
    wr8(c, 0x14, ST_ACK | ST_DRIVER | ST_FEATURES_OK | ST_DRIVER_OK);
    vq_notify(&v->rxq, 0);
    pd->driver_data = v;
    r = netdev_register(&v->dev);
    if (r) { irq_unregister(pd); pd->driver_data = 0; vnet_release(v, pd, bars); }
    return r;
}

static const struct ntos_pci_id vnet_ids[] = { { 0x1AF4, 0x1041, 0, 0, 0, 0 }, { 0x1AF4, 0x1000, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } };
static const struct ntos_driver vnet_driver = { "virtio-net", vnet_ids, vnet_probe, 0 };
NTOS_DRIVER(vnet_driver);
