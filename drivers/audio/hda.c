/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Intel High Definition Audio (QEMU intel-hda + hda-duplex/hda-output/hda-micro; ICH6+ and most PC chipsets).
 * Controller reset, CORB/RIRB verb transport, codec widget discovery, a pin -> DAC output path (line-out, headphone,
 * then speaker), one output stream descriptor with a 4-entry BDL, 48 kHz s16le stereo. The stream-completion
 * interrupt (MSI or INTx, whichever irq_register gives) only queues deferred work; the work refills the periods the
 * hardware has finished through audiodev_fill(). Everything the codec needs is discovered in probe() with udelay(),
 * so nothing sleeps there. */
#include <ntos/driver.h>
#include <ntos/audio.h>
#include <string.h>

/* controller registers */
#define GCAP      0x00
#define GCTL      0x08
#define STATESTS  0x0E
#define INTCTL    0x20
#define INTSTS    0x24
#define CORBLBASE 0x40
#define CORBUBASE 0x44
#define CORBWP    0x48
#define CORBRP    0x4A
#define CORBCTL   0x4C
#define CORBSIZE  0x4E
#define RIRBLBASE 0x50
#define RIRBUBASE 0x54
#define RIRBWP    0x58
#define RIRBCTL   0x5C
#define RIRBSTS   0x5D
#define RIRBSIZE  0x5E
/* stream descriptor (offsets from its base) */
#define SD_CTL    0x00
#define SD_STS    0x03
#define SD_LPIB   0x04
#define SD_CBL    0x08
#define SD_LVI    0x0C
#define SD_FMT    0x12
#define SD_BDPL   0x18
#define SD_BDPU   0x1C

#define NPER      4
#define PER_FRAMES 512
#define PER_BYTES (PER_FRAMES * 4)
#define FMT_48K_S16_STEREO 0x0011
#define STREAM_TAG 1
#define CAP_TAG    2
#define MAXW      128

struct widget { uint8_t type, nconn; uint32_t caps, pincfg, pincaps; uint8_t conn[16]; };

struct hda {
    struct ntos_pci_dev *pci;
    volatile uint8_t *mmio;
    struct ntos_audiodev dev;
    int cad, afg, nsd_in, sdoff;
    uint32_t *corb; uint64_t *rirb; uint16_t corb_n, rirb_n, corb_wp, rirb_rp;
    struct widget w[MAXW];
    int path[8], path_sel[8], path_len, dac, pin;
    int ipath[8], ipath_sel[8], ipath_len, adc, ipin;      /* input (microphone) path: ADC .. pin; ipath_len 0 = no mic */
    int16_t *cpcm; paddr_t cpcm_phys;
    uint32_t *cbdl; paddr_t cbdl_phys;
    uint32_t cap_next;
    volatile int crunning, cwork_pending;
    uint32_t afg_ampout, afg_ampin;
    int16_t *pcm; paddr_t pcm_phys;
    uint32_t *bdl; paddr_t bdl_phys;
    uint32_t fill_next;
    volatile int running, work_pending;
    paddr_t corb_phys, rirb_phys;
};

static struct hda hda0;

static inline uint8_t  r8(struct hda *h, uint32_t o)  { return *(volatile uint8_t *)(h->mmio + o); }
static inline uint16_t r16(struct hda *h, uint32_t o) { return *(volatile uint16_t *)(h->mmio + o); }
static inline uint32_t r32(struct hda *h, uint32_t o) { return *(volatile uint32_t *)(h->mmio + o); }
static inline void w8(struct hda *h, uint32_t o, uint8_t v)   { *(volatile uint8_t *)(h->mmio + o) = v; }
static inline void w16(struct hda *h, uint32_t o, uint16_t v) { *(volatile uint16_t *)(h->mmio + o) = v; }
static inline void w32(struct hda *h, uint32_t o, uint32_t v) { *(volatile uint32_t *)(h->mmio + o) = v; }

/* ---- verb transport ---------------------------------------------------------------------------------------- */
static int verb(struct hda *h, int nid, uint32_t v, uint32_t *resp)
{
    uint32_t cmd = ((uint32_t)h->cad << 28) | ((uint32_t)nid << 20) | (v & 0xFFFFF);
    h->corb_wp = (uint16_t)((h->corb_wp + 1) % h->corb_n);
    h->corb[h->corb_wp] = cmd;
    w16(h, CORBWP, h->corb_wp);
    for (int i = 0; i < 2000; i++) {                                    /* up to ~20 ms */
        uint16_t wp = r16(h, RIRBWP) & 0xFF;
        if (wp != h->rirb_rp) {
            h->rirb_rp = (uint16_t)((h->rirb_rp + 1) % h->rirb_n);
            uint64_t e = h->rirb[h->rirb_rp];
            if (resp) *resp = (uint32_t)e;
            w8(h, RIRBSTS, 0x05);
            return 0;
        }
        udelay(10);
    }
    return -NTOS_ETIMEDOUT;
}

