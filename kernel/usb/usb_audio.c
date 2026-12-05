/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* USB Audio Class 1 output (headsets, DACs, QEMU `usb-audio`) on the USB core. The AudioStreaming interface is scanned for an
 * alternate setting with a 16-bit PCM isochronous OUT endpoint that takes 48 kHz (stereo preferred, mono as a fallback); that
 * setting is selected and fed 1 ms of 48 kHz s16 stereo from the mixer (audiodev_fill) per isochronous packet. The stream runs
 * from enumeration on and plays silence while no application writes, as the other sound drivers do. Volume stays at unity in
 * hardware: the mixer scales. Everything runs in the USB controller's thread (probe, start, completions), which keeps the
 * transfer rings single-threaded; the audio device ops are no-ops. */
#include "usb.h"
#include <ntos/audio.h>

#define NSLOTS 96                                  /* 1 ms packets in flight: the output latency, and how long the controller thread may stall (it shares the CPU with busy threads: gaps of 30 ms were seen) */
#define FRAMES 48                                  /* frames per packet at 48 kHz */

struct uac {
    uint8_t  ifnum, alt, rate_ctl, channels;
    struct usb_ep ep;
    uint32_t pkt;                                  /* bytes per packet */
    struct usb_pipe *pipe;
    uint8_t *pcm; paddr_t pcm_phys; size_t pcm_size;
    uint32_t next;
    int running, errors;
};

static struct ntos_audiodev adev;
static int registered;

static int uop_start(struct ntos_audiodev *dev) { (void)dev; return 0; }          /* already streaming */
static void uop_stop(struct ntos_audiodev *dev) { (void)dev; }
static void uop_vol(struct ntos_audiodev *dev, uint8_t percent) { (void)dev; (void)percent; }
static const struct ntos_audiodev_ops uac_ops = { uop_start, uop_stop, uop_vol };

/* ---- descriptors ---------------------------------------------------------------------------------------------------- */
/* 16-bit PCM format descriptor of the alternate setting that lists 48 kHz; returns the channel count or 0 */
static int alt_channels(const struct usb_iface *ifc)
{
    for (uint32_t off = 0; off + 2 <= ifc->len; ) {
        const uint8_t *b = ifc->d + off;
        if (b[0] < 2 || off + b[0] > ifc->len) break;
        if (b[1] == 0x24 && b[0] >= 8 && b[2] == 2 && b[3] == 1 && b[5] == 2 && b[6] == 16) {      /* AS_FORMAT_TYPE, type I, 2 bytes, 16 bits */
            uint8_t n = b[7];
            int ok = 0;
            if (n == 0) {                                                                         /* continuous range */
                if (b[0] >= 14) {
                    uint32_t lo = (uint32_t)(b[8] | b[9] << 8 | b[10] << 16), hi = (uint32_t)(b[11] | b[12] << 8 | b[13] << 16);
                    ok = lo <= NTOS_AUDIO_RATE && NTOS_AUDIO_RATE <= hi;
                }
            } else {
                for (uint32_t k = 0; k < n && 8 + 3 * (k + 1) <= b[0]; k++)
                    if ((uint32_t)(b[8 + 3 * k] | b[9 + 3 * k] << 8 | b[10 + 3 * k] << 16) == NTOS_AUDIO_RATE) ok = 1;
            }
            return ok && (b[4] == 1 || b[4] == 2) ? b[4] : 0;
        }
        off += b[0];
    }
    return 0;
}

/* ---- streaming ------------------------------------------------------------------------------------------------------ */
static void queue_slot(struct uac *u)
{
    uint8_t *dst = u->pcm + (size_t)u->next * u->pkt;
    if (u->channels == 2) audiodev_fill(&adev, (int16_t *)dst, FRAMES);
    else {                                                                  /* mono device: average the two channels */
        int16_t st[FRAMES * 2], *m = (int16_t *)dst;
        audiodev_fill(&adev, st, FRAMES);
        for (int i = 0; i < FRAMES; i++) m[i] = (int16_t)(((int)st[2 * i] + st[2 * i + 1]) / 2);
    }
    usb_submit(u->pipe, u->pcm_phys + (paddr_t)u->next * u->pkt, u->pkt);
    u->next = (u->next + 1) % NSLOTS;
}

static void uac_done(struct usb_pipe *p, int status, uint32_t len)
{
    struct uac *u = p->ctx;
    (void)len;
    if (!u->running) return;
    if (status != USB_OK && u->errors++ < 3) kprintf("NTOS: usb audio: isochronous transfer status %d (cc %u)\n", status, p->cc);
    queue_slot(u);                                                          /* one packet done, one packet queued */
}

