/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NVMe (PCI class 01:08:02) controllers: polled, one admin queue pair and one I/O queue pair of 64 entries, namespace 1,
 * 512-byte logical blocks, or larger ones (4096: QEMU logical_block_size=4096) served by whole-block transfers like virtio-blk (reads copy the wanted
 * part out, writes that do not cover whole blocks read first). Transfers (up to 64 KiB) go through a bounce buffer described
 * by PRP1 + PRP2 (or a PRP list), so callers' buffers need not be physically contiguous. Every wait has a timeout.
 * Serialised by blk.c's mutex.
 * I/O completions raise an interrupt (one vector: MSI-X, MSI or INTx, whichever irq_register finds); the handler reaps the
 * completion and wakes the sleeping requester. The admin queue (set-up only), the panic dump (interrupts off), the time before the
 * scheduler, a failed irq_register, "blkpoll" on the command line and an interrupt that does not arrive all fall back to polling. */
#include <ntos/driver.h>
#include <string.h>
#include "../../kernel/kernel.h"
#include "../../kernel/blk.h"

#define R_CAP    0x00
#define R_VS     0x08
#define R_INTMS  0x0C
#define R_INTMC  0x10
#define R_CC     0x14
#define R_CSTS   0x1C
#define R_AQA    0x24
#define R_ASQ    0x28
#define R_ACQ    0x30
#define CC_EN    1u
#define CSTS_RDY 1u
#define CSTS_CFS 2u

#define QD       64
#define BOUNCE   (64 * 1024)

struct nvme_q {
    uint8_t *sq, *cq;                   /* QD * 64 and QD * 16 bytes */
    paddr_t  sq_p, cq_p;
    uint32_t tail, head, phase;
    volatile uint8_t *db_sq, *db_cq;
    uint16_t qid;
};

struct nvme_ctrl {
    struct blkdev blk;
    volatile uint8_t *regs;
    struct nvme_q adm, io;
    uint8_t *buf;  paddr_t buf_p;       /* bounce buffer */
    uint64_t *prpl; paddr_t prpl_p;     /* PRP list page (entries for pages 2..16) */
    uint16_t cid;
    uint32_t ssz;                       /* logical block size in 512-byte sectors (0 or 1 = 512 bytes) */
    struct waitq wq;                    /* guards the I/O completion hand-off below; the requester sleeps here */
    volatile uint8_t irq;               /* completion interrupts in use */
    volatile uint8_t waiting;           /* an I/O command is in flight and its requester sleeps: the handler may reap it */
    volatile uint8_t done;              /* ... and its completion was reaped */
    volatile int status;
    volatile uint32_t irqs;
};

static struct nvme_ctrl ctrls[2];
static int nctrls;

static uint64_t rd64(volatile uint8_t *r, uint32_t off) { return mmio_read32(r, off) | (uint64_t)mmio_read32(r, off + 4) << 32; }
static void wr64(volatile uint8_t *r, uint32_t off, uint64_t v) { mmio_write32(r, off, (uint32_t)v); mmio_write32(r, off + 4, (uint32_t)(v >> 32)); }

static int wait_rdy(struct nvme_ctrl *c, uint32_t want, uint32_t ms)
{
    uint64_t t0 = time_ms();
    while ((mmio_read32(c->regs, R_CSTS) & CSTS_RDY) != want) {
        if (mmio_read32(c->regs, R_CSTS) & CSTS_CFS) return -1;
        if (time_ms() - t0 > ms) return -1;
    }
    return 0;
}

/* the next completion of q, if there is one (caller serialises: wq.lock for the I/O queue once interrupts are on) */
static int reap(struct nvme_q *q, int *status)
{
    volatile uint32_t *cqe = (volatile uint32_t *)(q->cq + (size_t)q->head * 16);
    uint32_t d3 = cqe[3];
    if (((d3 >> 16) & 1) != q->phase) return 0;
    q->head = (q->head + 1) % QD;
    if (q->head == 0) q->phase ^= 1;
    mmio_write32(q->db_cq, 0, q->head);
    *status = (int)((d3 >> 17) & 0x7FFF);                                   /* status code type + code; 0 = success */
    return 1;
}

static void nvme_irq(void *ctx)
{
    struct nvme_ctrl *c = ctx;
    spin_lock(&c->wq.lock);
    c->irqs++;
    int st;
    if (c->waiting && !c->done && reap(&c->io, &st)) { c->status = st; c->done = 1; waitq_wake_all(&c->wq); }
    spin_unlock(&c->wq.lock);
}

