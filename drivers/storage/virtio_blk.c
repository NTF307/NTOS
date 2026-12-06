/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* virtio-blk over PCI, modern (virtio 1.0 capabilities) and legacy/transitional (I/O-port BAR 0). One split virtqueue,
 * one request in flight (blk.c serialises), data through a 64 KiB bounce buffer. 512-byte sectors; flush when
 * the device has it; read-only when the device says so. Registers "vblkN".
 * Completion: a modern device raises an interrupt (MSI-X, MSI or INTx, whichever irq_register finds) and the requesting thread sleeps
 * until then; with interrupts off (panic dump), before the scheduler, if irq_register fails, with "blkpoll" on the command line, or if
 * the interrupt turns out not to arrive, the used ring is polled instead. Legacy (I/O-port) devices work the same way: INTx
 * (the ISR status byte at port +19 is read to acknowledge) or MSI-X with the queue vector set in the legacy header.
 * Logical sectors larger than 512 bytes (modern devices, VIRTIO_BLK_F_BLK_SIZE: QEMU logical_block_size=4096) are served by whole-block
 * transfers: reads copy the wanted part out, writes that do not cover whole blocks read the block first (read-modify-write). */
#include <ntos/driver.h>
#include <string.h>
#include "../../kernel/kernel.h"
#include "../../kernel/blk.h"

#define BOUNCE  (64 * 1024)
#define HDR_OFF BOUNCE                  /* request header (16 bytes) and status byte live after the data */
#define ST_OFF  (BOUNCE + 16)

#define S_ACK 1
#define S_DRIVER 2
#define S_DRIVER_OK 4
#define S_FEATURES_OK 8
#define S_FAILED 0x80
#define F_RO    (1u << 5)
#define F_BLK_SIZE (1u << 6)
#define F_FLUSH (1u << 9)

#define T_IN 0
#define T_OUT 1
#define T_FLUSH 4

struct vblk {
    struct blkdev blk;
    int legacy;
    uint16_t io;                        /* legacy: I/O port base (ISR status at +19) */
    volatile uint8_t *common;           /* modern */
    volatile uint16_t *notify;
    uint16_t qs;
    uint8_t *qmem; paddr_t qphys;
    volatile uint8_t *desc, *avail, *used;
    uint16_t avail_idx, used_seen;
    uint8_t *buf; paddr_t buf_p;
    int flush_ok;
    uint32_t ssz;                       /* logical block size in 512-byte sectors (1 = 512 bytes) */
    volatile uint8_t *isr;              /* modern: ISR status (read to acknowledge INTx) */
    struct waitq wq;                    /* the requester sleeps here; the interrupt handler wakes it */
    volatile uint8_t irq;               /* completion interrupts in use */
    volatile uint32_t irqs;             /* interrupts taken */
};

static struct vblk devs[4];
static int ndevs;

static inline uint8_t  rd8(volatile uint8_t *b, uint32_t o) { return *(volatile uint8_t *)(b + o); }
static inline uint16_t rd16(volatile uint8_t *b, uint32_t o) { return *(volatile uint16_t *)(b + o); }
static inline void wr8(volatile uint8_t *b, uint32_t o, uint8_t v) { *(volatile uint8_t *)(b + o) = v; }
static inline void wr16(volatile uint8_t *b, uint32_t o, uint16_t v) { *(volatile uint16_t *)(b + o) = v; }
static inline void wr32(volatile uint8_t *b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; }
static inline void wr64(volatile uint8_t *b, uint32_t o, uint64_t v) { wr32(b, o, (uint32_t)v); wr32(b, o + 4, (uint32_t)(v >> 32)); }

static void desc_set(struct vblk *v, int i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next)
{
    volatile uint8_t *d = v->desc + 16 * i;
    wr64(d, 0, addr); wr32(d, 8, len); wr16(d, 12, flags); wr16(d, 14, next);
}

static void vb_irq(void *ctx)
{
    struct vblk *v = ctx;
    if (v->legacy) (void)inb((uint16_t)(v->io + 19));                 /* INTx: reading the ISR status acknowledges */
    else if (v->isr) (void)rd8(v->isr, 0);
    spin_lock(&v->wq.lock);
    v->irqs++;
    waitq_wake_all(&v->wq);
    spin_unlock(&v->wq.lock);
}

static int can_sleep(void)                                            /* a thread with interrupts on: not the panic dump, not early boot */
{
    uint64_t fl;
    __asm__ volatile("pushfq; popq %0" : "=r"(fl));
    return (fl & 0x200) && cpu_self() && current();
}