static uint32_t param(struct hda *h, int nid, int p)
{
    uint32_t r = 0;
    if (verb(h, nid, 0xF0000 | (uint32_t)p, &r)) return 0;
    return r;
}

static uint32_t get(struct hda *h, int nid, uint32_t v)
{
    uint32_t r = 0;
    if (verb(h, nid, v, &r)) return 0;
    return r;
}

static void set(struct hda *h, int nid, uint32_t v) { verb(h, nid, v, 0); }

static int ctl_reset(struct hda *h)
{
    w32(h, GCTL, r32(h, GCTL) & ~1u);
    for (int i = 0; i < 1000 && (r32(h, GCTL) & 1); i++) udelay(10);
    udelay(200);
    w32(h, GCTL, r32(h, GCTL) | 1);
    for (int i = 0; i < 2000 && !(r32(h, GCTL) & 1); i++) udelay(10);
    if (!(r32(h, GCTL) & 1)) return -NTOS_EIO;
    udelay(1000);                                                       /* codecs announce themselves within ~521 us */
    return 0;
}

static int rings_init(struct hda *h)
{
    w8(h, CORBCTL, 0);
    w8(h, RIRBCTL, 0);
    uint8_t cs = r8(h, CORBSIZE), rs = r8(h, RIRBSIZE);
    h->corb_n = (cs & 0x40) ? 256 : (cs & 0x20) ? 16 : 2;
    h->rirb_n = (rs & 0x40) ? 256 : (rs & 0x20) ? 16 : 2;
    w8(h, CORBSIZE, (cs & 0xFC) | (h->corb_n == 256 ? 2 : h->corb_n == 16 ? 1 : 0));
    w8(h, RIRBSIZE, (rs & 0xFC) | (h->rirb_n == 256 ? 2 : h->rirb_n == 16 ? 1 : 0));
    h->corb = dma_alloc(1024, 128, &h->corb_phys);
    h->rirb = dma_alloc(2048, 128, &h->rirb_phys);
    if (!h->corb || !h->rirb) return -NTOS_ENOMEM;
    memset(h->corb, 0, 1024);
    memset(h->rirb, 0, 2048);
    w32(h, CORBLBASE, (uint32_t)h->corb_phys); w32(h, CORBUBASE, (uint32_t)(h->corb_phys >> 32));
    w32(h, RIRBLBASE, (uint32_t)h->rirb_phys); w32(h, RIRBUBASE, (uint32_t)(h->rirb_phys >> 32));
    w16(h, CORBRP, 0x8000);                                             /* reset the read pointer */
    for (int i = 0; i < 1000 && !(r16(h, CORBRP) & 0x8000); i++) udelay(10);
    w16(h, CORBRP, 0);
    for (int i = 0; i < 1000 && (r16(h, CORBRP) & 0x8000); i++) udelay(10);
    h->corb_wp = 0;
    w16(h, CORBWP, 0);
    w16(h, RIRBWP, 0x8000);
    h->rirb_rp = 0;
    w8(h, CORBCTL, 0x02);                                               /* DMA run */
    w16(h, 0x5A, 0x80);
    w8(h, RIRBCTL, 0x03);
    return 0;
}

/* ---- codec discovery --------------------------------------------------------------------------------------- */
static void scan_widgets(struct hda *h)
{
    uint32_t sub = param(h, h->afg, 0x04);
    int start = (int)(sub >> 16 & 0xFF), n = (int)(sub & 0xFF);
    h->afg_ampout = param(h, h->afg, 0x12);
    h->afg_ampin = param(h, h->afg, 0x0D);
    for (int nid = start; nid < start + n && nid < MAXW; nid++) {
        struct widget *w = &h->w[nid];
        w->caps = param(h, nid, 0x09);
        w->type = (uint8_t)(w->caps >> 20 & 0xF);
        uint32_t cl = param(h, nid, 0x0E);
        int longform = (cl & 0x80) != 0, len = (int)(cl & 0x7F);
        if (len > 16) len = 16;
        w->nconn = 0;
        int per = longform ? 2 : 4;
        for (int i = 0; i < len; i += per) {
            uint32_t r = get(h, nid, 0xF0200 | (uint32_t)i);
            for (int k = 0; k < per && i + k < len; k++) {
                uint32_t e = longform ? (r >> (16 * k)) & 0x7FFF : (r >> (8 * k)) & 0x7F;
                w->conn[w->nconn++] = (uint8_t)e;
            }
        }
        if (w->type == 4) { w->pincfg = get(h, nid, 0xF1C00); w->pincaps = param(h, nid, 0x0C); }
    }
}

