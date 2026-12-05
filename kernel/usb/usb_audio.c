/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* USB Audio Class 1 output (headsets, DACs, QEMU `usb-audio`) on the USB core. The AudioStreaming interface is scanned for an
 * alternate setting with a 16-bit PCM isochronous OUT endpoint that takes 48 kHz (stereo preferred, mono as a fallback); that
 * setting is selected and fed 1 ms of 48 kHz s16 stereo from the mixer (audiodev_fill) per isochronous packet. The stream runs
 * from enumeration on and plays silence while no application writes, as the other sound drivers do. The streaming itself runs
 * in the USB controller's thread (probe, start, completions), which keeps the transfer rings single-threaded.
 * Hardware volume: the feature unit that feeds the speaker output terminal is found in the AudioControl interface; its mute and
 * volume controls are driven with SET_CUR (volume in 1/256 dB, mapped linearly in dB onto the GET_MIN..GET_MAX range, rounded to
 * GET_RES; 0% mutes). The ops run in the caller's thread: control transfers on endpoint 0 do not touch the isochronous ring. */
#include "usb.h"
#include <ntos/audio.h>
#include "../vfs.h"

#define NSLOTS 96                                  /* 1 ms packets in flight: the output latency, and how long the controller thread may stall (it shares the CPU with busy threads: gaps of 30 ms were seen) */
#define FRAMES 48                                  /* frames per packet at 48 kHz */

