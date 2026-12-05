/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS audio device interface: between sound drivers (HDA, AC'97) and the
 * kernel mixer. FROZEN interface.
 *
 * The mixer always feeds drivers 48000 Hz, 2-channel, signed 16-bit LE PCM;
 * resampling/mixing of app streams happens in the mixer.
 */
#ifndef NTOS_AUDIO_H
#define NTOS_AUDIO_H

#include <ntos/types.h>

#define NTOS_AUDIO_RATE     48000
#define NTOS_AUDIO_CHANNELS 2

struct ntos_audiodev;

struct ntos_audiodev_ops {
    int  (*start)(struct ntos_audiodev *dev);
    void (*stop)(struct ntos_audiodev *dev);
    void (*set_volume)(struct ntos_audiodev *dev, uint8_t percent);
    /* Optional microphone (NULL = the device has none). capture_start is called when the first capture stream opens and the driver
     * then feeds audiodev_capture() until capture_stop, called when it closes. */
    int  (*capture_start)(struct ntos_audiodev *dev);
    void (*capture_stop)(struct ntos_audiodev *dev);
};

struct ntos_audiodev {
    char  name[16];
    const struct ntos_audiodev_ops *ops;
    void *priv;
    uint32_t period_frames;   /* frames per period the driver requests */
    uint8_t  hw_volume;       /* set: the device applies the master volume itself (set_volume gets the master percent, mute = 0)
                                 and the mixer skips its own master scaling; per-stream volume still applies. Clear: the mixer scales
                                 and set_volume is only told 100 (unity). */
};

int audiodev_register(struct ntos_audiodev *dev);

/* Called by a driver with a microphone while capture is running: `frames` frames of s16le stereo at 48000 Hz (a mono mic is
 * duplicated by the driver). The kernel keeps about 100 ms for the reader and drops the oldest frames on overflow. */
void audiodev_capture(struct ntos_audiodev *dev, const int16_t *buf, uint32_t frames);

/* Called by the driver from its IRQ/work handler when a period is free:
 * the mixer writes `frames` frames of s16le stereo into buf. */
void audiodev_fill(struct ntos_audiodev *dev, int16_t *buf, uint32_t frames);

#endif