static int find_dac(struct hda *h, int nid, int depth, uint8_t *seen)
{
    if (nid <= 0 || nid >= MAXW || depth > 6 || seen[nid]) return -1;
    seen[nid] = 1;
    struct widget *w = &h->w[nid];
    h->path[depth] = nid;
    if (w->type == 0) { h->path_len = depth + 1; h->dac = nid; return 0; }       /* audio output converter */
    for (int i = 0; i < w->nconn; i++) {
        h->path_sel[depth] = i;
        if (find_dac(h, w->conn[i], depth + 1, seen) == 0) return 0;
    }
    return -1;
}

static int pick_path(struct hda *h)
{
    /* preference: line-out (0), headphone out (2), speaker (1), anything else output-capable */
    static const int order[] = { 0, 2, 1, -1 };
    for (int pass = 0; pass < 4; pass++) {
        for (int nid = 0; nid < MAXW; nid++) {
            struct widget *w = &h->w[nid];
            if (w->type != 4 || !(w->pincaps & 0x10)) continue;                    /* output-capable pin */
            uint32_t conn = w->pincfg >> 30, dev = (w->pincfg >> 20) & 0xF;
            if (conn == 1) continue;                                             /* no physical connection */
            if (order[pass] >= 0 ? (int)dev != order[pass] : 0) continue;
            uint8_t seen[MAXW];
            memset(seen, 0, sizeof seen);
            if (find_dac(h, nid, 0, seen) == 0) { h->pin = nid; return 0; }
        }
    }
    return -1;
}

static void setup_path(struct hda *h)
{
    for (int i = 0; i < h->path_len; i++) {
        int nid = h->path[i];
        struct widget *w = &h->w[nid];
        set(h, nid, 0x70500);                                                   /* power state D0 */
        if (i + 1 < h->path_len && w->nconn > 1 && w->type != 2) set(h, nid, 0x70100 | (uint32_t)h->path_sel[i]);
        if (w->caps & 0x04) {                                                   /* output amp: unmute at 0 dB */
            uint32_t ac = (w->caps & 0x08) ? param(h, nid, 0x12) : h->afg_ampout;
            set(h, nid, 0x30000 | 0xB000 | (ac & 0x7F));
        }
        if ((w->caps & 0x02) && i + 1 < h->path_len) {                          /* input amp of the hop we use */
            uint32_t ac = (w->caps & 0x08) ? param(h, nid, 0x0D) : h->afg_ampin;
            int idx = w->type == 2 || w->nconn > 1 ? h->path_sel[i] : 0;
            set(h, nid, 0x30000 | 0x7000 | ((uint32_t)idx << 8) | (ac & 0x7F));
        }
    }
    struct widget *p = &h->w[h->pin];
    uint32_t dev = (p->pincfg >> 20) & 0xF;
    set(h, h->pin, 0x70700 | (dev == 2 ? 0xC0 : 0x40));                          /* output enable (+ headphone amp) */
    if (p->pincaps & 0x10000) set(h, h->pin, 0x70C02);                           /* EAPD */
    set(h, h->dac, 0x70600 | (STREAM_TAG << 4));                                 /* stream tag, channel 0 */
    set(h, h->dac, 0x20000 | FMT_48K_S16_STEREO);
}

/* ---- stream ------------------------------------------------------------------------------------------------ */
/* Input path: an audio input converter (type 1) walked back through its connection lists to an input-capable pin; the first
 * mic pin (device type 0xA) wins, then line-in (8), then any other input pin. */