static int can_sleep(void)                                                  /* a thread with interrupts on: not the panic dump, not early boot */
{
    uint64_t fl;
    __asm__ volatile("pushfq; popq %0" : "=r"(fl));
    return (fl & 0x200) && cpu_self() && current();
}

/* an I/O command whose requester sleeps until the completion interrupt (polling slices as a safety net) */
static int wait_irq(struct nvme_ctrl *c, struct nvme_q *q, uint32_t ms)
{
    uint64_t t0 = time_ms();
    for (;;) {
        int st = 0, got = 0, timed_out = 0;
        spin_lock(&c->wq.lock);
        if (c->done) { got = 1; st = c->status; }
        else {
            timed_out = waitq_wait_timeout(&c->wq, 100);
            if (c->done) { got = 1; st = c->status; }
            else if (timed_out && reap(q, &st)) { got = 1; c->irq = 0; }   /* completed without an interrupt */
        }
        if (got) c->waiting = 0;
        spin_unlock(&c->wq.lock);
        if (got) {
            if (!c->irq) kprintf("NTOS: nvme: %s: completion interrupt missing, polling\n", c->blk.name);
            return st;
        }
        if (time_ms() - t0 > ms) { spin_lock(&c->wq.lock); c->waiting = 0; spin_unlock(&c->wq.lock); return -1; }
        if (mmio_read32(c->regs, R_CSTS) & CSTS_CFS) { spin_lock(&c->wq.lock); c->waiting = 0; spin_unlock(&c->wq.lock); return -1; }
    }
}

/* submits one 64-byte command (dw[0..15]) and waits for its completion. 0 = success, else the status field or -1 on timeout */
static int submit(struct nvme_ctrl *c, struct nvme_q *q, const uint32_t *dw, uint32_t ms)
{
    uint32_t *sqe = (uint32_t *)(q->sq + (size_t)q->tail * 64);
    memcpy(sqe, dw, 64);
    uint16_t cid = ++c->cid;
    sqe[0] = (sqe[0] & 0xFFFFu) | (uint32_t)cid << 16;
    __asm__ volatile("" ::: "memory");
    q->tail = (q->tail + 1) % QD;
    if (q == &c->io && c->irq && can_sleep()) {                              /* sleep until the interrupt */
        spin_lock(&c->wq.lock);
        c->done = 0; c->waiting = 1;
        spin_unlock(&c->wq.lock);
        mmio_write32(q->db_sq, 0, q->tail);
        return wait_irq(c, q, ms);
    }
    mmio_write32(q->db_sq, 0, q->tail);
    uint64_t t0 = time_ms();
    for (;;) {
        volatile uint32_t *cqe = (volatile uint32_t *)(q->cq + (size_t)q->head * 16);
        uint32_t d3 = cqe[3];
        if (((d3 >> 16) & 1) == q->phase) {
            q->head = (q->head + 1) % QD;
            if (q->head == 0) q->phase ^= 1;
            mmio_write32(q->db_cq, 0, q->head);
            return (int)((d3 >> 17) & 0x7FFF);                              /* status code type + code; 0 = success */
        }
        if (time_ms() - t0 > ms) return -1;
        if (mmio_read32(c->regs, R_CSTS) & CSTS_CFS) return -1;
    }
}

static int alloc_queue(struct nvme_q *q, uint16_t qid, volatile uint8_t *regs, uint32_t stride)
{
    q->sq = dma_alloc(QD * 64, 4096, &q->sq_p);
    q->cq = dma_alloc(QD * 16, 4096, &q->cq_p);
    if (!q->sq || !q->cq) return -1;
    q->tail = q->head = 0;
    q->phase = 1;
    q->qid = qid;
    q->db_sq = regs + 0x1000 + (uint32_t)(2 * qid) * stride;
    q->db_cq = regs + 0x1000 + (uint32_t)(2 * qid + 1) * stride;
    return 0;
}

