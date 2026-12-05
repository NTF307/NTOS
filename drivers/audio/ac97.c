/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Intel AC'97 (ICH/ICH0 82801AA..., QEMU `-device AC97`). Mixer registers (NAM) and bus-master registers (NABM) are
 * I/O ports. PCM-out runs a 32-entry buffer descriptor list that cycles over 8 buffers of 512 frames (48 kHz s16
 * stereo); the last-valid index is kept 7 buffers ahead of the current one. The buffer-completion interrupt only
 * queues deferred work, which refills the buffers the hardware has finished through audiodev_fill(). */
#include <ntos/driver.h>
#include <ntos/audio.h>
#include <string.h>

/* NAM (mixer) */
#define M_RESET   0x00
#define M_MASTER  0x02
#define M_PCMOUT  0x18
#define M_EXTID   0x28
#define M_EXTCTL  0x2A
#define M_PCMRATE 0x2C
/* NABM, PCM out box */
#define B_BDBAR   0x10
#define B_CIV     0x14
#define B_LVI     0x15
#define B_SR      0x16
#define B_PICB    0x18
#define B_CR      0x1B
#define B_GLOBCNT 0x2C
#define B_GLOBSTA 0x30

#define NBUF      8
#define NBDL      32
#define BUF_FRAMES 512
#define BUF_BYTES (BUF_FRAMES * 4)

struct ac97 {
    struct ntos_pci_dev *pci;
    uint16_t nam, nabm;
    struct ntos_audiodev dev;
    int16_t *pcm; paddr_t pcm_phys;
    uint32_t *bdl; paddr_t bdl_phys;
    uint32_t fill_next;
    volatile int running, work_pending;
};

static struct ac97 ac0;

static void ac_service(void *arg)
{
    struct ac97 *a = arg;
    a->work_pending = 0;
    if (!a->running) return;
    uint32_t civ = inb(a->nabm + B_CIV) % NBUF;
    while (a->fill_next != civ) {
        audiodev_fill(&a->dev, a->pcm + (size_t)a->fill_next * BUF_FRAMES * 2, BUF_FRAMES);
        a->fill_next = (a->fill_next + 1) % NBUF;
    }
    outb(a->nabm + B_LVI, (uint8_t)((inb(a->nabm + B_CIV) + NBUF - 1) % NBDL));
}

static void ac_irq(void *ctx)
{
    struct ac97 *a = ctx;
    uint16_t sr = inw(a->nabm + B_SR);
    if (!(sr & 0x1C)) return;
    outw(a->nabm + B_SR, sr & 0x1C);
    if (a->running && !a->work_pending) { a->work_pending = 1; work_queue(ac_service, a); }
}

static int ac_start(struct ntos_audiodev *dev)
{
    struct ac97 *a = dev->priv;
    if (a->running) return 0;
    outb(a->nabm + B_CR, 0x02);                                          /* reset the box */
    for (int i = 0; i < 1000 && (inb(a->nabm + B_CR) & 0x02); i++) udelay(10);
    for (uint32_t i = 0; i < NBUF; i++) audiodev_fill(&a->dev, a->pcm + (size_t)i * BUF_FRAMES * 2, BUF_FRAMES);
    a->fill_next = 0;
    outl(a->nabm + B_BDBAR, (uint32_t)a->bdl_phys);
    outb(a->nabm + B_LVI, NBUF - 1);
    outw(a->nabm + B_SR, 0x1C);
    a->running = 1;
    outb(a->nabm + B_CR, 0x01 | 0x08 | 0x10);                            /* run, IOC interrupt, FIFO error interrupt */
    return 0;
}

static void ac_stop(struct ntos_audiodev *dev)
{
    struct ac97 *a = dev->priv;
    a->running = 0;
    outb(a->nabm + B_CR, 0);
}

static void ac_set_volume(struct ntos_audiodev *dev, uint8_t percent) { (void)dev; (void)percent; }   /* the mixer scales */

static const struct ntos_audiodev_ops ac_ops = { ac_start, ac_stop, ac_set_volume, 0, 0 };

static int ac_probe(struct ntos_pci_dev *pd)
{
    struct ac97 *a = &ac0;
    if (a->pci || !pd->bar_is_io[0] || !pd->bar_is_io[1]) return -NTOS_ENOENT;
    a->pci = pd;
    a->nam = (uint16_t)pd->bar[0];
    a->nabm = (uint16_t)pd->bar[1];
    pci_write32(pd, 0x04, (pci_read32(pd, 0x04) & 0xFFFF) | 0x05);       /* I/O space + bus master */
    outl(a->nabm + B_GLOBCNT, 0x02);                                      /* cold reset released, interrupts on */
    for (int i = 0; i < 2000 && !(inl(a->nabm + B_GLOBSTA) & 0x100); i++) udelay(100);   /* primary codec ready */
    if (!(inl(a->nabm + B_GLOBSTA) & 0x100)) { kprintf("NTOS: ac97: codec not ready\n"); a->pci = 0; return -NTOS_EIO; }
    outw(a->nam + M_RESET, 0);
    udelay(1000);
    outw(a->nam + M_MASTER, 0x0000);                                      /* 0 dB, unmuted */
    outw(a->nam + M_PCMOUT, 0x0000);                                      /* PCM out: 0 dB */
    if (inw(a->nam + M_EXTID) & 1) {                                      /* variable rate: pin it at 48 kHz */
        outw(a->nam + M_EXTCTL, inw(a->nam + M_EXTCTL) | 1);
        outw(a->nam + M_PCMRATE, NTOS_AUDIO_RATE);
    }
    a->pcm = dma_alloc(NBUF * BUF_BYTES, 4096, &a->pcm_phys);
    a->bdl = dma_alloc(NBDL * 8, 4096, &a->bdl_phys);
    if (!a->pcm || !a->bdl) { a->pci = 0; return -NTOS_ENOMEM; }
    memset(a->pcm, 0, NBUF * BUF_BYTES);
    for (uint32_t i = 0; i < NBDL; i++) {
        a->bdl[i * 2] = (uint32_t)(a->pcm_phys + (uint64_t)(i % NBUF) * BUF_BYTES);
        a->bdl[i * 2 + 1] = (uint32_t)(BUF_FRAMES * 2) | 0x80000000u;      /* length in samples, IOC */
    }
    strcpy(a->dev.name, "ac97");
    a->dev.ops = &ac_ops;
    a->dev.priv = a;
    a->dev.period_frames = BUF_FRAMES;
    pd->driver_data = a;
    if (irq_register(pd, ac_irq, a)) kprintf("NTOS: ac97: no interrupt available\n");
    kprintf("NTOS: ac97: mixer io 0x%x, bus master io 0x%x, 48000 Hz s16 stereo\n", a->nam, a->nabm);
    return audiodev_register(&a->dev);
}

static const struct ntos_pci_id ac_ids[] = {
    { 0x8086, 0x2415, 0, 0, 0, 0 }, { 0x8086, 0x2425, 0, 0, 0, 0 }, { 0x8086, 0x2445, 0, 0, 0, 0 },
    { 0x8086, 0x2485, 0, 0, 0, 0 }, { 0x8086, 0x24C5, 0, 0, 0, 0 }, { 0x8086, 0x24D5, 0, 0, 0, 0 },
    { 0x8086, 0x266E, 0, 0, 0, 0 }, { 0x8086, 0x27DE, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 },
};
static const struct ntos_driver ac97_driver = { "ac97", ac_ids, ac_probe, 0 };
NTOS_DRIVER(ac97_driver);
