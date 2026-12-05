/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Audio service for apps (the video player): PCM streams into the kernel mixer, never blocking.
 * Userspace: SYS_AUDIO_OPEN/WRITE/STATUS (gui/app/ntos_app.c); hosted tests: a fake with a controllable clock. */
#ifndef NTOS_GUI_APP_AUDIO_H
#define NTOS_GUI_APP_AUDIO_H

#include <ntos/types.h>

struct app_audio_status {
    uint64_t played, written;       /* frames consumed by the mixer / queued by the app, in the stream's own rate */
    uint32_t queued, room, capacity, rate;
};

struct app_audio {
    void *ctx;
    int  (*open)(void *ctx, uint32_t rate, int channels);                   /* handle >= 0, or -NTOS_ENODEV (no sound card) */
    int  (*status)(void *ctx, int h, struct app_audio_status *st);          /* 0 */
    long (*write)(void *ctx, int h, const void *pcm, size_t bytes);         /* s16le; at most room frames to stay non-blocking */
    void (*close)(void *ctx, int h);
    void (*volume)(void *ctx, int h, int percent);
    /* optional: recording from the default input (SYS_AUDIO_CAPTURE), always 48000 Hz. capture -> handle (close it with
     * close), -NTOS_ENODEV (no microphone) or -NTOS_EBUSY. read never blocks: bytes of whole s16le frames, 0 = none yet. */
    int  (*capture)(void *ctx, int channels);
    long (*read)(void *ctx, int h, void *pcm, size_t bytes);
};

#endif