/* one request: header, optional data (bounce buffer), status. 0 = ok */
static int request(struct vblk *v, uint32_t type, uint64_t sector, uint32_t bytes)
{
    uint8_t *h = v->buf + HDR_OFF;
    memset(h, 0, 16);
    h[0] = (uint8_t)type;
    for (int i = 0; i < 8; i++) h[8 + i] = (uint8_t)(sector >> (8 * i));
    v->buf[ST_OFF] = 0xFF;
    desc_set(v, 0, v->buf_p + HDR_OFF, 16, 1, bytes ? 1 : 2);
    if (bytes) desc_set(v, 1, v->buf_p, bytes, (uint16_t)(1 | (type == T_IN ? 2 : 0)), 2);
    desc_set(v, 2, v->buf_p + ST_OFF, 1, 2, 0);
    wr16(v->avail, 4 + 2 * (v->avail_idx % v->qs), 0);
    __asm__ volatile("" ::: "memory");
    v->avail_idx++;
    wr16(v->avail, 2, v->avail_idx);
    __asm__ volatile("mfence" ::: "memory");
    if (v->legacy) outw((uint16_t)(v->io + 16), 0); else *v->notify = 0;
    uint64_t t0 = time_ms();
    int sleeper = v->irq && can_sleep();
    while (rd16(v->used, 2) == v->used_seen) {
        if (time_ms() - t0 > 10000) return -1;
        if (!sleeper) { __asm__ volatile("pause"); continue; }
        int timed_out = 0;
        spin_lock(&v->wq.lock);                                       /* the handler wakes under this lock: no lost wake-up */
        if (rd16(v->used, 2) == v->used_seen) timed_out = waitq_wait_timeout(&v->wq, 100);
        spin_unlock(&v->wq.lock);
        if (timed_out && rd16(v->used, 2) != v->used_seen) {          /* the request finished but nobody told us: no interrupts here */
            v->irq = 0;
            kprintf("NTOS: virtio-blk: %s: completion interrupt missing, polling\n", v->blk.name);
        }
    }
    v->used_seen++;
    __asm__ volatile("" ::: "memory");
    return ((volatile uint8_t *)v->buf)[ST_OFF] == 0 ? 0 : -1;
}

static int vb_read(struct blkdev *b, uint64_t lba, uint32_t n, void *buf)
{
    struct vblk *v = b->drv;
    uint8_t *o = buf;
    uint32_t ss = v->ssz ? v->ssz : 1;
    while (n) {
        uint32_t head = (uint32_t)(lba % ss), c = n > BOUNCE / 512 - head ? BOUNCE / 512 - head : n;
        uint32_t span = (head + c + ss - 1) / ss * ss;                    /* whole blocks: <= BOUNCE since ss divides it */
        if (request(v, T_IN, lba - head, span * 512)) return -1;
        memcpy(o, v->buf + (size_t)head * 512, (size_t)c * 512);
        o += (size_t)c * 512; lba += c; n -= c;
    }
    return 0;
}

static int vb_write(struct blkdev *b, uint64_t lba, uint32_t n, const void *buf)
{
    struct vblk *v = b->drv;
    const uint8_t *s = buf;
    uint32_t ss = v->ssz ? v->ssz : 1;
    while (n) {
        uint32_t head = (uint32_t)(lba % ss), c = n > BOUNCE / 512 - head ? BOUNCE / 512 - head : n;
        uint32_t span = (head + c + ss - 1) / ss * ss;
        if (head || (head + c) % ss) {                                    /* partial block at either end: read-modify-write */
            if (request(v, T_IN, lba - head, span * 512)) return -1;
        }
        memcpy(v->buf + (size_t)head * 512, s, (size_t)c * 512);
        if (request(v, T_OUT, lba - head, span * 512)) return -1;
        s += (size_t)c * 512; lba += c; n -= c;
    }
    return 0;
}

static int vb_flush(struct blkdev *b)
{
    struct vblk *v = b->drv;
    return v->flush_ok ? request(v, T_FLUSH, 0, 0) : 0;
}

/* split virtqueue memory for queue size qs */
static int queue_mem(struct vblk *v)
{
    uint16_t qs = v->qs;
    size_t used_off = NTOS_ALIGN_UP(16u * qs + 6 + 2u * qs, 4096);
    size_t total = used_off + 6 + 8u * qs;
    v->qmem = dma_alloc(total, 4096, &v->qphys);
    v->buf = dma_alloc(BOUNCE + 4096, 4096, &v->buf_p);
    if (!v->qmem || !v->buf) return -1;
    memset(v->qmem, 0, total);
    v->desc = v->qmem; v->avail = v->qmem + 16u * qs; v->used = v->qmem + used_off;
    return 0;
}