/* NVM read/write of n sectors (<= 128, whole device blocks) at 512-byte sector lba from/to the bounce buffer. 0 = ok */
static int rw(struct nvme_ctrl *c, uint64_t lba, uint32_t n, int write)
{
    uint32_t dw[16];
    memset(dw, 0, sizeof dw);
    uint32_t bytes = n * 512, pages = (bytes + 4095) / 4096;
    dw[0] = write ? 0x01 : 0x02;
    dw[1] = 1;                                                              /* NSID */
    dw[6] = (uint32_t)c->buf_p; dw[7] = (uint32_t)(c->buf_p >> 32);          /* PRP1 */
    if (pages == 2) { dw[8] = (uint32_t)(c->buf_p + 4096); dw[9] = (uint32_t)((c->buf_p + 4096) >> 32); }
    else if (pages > 2) {
        for (uint32_t i = 1; i < pages; i++) c->prpl[i - 1] = c->buf_p + (uint64_t)i * 4096;
        dw[8] = (uint32_t)c->prpl_p; dw[9] = (uint32_t)(c->prpl_p >> 32);   /* PRP2: list of pages 2..n */
    }
    uint32_t ss = c->ssz ? c->ssz : 1;
    lba /= ss;
    dw[10] = (uint32_t)lba; dw[11] = (uint32_t)(lba >> 32);
    dw[12] = n / ss - 1;
    return submit(c, &c->io, dw, 8000);
}

static int nvme_read(struct blkdev *b, uint64_t lba, uint32_t n, void *buf)
{
    struct nvme_ctrl *c = b->drv;
    uint8_t *o = buf;
    uint32_t ss = c->ssz ? c->ssz : 1;
    while (n) {
        uint32_t head = (uint32_t)(lba % ss), k = n > BOUNCE / 512 - head ? BOUNCE / 512 - head : n;
        uint32_t span = (head + k + ss - 1) / ss * ss;                    /* whole blocks: <= BOUNCE since ss divides it */
        if (rw(c, lba - head, span, 0)) return -1;
        memcpy(o, c->buf + (size_t)head * 512, (size_t)k * 512);
        o += (size_t)k * 512; lba += k; n -= k;
    }
    return 0;
}

static int nvme_write(struct blkdev *b, uint64_t lba, uint32_t n, const void *buf)
{
    struct nvme_ctrl *c = b->drv;
    const uint8_t *s = buf;
    uint32_t ss = c->ssz ? c->ssz : 1;
    while (n) {
        uint32_t head = (uint32_t)(lba % ss), k = n > BOUNCE / 512 - head ? BOUNCE / 512 - head : n;
        uint32_t span = (head + k + ss - 1) / ss * ss;
        if ((head || (head + k) % ss) && rw(c, lba - head, span, 0)) return -1;      /* partial block at either end: read-modify-write */
        memcpy(c->buf + (size_t)head * 512, s, (size_t)k * 512);
        if (rw(c, lba - head, span, 1)) return -1;
        s += (size_t)k * 512; lba += k; n -= k;
    }
    return 0;
}

static int nvme_flush(struct blkdev *b)
{
    struct nvme_ctrl *c = b->drv;
    uint32_t dw[16];
    memset(dw, 0, sizeof dw);
    dw[0] = 0x00;                                                           /* Flush */
    dw[1] = 1;
    return submit(c, &c->io, dw, 8000) ? -1 : 0;
}