struct uac {
    uint8_t  ifnum, alt, rate_ctl, channels;
    struct usb_dev *dev;
    uint8_t  ac_if, unit;                          /* AudioControl interface and feature unit id (unit 0 = no hardware volume) */
    uint8_t  mute_ch, vol_ch, vol_nch;             /* mute channel (0xFF = none); first volume channel and how many (0 = master only) */
    int16_t  vmin, vmax, vres;                     /* 1/256 dB */
    int      hw_pct;                               /* last percentage sent, -1 = none yet */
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
static void uac_hw_volume(struct uac *u, uint8_t percent);
static void uop_vol(struct ntos_audiodev *dev, uint8_t percent)
{
    struct uac *u = dev->priv;
    if (u && u->dev) uac_hw_volume(u, percent);
}
static const struct ntos_audiodev_ops uac_ops = { uop_start, uop_stop, uop_vol, 0, 0 };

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

/* ---- hardware volume (feature unit) ---------------------------------------------------------------------------------- */
/* Finds the feature unit in front of the speaker output terminal (or the first one) in the AudioControl interface. */
static void find_feature_unit(struct usb_dev *d, struct uac *u)
{
    u->mute_ch = 0xFF;
    for (uint8_t n = 0; n < 16; n++) {
        struct usb_iface a;
        if (usb_find_alt(d, n, 0, &a) < 0) continue;
        if (a.cls != 1 || a.sub != 1) continue;
        const uint8_t *fu = 0;
        uint8_t want = 0;
        for (uint32_t off = 0; off + 3 <= a.len; ) {                                          /* output terminal that is not USB streaming */
            const uint8_t *b = a.d + off;
            if (b[0] < 2 || off + b[0] > a.len) break;
            if (b[1] == 0x24 && b[2] == 3 && b[0] >= 8 && (b[4] | b[5] << 8) != 0x0101) { want = b[7]; break; }
            off += b[0];
        }
        for (uint32_t off = 0; off + 7 <= a.len; ) {
            const uint8_t *b = a.d + off;
            if (b[0] < 2 || off + b[0] > a.len) break;
            if (b[1] == 0x24 && b[2] == 6 && b[0] >= 7 && b[5] && (!fu || (want && b[3] == want))) { fu = b; if (want && b[3] == want) break; }
            off += b[0];
        }
        if (!fu) continue;
        uint8_t size = fu[5];
        unsigned nch = (unsigned)(fu[0] - 7) / size;                                         /* master + logical channels */
        if (nch < 1) continue;
        nch -= 1;
        #define CTL(ch) ((unsigned)((ch) + 1 <= nch + 1 ? (fu[6 + size * (ch)] | (size > 1 ? fu[7 + size * (ch)] << 8 : 0)) : 0))
        u->ac_if = n; u->unit = fu[3];
        if (CTL(0) & 1) u->mute_ch = 0;
        else for (unsigned c = 1; c <= nch; c++) if (CTL(c) & 1) { u->mute_ch = (uint8_t)c; break; }
        if (CTL(0) & 2) { u->vol_ch = 0; u->vol_nch = 0; }
        else {
            for (unsigned c = 1; c <= nch; c++) if (CTL(c) & 2) { if (!u->vol_nch) u->vol_ch = (uint8_t)c; u->vol_nch++; }
            if (!u->vol_nch) u->unit = 0;                                                    /* nothing adjustable */
        }
        #undef CTL
        return;
    }
}

static int fu_get(struct uac *u, uint8_t req, uint8_t sel, uint8_t ch, void *data, uint16_t len)
{
    return usb_control(u->dev, 0xA1, req, (uint16_t)(sel << 8 | ch), (uint16_t)(u->unit << 8 | u->ac_if), data, len);
}

static int fu_set(struct uac *u, uint8_t sel, uint8_t ch, int value, uint16_t len)
{
    uint8_t b[2] = { (uint8_t)value, (uint8_t)(value >> 8) };
    return usb_control(u->dev, 0x21, 0x01, (uint16_t)(sel << 8 | ch), (uint16_t)(u->unit << 8 | u->ac_if), b, len);
}

static void read_volume_range(struct uac *u)
{
    uint8_t b[2];
    u->vmin = -25600; u->vmax = 0; u->vres = 256;                                           /* defaults: -100..0 dB in 1 dB steps */
    if (!u->unit) return;
    uint8_t ch = u->vol_ch;
    if (fu_get(u, 0x82, 2, ch, b, 2) >= 0) u->vmin = (int16_t)(b[0] | b[1] << 8);
    if (fu_get(u, 0x83, 2, ch, b, 2) >= 0) u->vmax = (int16_t)(b[0] | b[1] << 8);
    if (fu_get(u, 0x84, 2, ch, b, 2) >= 0) { int16_t r = (int16_t)(b[0] | b[1] << 8); if (r > 0) u->vres = r; }
    if (u->vmax < u->vmin) { int16_t t = u->vmin; u->vmin = u->vmax; u->vmax = t; }
}

static void uac_hw_volume(struct uac *u, uint8_t percent)
{
    if (!u->unit || percent > 100 || percent == u->hw_pct) return;
    int top = u->vmax < 0 || u->vmin > 0 ? u->vmax : 0;                                     /* 100% is unity (0 dB): never boost, the mixer already uses the full scale */
    int v = top;
    if (percent < 100) {
        v = u->vmin + (int)((long)(top - u->vmin) * percent / 100);
        v = u->vmin + (v - u->vmin) / u->vres * u->vres;                                    /* a multiple of the resolution */
    }
    int rc = 0;
    if (u->mute_ch != 0xFF) rc |= fu_set(u, 1, u->mute_ch, percent == 0, 1);
    if (u->vol_nch == 0) rc |= fu_set(u, 2, u->vol_ch, v, 2);
    else for (uint8_t c = 0; c < u->vol_nch; c++) rc |= fu_set(u, 2, (uint8_t)(u->vol_ch + c), v, 2);
    u->hw_pct = percent;
    kprintf("NTOS: usb audio: hardware volume %u%% -> %d/256 dB (range %d..%d step %d)%s\n", percent, v, u->vmin, u->vmax, u->vres, rc < 0 ? " [device refused]" : "");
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
    u->dev = d;
    u->hw_pct = -1;
    find_feature_unit(d, u);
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
    read_volume_range(u);
    adev.hw_volume = u->unit != 0;                                          /* the device applies the master volume (else the mixer scales) */
    audio_sync_volume(&adev);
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
    u->dev = 0;
    if (u->pipe) u->pipe->done = 0;
    if (u->pcm) dma_free(u->pcm, u->pcm_size);
    if (registered && adev.priv == u) { adev.priv = 0; adev.hw_volume = 0; }                        /* the mixer keeps the (dead) device: there is no unregister */
    kfree(u);
}

static const struct usb_driver uac_driver = {
    .name = "uac1", .match = USB_M_CLASS | USB_M_SUB, .cls = 1, .sub = 2,   /* Audio, AudioStreaming */
    .probe = uac_probe, .start = uac_start, .disconnect = uac_disconnect,
};

void usb_audio_register(void) { usb_register(&uac_driver); }
