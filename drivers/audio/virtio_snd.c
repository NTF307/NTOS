/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* virtio-sound (PCI 1AF4:1059: QEMU/KVM -device virtio-sound-pci), virtio 1.0, playback only. The first output
 * stream is set to 48 kHz s16 stereo. The tx queue holds NBUF periods; each is a 3-descriptor chain (xfer header,
 * PCM, status). The device hands a period back once it has played it; the interrupt queues deferred work that
 * refills those periods through audiodev_fill() and queues them again. Control requests are polled.
 * Numbers are the ones in the virtio 1.2 specification, section 5.14. */
#include <ntos/driver.h>
#include <ntos/audio.h>
#include <string.h>

#define S_ACK 1
#define S_DRIVER 2
#define S_DRIVER_OK 4
#define S_FEATURES_OK 8
#define S_FAILED 0x80

enum { R_PCM_INFO = 0x0100, R_PCM_SET_PARAMS, R_PCM_PREPARE, R_PCM_RELEASE, R_PCM_START, R_PCM_STOP, S_OK = 0x8000 };
#define FMT_S16    5
#define RATE_48000 7
#define DIR_OUTPUT 0

#define NBUF       8
#define BUF_FRAMES 512
#define BUF_BYTES  (BUF_FRAMES * 4)
#define CQS        8
#define TQS        32                    /* >= 3 * NBUF */

struct vq { uint16_t size; uint8_t *mem; paddr_t phys; volatile uint8_t *desc, *avail, *used; uint16_t avail_idx, used_seen; volatile uint16_t *notify; };

struct vsnd {
    struct ntos_pci_dev *pci;
    volatile uint8_t *common, *isr;
    struct vq cq, tq;
    uint8_t *cmd; paddr_t cmd_p;         /* control request at 0, response at 512 */
    uint8_t *pcm; paddr_t pcm_p;         /* NBUF periods, then per period: 4-byte xfer header + 8-byte status */
    uint32_t stream;
    struct ntos_audiodev dev;
    volatile int running, work_pending;
};

static struct vsnd vs0;

static void wr8(volatile uint8_t *b, uint32_t o, uint8_t v) { *(volatile uint8_t *)(b + o) = v; }
static void wr16(volatile uint8_t *b, uint32_t o, uint16_t v) { *(volatile uint16_t *)(b + o) = v; }
static void wr32(volatile uint8_t *b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; }
static void wr64(volatile uint8_t *b, uint32_t o, uint64_t v) { wr32(b, o, (uint32_t)v); wr32(b, o + 4, (uint32_t)(v >> 32)); }
static uint8_t rd8(volatile uint8_t *b, uint32_t o) { return *(volatile uint8_t *)(b + o); }
static uint16_t rd16(volatile uint8_t *b, uint32_t o) { return *(volatile uint16_t *)(b + o); }
static uint32_t rd32(volatile uint8_t *b, uint32_t o) { return *(volatile uint32_t *)(b + o); }

static void desc_set(struct vq *q, int i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next)
{
    volatile uint8_t *d = q->desc + 16 * i;
    wr64(d, 0, addr); wr32(d, 8, len); wr16(d, 12, flags); wr16(d, 14, next);
}

static void vq_push(struct vq *q, uint16_t head)
{
    wr16(q->avail, 4 + 2 * (q->avail_idx % q->size), head);
    __asm__ volatile("" ::: "memory");
    q->avail_idx++;
    wr16(q->avail, 2, q->avail_idx);
    __asm__ volatile("mfence" ::: "memory");
    *q->notify = 0;
}

static int vq_setup(struct vsnd *v, volatile uint8_t *notify_base, uint32_t mult, uint16_t idx, struct vq *q, uint16_t want)
{
    volatile uint8_t *c = v->common;
    wr16(c, 0x16, idx);
    uint16_t max = rd16(c, 0x18);
    if (max < want) return -1;
    q->size = want;
    size_t used_off = NTOS_ALIGN_UP(16u * want + 6 + 2u * want, 4096), total = used_off + 6 + 8u * want;
    q->mem = dma_alloc(total, 4096, &q->phys);
    if (!q->mem) return -1;
    q->desc = q->mem; q->avail = q->mem + 16u * want; q->used = q->mem + used_off;
    wr16(c, 0x18, want);
    wr16(c, 0x1A, 0);                                                 /* MSI-X table entry 0 (ignored without MSI-X) */
    wr64(c, 0x20, q->phys); wr64(c, 0x28, q->phys + 16u * want); wr64(c, 0x30, q->phys + used_off);
    q->notify = (volatile uint16_t *)(notify_base + (uint32_t)rd16(c, 0x1E) * mult);
    wr16(c, 0x1C, 1);
    return 0;
}