static int finish(struct vblk *v, uint64_t sectors, uint32_t feat)
{
    if (!sectors) return -1;
    v->flush_ok = !!(feat & F_FLUSH);
    v->blk.nsect = sectors;
    v->blk.ro = !!(feat & F_RO);
    v->blk.drv = v;
    v->blk.read = vb_read; v->blk.write = vb_write; v->blk.flush = vb_flush;
    v->blk.panic_ok = 1;
    v->blk.name[0] = 'v'; v->blk.name[1] = 'b'; v->blk.name[2] = 'l'; v->blk.name[3] = 'k';
    v->blk.name[4] = (char)('0' + ndevs); v->blk.name[5] = 0;
    return blk_register(&v->blk);
}

/* is MSI-X enabled on the device (irq_register chose it)? The legacy header then has two more registers and the device config moves from 20 to 24 */
static int msix_on(struct ntos_pci_dev *pd)
{
    uint8_t ptr = (uint8_t)(pci_read32(pd, 0x34) & 0xFC);
    for (int guard = 0; ptr >= 0x40 && guard < 48; guard++) {
        uint32_t h = pci_read32(pd, ptr);
        if ((uint8_t)h == 0x11) return (h >> 16) & 0x8000 ? 1 : 0;
        ptr = (uint8_t)((h >> 8) & 0xFC);
    }
    return 0;
}

static int probe_legacy(struct ntos_pci_dev *pd, struct vblk *v)
{
    if (!pd->bar_is_io[0] || !pd->bar[0]) return -1;
    uint16_t io = (uint16_t)pd->bar[0];
    v->legacy = 1; v->io = io;
    outb((uint16_t)(io + 18), 0);                                     /* reset */
    outb((uint16_t)(io + 18), S_ACK);
    outb((uint16_t)(io + 18), S_ACK | S_DRIVER);
    uint32_t host = inl(io);
    uint32_t feat = host & (F_RO | F_FLUSH);
    outl((uint16_t)(io + 4), feat);
    outw((uint16_t)(io + 14), 0);                                     /* queue 0 */
    v->qs = inw((uint16_t)(io + 12));
    if (v->qs < 4 || v->qs > 1024) { outb((uint16_t)(io + 18), S_FAILED); return -1; }
    if (queue_mem(v)) return -1;
    uint16_t cfg = 20;                                                /* device config offset: 24 once MSI-X is on */
    if (!cmdline_has("blkpoll") && irq_register(pd, vb_irq, v) == 0) {
        v->irq = 1;
        if (msix_on(pd)) {
            cfg = 24;
            outw((uint16_t)(io + 22), 0);                             /* queue_msix_vector (queue 0 is selected): table entry 0 */
            if (inw((uint16_t)(io + 22)) == 0xFFFF) v->irq = 0;       /* the device could not map it: polled */
        }
    }
    outl((uint16_t)(io + 8), (uint32_t)(v->qphys >> 12));
    outb((uint16_t)(io + 18), S_ACK | S_DRIVER | S_DRIVER_OK);
    uint64_t sectors = (uint64_t)inl((uint16_t)(io + cfg)) | (uint64_t)inl((uint16_t)(io + cfg + 4)) << 32;
    return finish(v, sectors, feat);
}