static int setup(struct nvme_ctrl *c, struct ntos_pci_dev *pd)
{
    volatile uint8_t *r = c->regs;
    uint64_t cap = rd64(r, R_CAP);
    uint32_t stride = 4u << ((cap >> 32) & 0xF);
    uint32_t to_ms = (uint32_t)((cap >> 24) & 0xFF) * 500 + 500;
    if (!(cap & (1ull << 37))) { kprintf("NTOS: nvme: no NVM command set\n"); return -1; }
    if (((cap >> 48) & 0xF) > 0) { kprintf("NTOS: nvme: needs 4 KiB pages\n"); return -1; }   /* CAP.MPSMIN > 0 */
    if (!cmdline_has("blkpoll") && irq_register(pd, nvme_irq, c) == 0) c->irq = 1;
    mmio_write32(r, R_INTMS, 0xFFFFFFFFu);
    if (mmio_read32(r, R_CC) & CC_EN) {                                      /* firmware left it running: stop it first */
        mmio_write32(r, R_CC, mmio_read32(r, R_CC) & ~CC_EN);
        if (wait_rdy(c, 0, to_ms)) return -1;
    }
    if (alloc_queue(&c->adm, 0, r, stride) || alloc_queue(&c->io, 1, r, stride)) return -1;
    c->buf = dma_alloc(BOUNCE, 4096, &c->buf_p);
    c->prpl = dma_alloc(4096, 4096, &c->prpl_p);
    paddr_t id_p = 0;
    uint8_t *id = dma_alloc(4096, 4096, &id_p);
    if (!c->buf || !c->prpl || !id) return -1;
    mmio_write32(r, R_AQA, (QD - 1) << 16 | (QD - 1));
    wr64(r, R_ASQ, c->adm.sq_p);
    wr64(r, R_ACQ, c->adm.cq_p);
    mmio_write32(r, R_CC, CC_EN | (6u << 16) | (4u << 20));                  /* NVM command set, 4 KiB pages, 64-byte SQE, 16-byte CQE */
    if (wait_rdy(c, CSTS_RDY, to_ms)) { kprintf("NTOS: nvme: controller did not become ready\n"); return -1; }

    uint32_t dw[16];
    memset(dw, 0, sizeof dw);                                                /* Identify namespace 1 */
    dw[0] = 0x06; dw[1] = 1; dw[6] = (uint32_t)id_p; dw[7] = (uint32_t)(id_p >> 32); dw[10] = 0;
    if (submit(c, &c->adm, dw, 3000)) { kprintf("NTOS: nvme: identify namespace failed\n"); return -1; }
    uint64_t nsze = *(uint64_t *)id;
    uint8_t flbas = id[26] & 0xF;
    uint8_t lbads = id[128 + 4 * flbas + 2];
    if (!nsze) { kprintf("NTOS: nvme: namespace 1 is empty\n"); return -1; }
    if (lbads < 9 || lbads > 15) { kprintf("NTOS: nvme: logical block size %u not supported\n", 1u << lbads); return -1; }   /* 512 .. 32768; BOUNCE is 64 KiB */
    c->ssz = 1u << (lbads - 9);
    c->blk.nsect = nsze * c->ssz;

    memset(dw, 0, sizeof dw);                                                /* Create I/O completion queue 1, then submission queue 1 */
    dw[0] = 0x05; dw[6] = (uint32_t)c->io.cq_p; dw[7] = (uint32_t)(c->io.cq_p >> 32);
    dw[10] = (QD - 1) << 16 | 1; dw[11] = c->irq ? 3 : 1;                    /* physically contiguous; interrupts enabled (vector 0) when irq_register worked */
    if (submit(c, &c->adm, dw, 3000)) { kprintf("NTOS: nvme: create CQ failed\n"); return -1; }
    memset(dw, 0, sizeof dw);
    dw[0] = 0x01; dw[6] = (uint32_t)c->io.sq_p; dw[7] = (uint32_t)(c->io.sq_p >> 32);
    dw[10] = (QD - 1) << 16 | 1; dw[11] = 1u << 16 | 1;                      /* CQID 1, physically contiguous */
    if (submit(c, &c->adm, dw, 3000)) { kprintf("NTOS: nvme: create SQ failed\n"); return -1; }
    if (c->irq) mmio_write32(r, R_INTMC, 1);                                 /* pin / MSI based vectors are unmasked now (unused with MSI-X) */
    return 0;
}

static int nvme_probe(struct ntos_pci_dev *pd)
{
    if (pd->bar_is_io[0] || !pd->bar[0] || nctrls >= 2) return -1;
    pci_enable_bus_master(pd);
    pci_write32(pd, 4, pci_read32(pd, 4) | 0x6);
    struct nvme_ctrl *c = &ctrls[nctrls];
    memset(c, 0, sizeof *c);
    c->wq = (struct waitq)WAITQ_INIT;
    c->regs = mmio_map(pd->bar[0], pd->bar_size[0] >= 0x2000 ? pd->bar_size[0] : 0x4000);
    if (!c->regs) return -1;
    if (setup(c, pd)) return -1;
    c->blk.drv = c;
    c->blk.read = nvme_read; c->blk.write = nvme_write; c->blk.flush = nvme_flush;
    c->blk.panic_ok = 1;
    c->blk.name[0] = 'n'; c->blk.name[1] = 'v'; c->blk.name[2] = 'm'; c->blk.name[3] = 'e';
    c->blk.name[4] = (char)('0' + nctrls); c->blk.name[5] = 0;
    if (blk_register(&c->blk)) return -1;
    kprintf("NTOS: nvme: %s completes by %s, %u-byte logical blocks\n", c->blk.name, c->irq ? "interrupt" : "polling", (c->ssz ? c->ssz : 1) * 512);
    nctrls++;
    return 0;
}

static const struct ntos_pci_id nvme_ids[] = { { NTOS_PCI_ANY, NTOS_PCI_ANY, 0x01, 0x08, 0x02, 1 }, { 0, 0, 0, 0, 0, 0 } };
static const struct ntos_driver nvme_driver = { "nvme", nvme_ids, nvme_probe, 0 };
NTOS_DRIVER(nvme_driver);