static int find_in_pin(struct hda *h, int nid, int depth, uint8_t *seen, int want)
{
    if (nid <= 0 || nid >= MAXW || depth > 6 || seen[nid]) return -1;
    seen[nid] = 1;
    struct widget *w = &h->w[nid];
    h->ipath[depth] = nid;
    if (w->type == 4) {
        uint32_t conn = w->pincfg >> 30, dev = (w->pincfg >> 20) & 0xF;
        if ((w->pincaps & 0x20) && conn != 1 && (want < 0 || (int)dev == want)) { h->ipath_len = depth + 1; h->ipin = nid; return 0; }
        return -1;
    }
    for (int i = 0; i < w->nconn; i++) {
        h->ipath_sel[depth] = i;
        if (find_in_pin(h, w->conn[i], depth + 1, seen, want) == 0) return 0;
    }
    return -1;
}

static int pick_in_path(struct hda *h)
{
    static const int order[] = { 0xA, 8, -1 };
    for (int pass = 0; pass < 3; pass++)
        for (int nid = 0; nid < MAXW; nid++) {
            if (h->w[nid].type != 1) continue;                                      /* audio input converter */
            uint8_t seen[MAXW];
            memset(seen, 0, sizeof seen);
            if (find_in_pin(h, nid, 0, seen, order[pass]) == 0) { h->adc = nid; return 0; }
        }
    return -1;
}

static void setup_in_path(struct hda *h)
{
    for (int i = 0; i < h->ipath_len; i++) {
        int nid = h->ipath[i];
        struct widget *w = &h->w[nid];
        set(h, nid, 0x70500);                                                   /* D0 */
        if (i + 1 < h->ipath_len && w->nconn > 1 && w->type != 2) set(h, nid, 0x70100 | (uint32_t)h->ipath_sel[i]);
        if (w->caps & 0x04) {                                                   /* output amp (a pin's amp feeds the path): unmute at 0 dB */
            uint32_t ac = (w->caps & 0x08) ? param(h, nid, 0x12) : h->afg_ampout;
            set(h, nid, 0x30000 | 0xB000 | (ac & 0x7F));
        }
        if ((w->caps & 0x02) && i + 1 < h->ipath_len) {                         /* input amp of the hop we use */
            uint32_t ac = (w->caps & 0x08) ? param(h, nid, 0x0D) : h->afg_ampin;
            int idx = w->type == 2 || w->nconn > 1 ? h->ipath_sel[i] : 0;
            set(h, nid, 0x30000 | 0x7000 | ((uint32_t)idx << 8) | (ac & 0x7F));
        }
    }
    set(h, h->ipin, 0x70700 | 0x20);                                            /* pin: input enable */
    set(h, h->adc, 0x70600 | (CAP_TAG << 4));                                   /* stream tag, channel 0 */
    set(h, h->adc, 0x20000 | FMT_48K_S16_STEREO);
}

static void hda_service(void *arg)
{
    struct hda *h = arg;
    h->work_pending = 0;
    if (!h->running) return;
    uint32_t lpib = r32(h, h->sdoff + SD_LPIB);
    uint32_t cur = (lpib / PER_BYTES) % NPER;
    while (h->fill_next != cur) {
        audiodev_fill(&h->dev, h->pcm + (size_t)h->fill_next * PER_FRAMES * 2, PER_FRAMES);
        h->fill_next = (h->fill_next + 1) % NPER;
    }
}

#define ISD 0x80                                                        /* input stream 0 */
static void hda_cap_service(void *arg)
{
    struct hda *h = arg;
    h->cwork_pending = 0;
    if (!h->crunning) return;
    uint32_t cur = (r32(h, ISD + SD_LPIB) / PER_BYTES) % NPER;
    while (h->cap_next != cur) {
        audiodev_capture(&h->dev, h->cpcm + (size_t)h->cap_next * PER_FRAMES * 2, PER_FRAMES);
        h->cap_next = (h->cap_next + 1) % NPER;
    }
}

static void hda_irq(void *ctx)
{
    struct hda *h = ctx;
    uint32_t is = r32(h, INTSTS);
    if (h->ipath_len && (is & 1u)) {                                    /* input stream 0 */
        w8(h, ISD + SD_STS, 0x1C);
        if (h->crunning && !h->cwork_pending) { h->cwork_pending = 1; work_queue(hda_cap_service, h); }
    }
    if (!(is & (1u << h->nsd_in))) return;
    w8(h, h->sdoff + SD_STS, 0x1C);                                     /* ack BCIS / FIFOE / DESE */
    if (h->running && !h->work_pending) { h->work_pending = 1; work_queue(hda_service, h); }
}

