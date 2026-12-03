/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * AVI (RIFF) demuxer for the video player: one MJPEG video stream plus optionally one PCM (8/16-bit) or
 * IMA-ADPCM audio stream, mono or stereo. The whole file is in memory (the OS runs from RAM); the demuxer walks
 * the 'movi' list itself and builds per-stream chunk tables, so a missing or wrong idx1 does not matter. A file
 * cut short is accepted up to the last complete chunk. Portable, freestanding, no globals.
 */
#ifndef NTOS_GUI_VIDEO_AVI_H
#define NTOS_GUI_VIDEO_AVI_H

#include <ntos/types.h>

#define AVI_MAX_CHUNKS  300000          /* per stream */
#define AVI_MAX_DIM     4096

struct avi_ent { uint32_t off, size; };

typedef void *(*avi_realloc_fn)(void *ctx, void *p, size_t n);          /* n == 0 frees */

struct avi {
    const uint8_t *d; size_t n;
    int w, h;
    uint32_t vscale, vrate;                 /* frame rate = vrate / vscale */
    uint32_t vfourcc;                       /* codec of the first video stream, as found */
    uint32_t nv, na;                        /* chunk counts */
    struct avi_ent *v, *a;
    uint32_t *acum;                         /* na + 1 entries: audio frames before each chunk */
    int has_audio, audio_unsupported;       /* audio_unsupported: there is an audio stream we cannot play */
    uint32_t afmt, ach, arate, abits, ablock, aspb;   /* wFormatTag, channels, Hz, bits, block align, samples per ADPCM block */
    uint64_t duration_ms;
    avi_realloc_fn ra; void *rctx;
    /* parser state */
    int nstreams, vidx, aidx, cur_type;     /* cur_type: 1 video, 2 audio, 0 other (inside the current strl) */
    uint32_t avih_us;
};

/* 0, or -NTOS_EINVAL (not an AVI / damaged / no frames), -NTOS_ENOSYS (the video is not MJPEG),
 * -NTOS_ENOMEM. On failure av->vfourcc may still name the codec. */
int  avi_open(struct avi *av, const void *data, size_t len, avi_realloc_fn ra, void *rctx);
void avi_close(struct avi *av);

uint64_t avi_frame_ms(const struct avi *av, uint32_t i);                /* presentation time of video frame i */
uint32_t avi_frame_at(const struct avi *av, uint64_t ms);               /* last frame with time <= ms */
const uint8_t *avi_video(const struct avi *av, uint32_t i, size_t *len);
/* audio frames (samples per channel) in chunk i, and the chunk holding audio frame position pos */
uint32_t avi_audio_frames(const struct avi *av, uint32_t i);
uint32_t avi_audio_chunk_at(const struct avi *av, uint64_t pos);

/* Microsoft IMA ADPCM block -> interleaved s16 frames; returns frames written (0 on a bad block). */
int  adpcm_ima_block(const uint8_t *in, size_t n, int ch, int16_t *out, int cap_frames);
int  adpcm_ima_frames(size_t block_align, int ch);                      /* frames in a full block */

/* a short name for a fourcc ("MJPG") into out[5] */
void avi_fourcc_text(uint32_t cc, char out[5]);

#endif