/* one control request: req[0..len) out, a response of resp_len bytes back; the response's status code */
static uint32_t ctl(struct vsnd *v, size_t len, size_t resp_len)
{
    struct vq *q = &v->cq;
    memset(v->cmd + 512, 0, resp_len);
    desc_set(q, 0, v->cmd_p, (uint32_t)len, 1, 1);
    desc_set(q, 1, v->cmd_p + 512, (uint32_t)resp_len, 2, 0);
    vq_push(q, 0);
    uint64_t t0 = time_ms();
    while (rd16(q->used, 2) == q->used_seen) {
        if (time_ms() - t0 > 1000) return 0;
        __asm__ volatile("pause");
    }
    q->used_seen++;
    __asm__ volatile("" ::: "memory");
    return *(volatile uint32_t *)(v->cmd + 512);
}

static uint32_t ctl_stream(struct vsnd *v, uint32_t code)
{
    uint32_t *r = (uint32_t *)v->cmd;
    r[0] = code; r[1] = v->stream;
    return ctl(v, 8, 4);
}

static uint8_t *period(struct vsnd *v, int i) { return v->pcm + (size_t)i * BUF_BYTES; }
static uint8_t *extra(struct vsnd *v, int i) { return v->pcm + NBUF * BUF_BYTES + (size_t)i * 16; }

static void queue_period(struct vsnd *v, int i)
{
    struct vq *q = &v->tq;
    paddr_t xp = v->pcm_p + NBUF * BUF_BYTES + (size_t)i * 16;
    *(uint32_t *)extra(v, i) = v->stream;
    desc_set(q, 3 * i, xp, 4, 1, (uint16_t)(3 * i + 1));
    desc_set(q, 3 * i + 1, v->pcm_p + (size_t)i * BUF_BYTES, BUF_BYTES, 1, (uint16_t)(3 * i + 2));
    desc_set(q, 3 * i + 2, xp + 8, 8, 2, 0);
    vq_push(q, (uint16_t)(3 * i));
}

static void vs_service(void *arg)
{
    struct vsnd *v = arg;
    v->work_pending = 0;
    struct vq *q = &v->tq;
    while (rd16(q->used, 2) != q->used_seen) {
        uint32_t id = rd32(q->used, 4 + 8 * (q->used_seen % q->size));
        q->used_seen++;
        int i = (int)(id / 3);
        if (!v->running || i >= NBUF) continue;
        audiodev_fill(&v->dev, (int16_t *)period(v, i), BUF_FRAMES);
        queue_period(v, i);
    }
}

static void vs_irq(void *ctx)
{
    struct vsnd *v = ctx;
    (void)rd8(v->isr, 0);                                             /* reading the ISR status acks INTx */
    if (!v->work_pending) { v->work_pending = 1; work_queue(vs_service, v); }
}

static int vs_start(struct ntos_audiodev *dev)
{
    struct vsnd *v = dev->priv;
    if (v->running) return 0;
    uint32_t *r = (uint32_t *)v->cmd;
    memset(r, 0, 24);
    r[0] = R_PCM_SET_PARAMS; r[1] = v->stream; r[2] = NBUF * BUF_BYTES; r[3] = BUF_BYTES; r[4] = 0;
    uint8_t *b = (uint8_t *)&r[5];
    b[0] = 2; b[1] = FMT_S16; b[2] = RATE_48000;
    if (ctl(v, 24, 4) != S_OK || ctl_stream(v, R_PCM_PREPARE) != S_OK) { kprintf("NTOS: virtio-snd: stream setup failed\n"); return -NTOS_EIO; }
    v->tq.used_seen = rd16(v->tq.used, 2);
    v->running = 1;
    for (int i = 0; i < NBUF; i++) { audiodev_fill(&v->dev, (int16_t *)period(v, i), BUF_FRAMES); queue_period(v, i); }
    if (ctl_stream(v, R_PCM_START) != S_OK) { v->running = 0; return -NTOS_EIO; }
    return 0;
}

static void vs_stop(struct ntos_audiodev *dev)
{
    struct vsnd *v = dev->priv;
    if (!v->running) return;
    v->running = 0;
    ctl_stream(v, R_PCM_STOP);
    ctl_stream(v, R_PCM_RELEASE);                                     /* the device returns every queued period */
    uint64_t t0 = time_ms();
    while (rd16(v->tq.used, 2) != v->tq.avail_idx && time_ms() - t0 < 200) sleep_ms(1);
    v->tq.used_seen = rd16(v->tq.used, 2);
}

static void vs_set_volume(struct ntos_audiodev *dev, uint8_t percent) { (void)dev; (void)percent; }   /* the mixer scales */

static const struct ntos_audiodev_ops vs_ops = { vs_start, vs_stop, vs_set_volume, 0, 0 };