static int probe_modern(struct ntos_pci_dev *pd, struct vblk *v)
{
    struct { int found; uint8_t bar; uint32_t off, mult; } cap[5];
    memset(cap, 0, sizeof cap);
    uint8_t ptr = (uint8_t)(pci_read32(pd, 0x34) & 0xFC);
    for (int guard = 0; ptr >= 0x40 && guard < 48; guard++) {
        uint32_t h = pci_read32(pd, ptr);
        uint8_t id = (uint8_t)h, next = (uint8_t)((h >> 8) & 0xFC);
        if (id == 0x09) {
            uint8_t type = (uint8_t)(h >> 24);
            if (type >= 1 && type <= 4) {
                cap[type].found = 1;
                cap[type].bar = (uint8_t)pci_read32(pd, ptr + 4);
                cap[type].off = pci_read32(pd, ptr + 8);
                if (type == 2) cap[type].mult = pci_read32(pd, ptr + 16);
            }
        }
        ptr = next;
    }
    if (!cap[1].found || !cap[2].found || !cap[4].found) return -1;
    int want_irq = cap[3].found && !cmdline_has("blkpoll");
    volatile uint8_t *bars[6] = { 0 };
    for (int t = 1; t <= 4; t++) {
        if (!cap[t].found) continue;
        uint8_t b = cap[t].bar;
        if (b > 5 || pd->bar_is_io[b] || !pd->bar[b]) return -1;
        if (!bars[b]) bars[b] = mmio_map(pd->bar[b], pd->bar_size[b]);
        if (!bars[b]) return -1;
    }
    volatile uint8_t *c = bars[cap[1].bar] + cap[1].off;
    if (want_irq) v->isr = bars[cap[3].bar] + cap[3].off;
    volatile uint8_t *notify_base = bars[cap[2].bar] + cap[2].off;
    volatile uint8_t *devcfg = bars[cap[4].bar] + cap[4].off;
    v->common = c;
    wr8(c, 0x14, 0);                                                  /* reset */
    for (int i = 0; i < 100 && rd8(c, 0x14); i++) sleep_ms(1);
    wr8(c, 0x14, S_ACK);
    wr8(c, 0x14, S_ACK | S_DRIVER);
    wr32(c, 0x00, 0);
    uint32_t lo = *(volatile uint32_t *)(c + 4);
    wr32(c, 0x00, 1);
    uint32_t hi = *(volatile uint32_t *)(c + 4);
    if (!(hi & 1)) { wr8(c, 0x14, S_FAILED); return -1; }
    uint32_t feat = lo & (F_RO | F_FLUSH | F_BLK_SIZE);
    wr32(c, 0x08, 0); wr32(c, 0x0C, feat);
    wr32(c, 0x08, 1); wr32(c, 0x0C, 1);                               /* VERSION_1 */
    wr8(c, 0x14, S_ACK | S_DRIVER | S_FEATURES_OK);
    if (!(rd8(c, 0x14) & S_FEATURES_OK)) { wr8(c, 0x14, S_FAILED); return -1; }
    wr16(c, 0x16, 0);                                                 /* queue 0 */
    uint16_t max = rd16(c, 0x18);
    if (max < 4) { wr8(c, 0x14, S_FAILED); return -1; }
    v->qs = max > 64 ? 64 : max;
    if (queue_mem(v)) return -1;
    wr16(c, 0x18, v->qs);
    wr64(c, 0x20, v->qphys); wr64(c, 0x28, v->qphys + 16u * v->qs);
    wr64(c, 0x30, v->qphys + (size_t)(v->used - v->qmem));
    v->notify = (volatile uint16_t *)(notify_base + (uint32_t)rd16(c, 0x1E) * cap[2].mult);
    if (want_irq && irq_register(pd, vb_irq, v) == 0) {
        wr16(c, 0x1A, 0);                                             /* queue_msix_vector: table entry 0 (ignored when the device is on INTx/MSI) */
        v->irq = 1;
    }
    wr16(c, 0x1C, 1);                                                 /* queue_enable */
    wr8(c, 0x14, S_ACK | S_DRIVER | S_FEATURES_OK | S_DRIVER_OK);
    uint64_t sectors = *(volatile uint32_t *)devcfg | (uint64_t)*(volatile uint32_t *)(devcfg + 4) << 32;
    if (feat & F_BLK_SIZE) {                                          /* config: blk_size at offset 20 */
        uint32_t bs = *(volatile uint32_t *)(devcfg + 20);
        if (bs >= 512 && bs <= BOUNCE && !(bs & (bs - 1))) v->ssz = bs / 512;
        else if (bs != 0 && bs != 512) { wr8(c, 0x14, S_FAILED); kprintf("NTOS: virtio-blk: logical block size %u not supported\n", bs); return -1; }
    }
    if (v->ssz > 1) sectors &= ~(uint64_t)(v->ssz - 1);
    return finish(v, sectors, feat);
}

static int vb_probe(struct ntos_pci_dev *pd)
{
    if (ndevs >= 4) return -1;
    struct vblk *v = &devs[ndevs];
    memset(v, 0, sizeof *v);
    v->wq = (struct waitq)WAITQ_INIT;
    pci_enable_bus_master(pd);
    pci_write32(pd, 4, pci_read32(pd, 4) | 0x7);                      /* I/O + memory space + bus master */
    int r = pd->device == 0x1042 ? probe_modern(pd, v) : (probe_modern(pd, v) == 0 ? 0 : probe_legacy(pd, v));
    if (r) return -1;
    ndevs++;
    kprintf("NTOS: virtio-blk: %s completes by %s, %u-byte logical blocks\n", v->blk.name, v->irq ? "interrupt" : "polling", (v->ssz ? v->ssz : 1) * 512);
    return 0;
}

static const struct ntos_pci_id vb_ids[] = { { 0x1AF4, 0x1042, 0, 0, 0, 0 }, { 0x1AF4, 0x1001, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } };
static const struct ntos_driver vb_driver = { "virtio-blk", vb_ids, vb_probe, 0 };
NTOS_DRIVER(vb_driver);