static int hda_start(struct ntos_audiodev *dev)
{
    struct hda *h = dev->priv;
    if (h->running) return 0;
    uint32_t sd = (uint32_t)h->sdoff;
    w32(h, sd + SD_CTL, r32(h, sd + SD_CTL) | 1);                       /* stream reset */
    for (int i = 0; i < 1000 && !(r32(h, sd + SD_CTL) & 1); i++) udelay(10);
    w32(h, sd + SD_CTL, r32(h, sd + SD_CTL) & ~1u);
    for (int i = 0; i < 1000 && (r32(h, sd + SD_CTL) & 1); i++) udelay(10);
    memset(h->pcm, 0, NPER * PER_BYTES);
    for (uint32_t i = 0; i < NPER; i++) audiodev_fill(&h->dev, h->pcm + (size_t)i * PER_FRAMES * 2, PER_FRAMES);
    h->fill_next = 0;
    w32(h, sd + SD_BDPL, (uint32_t)h->bdl_phys);
    w32(h, sd + SD_BDPU, (uint32_t)(h->bdl_phys >> 32));
    w32(h, sd + SD_CBL, NPER * PER_BYTES);
    w16(h, sd + SD_LVI, NPER - 1);
    w16(h, sd + SD_FMT, FMT_48K_S16_STEREO);
    w8(h, sd + SD_STS, 0x1C);
    w32(h, INTCTL, 0x80000000u | 0x40000000u | (1u << h->nsd_in));
    h->running = 1;
    w32(h, sd + SD_CTL, (r32(h, sd + SD_CTL) & 0xFF00FFu) | ((uint32_t)STREAM_TAG << 20) | 0x04 | 0x02);   /* tag, IOCE, RUN */
    return 0;
}

static void hda_stop(struct ntos_audiodev *dev)
{
    struct hda *h = dev->priv;
    h->running = 0;
    w32(h, h->sdoff + SD_CTL, r32(h, h->sdoff + SD_CTL) & ~0x06u);
}

static void hda_set_volume(struct ntos_audiodev *dev, uint8_t percent) { (void)dev; (void)percent; }   /* the mixer scales */

static int hda_cap_start(struct ntos_audiodev *dev)
{
    struct hda *h = dev->priv;
    if (h->crunning) return 0;
    w32(h, ISD + SD_CTL, r32(h, ISD + SD_CTL) | 1);                     /* stream reset */
    for (int i = 0; i < 1000 && !(r32(h, ISD + SD_CTL) & 1); i++) udelay(10);
    w32(h, ISD + SD_CTL, r32(h, ISD + SD_CTL) & ~1u);
    for (int i = 0; i < 1000 && (r32(h, ISD + SD_CTL) & 1); i++) udelay(10);
    memset(h->cpcm, 0, NPER * PER_BYTES);
    h->cap_next = 0;
    w32(h, ISD + SD_BDPL, (uint32_t)h->cbdl_phys);
    w32(h, ISD + SD_BDPU, (uint32_t)(h->cbdl_phys >> 32));
    w32(h, ISD + SD_CBL, NPER * PER_BYTES);
    w16(h, ISD + SD_LVI, NPER - 1);
    w16(h, ISD + SD_FMT, FMT_48K_S16_STEREO);
    w8(h, ISD + SD_STS, 0x1C);
    w32(h, INTCTL, r32(h, INTCTL) | 0x80000000u | 0x40000000u | 1u);
    h->crunning = 1;
    w32(h, ISD + SD_CTL, (r32(h, ISD + SD_CTL) & 0xFF00FFu) | ((uint32_t)CAP_TAG << 20) | 0x04 | 0x02);   /* tag, IOCE, RUN */
    return 0;
}

static void hda_cap_stop(struct ntos_audiodev *dev)
{
    struct hda *h = dev->priv;
    h->crunning = 0;
    w32(h, ISD + SD_CTL, r32(h, ISD + SD_CTL) & ~0x06u);
}

static const struct ntos_audiodev_ops hda_ops = { hda_start, hda_stop, hda_set_volume, 0, 0 };
static const struct ntos_audiodev_ops hda_ops_mic = { hda_start, hda_stop, hda_set_volume, hda_cap_start, hda_cap_stop };