/* ---- driver --------------------------------------------------------------------------------------------------------- */
static int uac_probe(struct usb_dev *d, const struct usb_iface *ifc, void **priv)
{
    if (registered && adev.priv) return -1;                                 /* one USB sound output at a time */
    struct uac *u = kzalloc(sizeof *u);
    if (!u) return -1;
    int best = 0;
    for (uint8_t alt = 1; alt < 8; alt++) {
        struct usb_iface a;
        struct usb_ep ep;
        if (usb_find_alt(d, ifc->num, alt, &a) < 0) break;
        int ch = alt_channels(&a);
        if (!ch || usb_find_ep(&a, 0, USB_EP_ISOCH, 0, &ep) < 0) continue;
        uint32_t pkt = (uint32_t)FRAMES * (uint32_t)ch * 2;
        if (ep.maxpkt < pkt || ch < best) continue;                         /* too small for 48 kHz, or worse than what we have */
        best = ch;
        u->alt = alt; u->channels = (uint8_t)ch; u->ep = ep; u->pkt = pkt;
        const uint8_t *cs = usb_find_desc(&a, 0x25);                        /* class-specific endpoint: bit 0 = sampling frequency control */
        u->rate_ctl = cs && cs[0] >= 4 && (cs[3] & 1);
    }
    if (!best) { kfree(u); return -1; }
    u->ifnum = ifc->num;
    *priv = u;
    return 0;
}

static void uac_start(struct usb_dev *d, const struct usb_iface *ifc, void *priv)
{
    struct uac *u = priv;
    (void)ifc;
    u->pcm_size = (size_t)NSLOTS * u->pkt;
    u->pcm = dma_alloc(u->pcm_size, 64, &u->pcm_phys);
    if (!u->pcm) return;
    memset(u->pcm, 0, u->pcm_size);
    u->pipe = usb_pipe_open(d, &u->ep, uac_done, u);                        /* endpoint of the streaming alternate setting */
    if (!u->pipe || usb_commit(d) < 0) { kprintf("NTOS: usb audio: cannot configure the isochronous endpoint\n"); return; }
    if (usb_set_interface(d, u->ifnum, u->alt) < 0) { kprintf("NTOS: usb audio: SET_INTERFACE failed\n"); return; }
    if (u->rate_ctl) {
        uint8_t hz[3] = { NTOS_AUDIO_RATE & 0xFF, (NTOS_AUDIO_RATE >> 8) & 0xFF, NTOS_AUDIO_RATE >> 16 };
        usb_control(d, 0x22, 0x01, 0x0100, u->ep.addr, hz, 3);              /* SET_CUR sampling frequency; devices with one rate may refuse */
    }
    if (!registered) {                                                      /* a re-plugged device takes over the registered one */
        strcpy(adev.name, "usb-audio");
        adev.ops = &uac_ops;
        adev.period_frames = FRAMES;
        if (audiodev_register(&adev) < 0) { kprintf("NTOS: usb audio: another sound output is already registered\n"); return; }
        registered = 1;
    }
    adev.priv = u;
    u->running = 1;
    u->pipe->defer_kick = 1;                                                /* fill the whole ring first: the controller must never find it empty */
    for (int i = 0; i < NSLOTS; i++) queue_slot(u);
    u->pipe->defer_kick = 0;
    if (d->hc->ops->kick) d->hc->ops->kick(u->pipe);
    kprintf("NTOS: usb audio ok port=%u dev=%04x:%04x alt=%u %s 48000 Hz s16 ep=%02x pkt=%u\n",
            d->port + 1, d->vid, d->pid, u->alt, u->channels == 2 ? "stereo" : "mono", u->ep.addr, u->pkt);
}

static void uac_disconnect(struct usb_dev *d, void *priv)
{
    struct uac *u = priv;
    (void)d;
    u->running = 0;
    if (u->pipe) u->pipe->done = 0;
    if (u->pcm) dma_free(u->pcm, u->pcm_size);
    if (registered && adev.priv == u) adev.priv = 0;                        /* the mixer keeps the (dead) device: there is no unregister */
    kfree(u);
}

static const struct usb_driver uac_driver = {
    .name = "uac1", .match = USB_M_CLASS | USB_M_SUB, .cls = 1, .sub = 2,   /* Audio, AudioStreaming */
    .probe = uac_probe, .start = uac_start, .disconnect = uac_disconnect,
};

void usb_audio_register(void) { usb_register(&uac_driver); }