static int vs_probe(struct ntos_pci_dev *pd)
{
    struct vsnd *v = &vs0;
    if (v->pci) return -NTOS_ENOENT;
    struct { int found; uint8_t bar; uint32_t off, mult; } cap[5];
    memset(cap, 0, sizeof cap);
    pci_enable_bus_master(pd);
    pci_write32(pd, 4, pci_read32(pd, 4) | 0x6);
    uint8_t ptr = (uint8_t)(pci_read32(pd, 0x34) & 0xFC);
    for (int guard = 0; ptr >= 0x40 && guard < 48; guard++) {
        uint32_t h = pci_read32(pd, ptr);
        uint8_t id = (uint8_t)h, next = (uint8_t)((h >> 8) & 0xFC), type = (uint8_t)(h >> 24);
        if (id == 0x09 && type >= 1 && type <= 4) {
            cap[type].found = 1;
            cap[type].bar = (uint8_t)pci_read32(pd, ptr + 4);
            cap[type].off = pci_read32(pd, ptr + 8);
            if (type == 2) cap[type].mult = pci_read32(pd, ptr + 16);
        }
        ptr = next;
    }
    if (!cap[1].found || !cap[2].found || !cap[3].found || !cap[4].found) return -NTOS_ENOENT;
    volatile uint8_t *bars[6] = { 0 };
    for (int t = 1; t <= 4; t++) {
        uint8_t b = cap[t].bar;
        if (b > 5 || pd->bar_is_io[b] || !pd->bar[b]) return -NTOS_ENOENT;
        if (!bars[b]) bars[b] = mmio_map(pd->bar[b], pd->bar_size[b]);
        if (!bars[b]) return -NTOS_ENOMEM;
    }
    volatile uint8_t *c = bars[cap[1].bar] + cap[1].off, *devcfg = bars[cap[4].bar] + cap[4].off;
    volatile uint8_t *notify_base = bars[cap[2].bar] + cap[2].off;
    v->common = c; v->isr = bars[cap[3].bar] + cap[3].off;
    wr8(c, 0x14, 0);
    for (int i = 0; i < 100 && rd8(c, 0x14); i++) sleep_ms(1);
    wr8(c, 0x14, S_ACK);
    wr8(c, 0x14, S_ACK | S_DRIVER);
    wr32(c, 0x00, 1);
    if (!(rd32(c, 0x04) & 1)) { wr8(c, 0x14, S_FAILED); return -NTOS_ENOENT; }
    wr32(c, 0x08, 0); wr32(c, 0x0C, 0);
    wr32(c, 0x08, 1); wr32(c, 0x0C, 1);                               /* VERSION_1 */
    wr8(c, 0x14, S_ACK | S_DRIVER | S_FEATURES_OK);
    if (!(rd8(c, 0x14) & S_FEATURES_OK)) { wr8(c, 0x14, S_FAILED); return -NTOS_ENOENT; }
    v->pci = pd;
    if (irq_register(pd, vs_irq, v)) kprintf("NTOS: virtio-snd: no interrupt available\n");
    wr16(c, 0x10, 0xFFFF);                                            /* no config-change interrupts */
    v->cmd = dma_alloc(4096, 4096, &v->cmd_p);
    v->pcm = dma_alloc(NBUF * BUF_BYTES + NBUF * 16, 4096, &v->pcm_p);
    if (!v->cmd || !v->pcm || vq_setup(v, notify_base, cap[2].mult, 0, &v->cq, CQS) ||
        vq_setup(v, notify_base, cap[2].mult, 2, &v->tq, TQS)) { wr8(c, 0x14, S_FAILED); v->pci = 0; return -NTOS_ENOMEM; }
    wr8(c, 0x14, S_ACK | S_DRIVER | S_FEATURES_OK | S_DRIVER_OK);
    uint32_t streams = rd32(devcfg, 4), found = 0;
    if (streams > 16) streams = 16;
    uint32_t *r = (uint32_t *)v->cmd;
    r[0] = R_PCM_INFO; r[1] = 0; r[2] = streams; r[3] = 32;
    if (!streams || ctl(v, 16, 4 + 32 * streams) != S_OK) { kprintf("NTOS: virtio-snd: no stream information\n"); v->pci = 0; return -NTOS_EIO; }
    for (uint32_t i = 0; i < streams && !found; i++) {
        const uint8_t *info = v->cmd + 512 + 4 + 32 * i;               /* hda_fn_nid, features, formats, rates, direction */
        uint64_t formats = *(const uint64_t *)(info + 8), rates = *(const uint64_t *)(info + 16);
        if (info[24] == DIR_OUTPUT && (formats >> FMT_S16 & 1) && (rates >> RATE_48000 & 1) && info[25] <= 2 && info[26] >= 2) {
            v->stream = i; found = 1;
        }
    }
    if (!found) { kprintf("NTOS: virtio-snd: no 48 kHz s16 stereo output stream\n"); v->pci = 0; return -NTOS_ENOENT; }
    strcpy(v->dev.name, "virtio-snd");
    v->dev.ops = &vs_ops;
    v->dev.priv = v;
    v->dev.period_frames = BUF_FRAMES;
    pd->driver_data = v;
    kprintf("NTOS: virtio-snd: output stream %u of %u, 48000 Hz s16 stereo\n", v->stream, streams);
    return audiodev_register(&v->dev);
}

static const struct ntos_pci_id vs_ids[] = { { 0x1AF4, 0x1059, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } };
static const struct ntos_driver vs_driver = { "virtio-snd", vs_ids, vs_probe, 0 };
NTOS_DRIVER(vs_driver);