static int hda_probe(struct ntos_pci_dev *pd)
{
    struct hda *h = &hda0;
    if (h->pci || pd->bar_is_io[0] || !pd->bar[0]) return -NTOS_ENOENT;
    h->pci = pd;
    pci_enable_bus_master(pd);
    h->mmio = mmio_map(pd->bar[0], 0x4000);
    if (!h->mmio) { h->pci = 0; return -NTOS_ENOMEM; }
    uint16_t gcap = r16(h, GCAP);
    h->nsd_in = (gcap >> 8) & 0xF;
    int nso = (gcap >> 12) & 0xF;
    if (nso == 0) { kprintf("NTOS: hda: no output streams\n"); h->pci = 0; return -NTOS_ENOENT; }
    h->sdoff = 0x80 + 0x20 * h->nsd_in;
    if (ctl_reset(h) || rings_init(h)) { kprintf("NTOS: hda: controller init failed\n"); h->pci = 0; return -NTOS_EIO; }
    uint16_t codecs = r16(h, STATESTS) & 0x7FFF;
    h->pcm = dma_alloc(NPER * PER_BYTES, 128, &h->pcm_phys);
    h->bdl = dma_alloc(NPER * 16, 128, &h->bdl_phys);
    if (!h->pcm || !h->bdl) { h->pci = 0; return -NTOS_ENOMEM; }
    for (int cad = 0; cad < 15; cad++) {
        if (!(codecs & (1u << cad))) continue;
        h->cad = cad;
        uint32_t sub = param(h, 0, 0x04);
        int start = (int)(sub >> 16 & 0xFF), n = (int)(sub & 0xFF);
        h->afg = 0;
        for (int nid = start; nid < start + n; nid++)
            if ((param(h, nid, 0x05) & 0xFF) == 1) { h->afg = nid; break; }
        if (!h->afg) continue;
        set(h, h->afg, 0x70500);                                         /* AFG to D0 */
        udelay(2000);
        scan_widgets(h);
        if (pick_path(h) == 0) break;
        h->afg = 0;
    }
    if (!h->afg) { kprintf("NTOS: hda: no codec with an output path (codecs=0x%x)\n", codecs); h->pci = 0; return -NTOS_ENOENT; }
    setup_path(h);
    if (h->nsd_in > 0 && pick_in_path(h) == 0) {                         /* a microphone path is optional */
        h->cpcm = dma_alloc(NPER * PER_BYTES, 128, &h->cpcm_phys);
        h->cbdl = dma_alloc(NPER * 16, 128, &h->cbdl_phys);
        if (h->cpcm && h->cbdl) {
            setup_in_path(h);
            for (uint32_t i = 0; i < NPER; i++) {
                uint64_t a = h->cpcm_phys + (uint64_t)i * PER_BYTES;
                h->cbdl[i * 4 + 0] = (uint32_t)a; h->cbdl[i * 4 + 1] = (uint32_t)(a >> 32);
                h->cbdl[i * 4 + 2] = PER_BYTES; h->cbdl[i * 4 + 3] = 1;
            }
        } else h->ipath_len = 0;
    }
    for (uint32_t i = 0; i < NPER; i++) {
        uint64_t a = h->pcm_phys + (uint64_t)i * PER_BYTES;
        h->bdl[i * 4 + 0] = (uint32_t)a; h->bdl[i * 4 + 1] = (uint32_t)(a >> 32);
        h->bdl[i * 4 + 2] = PER_BYTES; h->bdl[i * 4 + 3] = 1;           /* interrupt on completion */
    }
    memset(h->pcm, 0, NPER * PER_BYTES);
    strcpy(h->dev.name, "hda");
    h->dev.ops = h->ipath_len ? &hda_ops_mic : &hda_ops;
    h->dev.priv = h;
    h->dev.period_frames = PER_FRAMES;
    pd->driver_data = h;
    if (irq_register(pd, hda_irq, h)) kprintf("NTOS: hda: no interrupt available\n");
    kprintf("NTOS: hda: codec %d afg %d pin %d (%s) -> dac %d, %d hops, 48000 Hz s16 stereo\n", h->cad, h->afg, h->pin,
            ((h->w[h->pin].pincfg >> 20 & 0xF) == 2) ? "headphone" : ((h->w[h->pin].pincfg >> 20 & 0xF) == 1) ? "speaker" : "line-out", h->dac, h->path_len);
    if (h->ipath_len) kprintf("NTOS: hda: microphone pin %d -> adc %d, %d hops\n", h->ipin, h->adc, h->ipath_len);
    return audiodev_register(&h->dev);
}

static const struct ntos_pci_id hda_ids[] = { { 0, 0, 4, 3, 0, 1 }, { 0, 0, 0, 0, 0, 0 } };
static const struct ntos_driver hda_driver = { "hda", hda_ids, hda_probe, 0 };
NTOS_DRIVER(hda_driver);
