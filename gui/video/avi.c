/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "avi.h"

#define FCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

static uint32_t rd32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t rd16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }

void avi_fourcc_text(uint32_t cc, char out[5])
{
    for (int i = 0; i < 4; i++) { unsigned c = (cc >> (8 * i)) & 255; out[i] = c >= 32 && c < 127 ? (char)c : '?'; }
    out[4] = 0;
}

static int is_mjpeg(uint32_t cc)
{
    return cc == FCC('M', 'J', 'P', 'G') || cc == FCC('m', 'j', 'p', 'g') || cc == FCC('A', 'V', 'R', 'n') || cc == FCC('d', 'm', 'b', '1');
}

static int hex2(const uint8_t *p)
{
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9') return -1;
    return (p[0] - '0') * 10 + (p[1] - '0');
}

/* pass 0: headers + counting; pass 2: counting only; pass 1: fill the tables */
static void scan(struct avi *av, size_t p, size_t end, int depth, int pass, int in_movi, uint32_t *cv, uint32_t *ca)
{
    const uint8_t *d = av->d;
    while (p + 8 <= end) {
        uint32_t id = rd32(d + p), sz = rd32(d + p + 4);
        size_t body = p + 8;
        size_t avail = end - body;
        int trunc = sz > avail;
        size_t len = trunc ? avail : sz;
        if (id == FCC('L', 'I', 'S', 'T') || id == FCC('R', 'I', 'F', 'F')) {
            if (len >= 4 && depth < 5) {
                uint32_t type = rd32(d + body);
                if (type == FCC('s', 't', 'r', 'l')) { if (pass == 0) { av->nstreams++; av->cur_type = 0; } }
                if (type == FCC('m', 'o', 'v', 'i')) scan(av, body + 4, body + len, depth + 1, pass, 1, cv, ca);
                else if (type == FCC('r', 'e', 'c', ' ') && in_movi) scan(av, body + 4, body + len, depth + 1, pass, 1, cv, ca);
                else if (!in_movi) scan(av, body + 4, body + len, depth + 1, pass, 0, cv, ca);
            }
        } else if (!in_movi) {
            if (pass == 0) {
                if (id == FCC('a', 'v', 'i', 'h') && len >= 40) {
                    av->avih_us = rd32(d + body);
                    av->w = (int)rd32(d + body + 32); av->h = (int)rd32(d + body + 36);
                } else if (id == FCC('s', 't', 'r', 'h') && len >= 48) {
                    uint32_t type = rd32(d + body), handler = rd32(d + body + 4);
                    int idx = av->nstreams - 1;
                    av->cur_type = 0;
                    if (type == FCC('v', 'i', 'd', 's') && av->vidx < 0) {
                        av->vidx = idx; av->cur_type = 1; av->vfourcc = handler;
                        av->vscale = rd32(d + body + 20); av->vrate = rd32(d + body + 24);
                    } else if (type == FCC('a', 'u', 'd', 's') && av->aidx < 0) {
                        av->aidx = idx; av->cur_type = 2;
                    }
                } else if (id == FCC('s', 't', 'r', 'f')) {
                    if (av->cur_type == 1 && len >= 20) {
                        int32_t w = (int32_t)rd32(d + body + 4), h = (int32_t)rd32(d + body + 8);
                        uint32_t comp = rd32(d + body + 16);
                        if (w > 0) av->w = w;
                        if (h != 0) av->h = h < 0 ? -h : h;
                        if (comp) av->vfourcc = comp;
                    } else if (av->cur_type == 2 && len >= 16) {
                        av->afmt = rd16(d + body); av->ach = rd16(d + body + 2); av->arate = rd32(d + body + 4);
                        av->ablock = rd16(d + body + 12); av->abits = rd16(d + body + 14);
                        if (av->afmt == 0x11 && len >= 20 && rd16(d + body + 16) >= 2) av->aspb = rd16(d + body + 18);
                    }
                }
            }
        } else if (id != FCC('J', 'U', 'N', 'K')) {
            int s = hex2(d + p);
            uint32_t kind = id >> 16;
            if (s >= 0 && !trunc) {
                if (s == av->vidx && (kind == FCC(0, 0, 'd', 'c') >> 16 || kind == FCC(0, 0, 'd', 'b') >> 16)) {
                    if (*cv < AVI_MAX_CHUNKS) {
                        if (pass == 1 && av->v) av->v[*cv] = (struct avi_ent){ (uint32_t)body, (uint32_t)len };
                        (*cv)++;
                    }
                } else if (av->has_audio && s == av->aidx && kind == (FCC(0, 0, 'w', 'b') >> 16)) {
                    if (*ca < AVI_MAX_CHUNKS) {
                        if (pass == 1 && av->a) av->a[*ca] = (struct avi_ent){ (uint32_t)body, (uint32_t)len };
                        (*ca)++;
                    }
                }
            }
        }
        if (trunc) return;
        p = body + (size_t)sz + (sz & 1);
        if (p < body) return;
    }
}

uint32_t avi_audio_frames(const struct avi *av, uint32_t i)
{
    if (!av->has_audio || i >= av->na) return 0;
    uint32_t sz = av->a[i].size;
    if (av->afmt == 0x11) return (sz / av->ablock) * av->aspb;
    return sz / (av->ach * (av->abits / 8));
}

int avi_open(struct avi *av, const void *data, size_t len, avi_realloc_fn ra, void *rctx)
{
    memset(av, 0, sizeof *av);
    av->d = data; av->n = len; av->ra = ra; av->rctx = rctx;
    av->vidx = av->aidx = -1;
    if (len < 12 || len > 0xFFFFFFF0u) return -NTOS_EINVAL;
    const uint8_t *d = data;
    if (rd32(d) != FCC('R', 'I', 'F', 'F') || rd32(d + 8) != FCC('A', 'V', 'I', ' ')) return -NTOS_EINVAL;
    size_t end = (size_t)rd32(d + 4) + 8;
    if (end > len || end < 12) end = len;
    uint32_t cv = 0, ca = 0;
    scan(av, 12, end, 0, 0, 0, &cv, &ca);
    if (av->vidx < 0) return -NTOS_EINVAL;
    if (!is_mjpeg(av->vfourcc)) return -NTOS_ENOSYS;
    if (av->w <= 0 || av->h <= 0 || av->w > AVI_MAX_DIM || av->h > AVI_MAX_DIM) return -NTOS_EINVAL;
    if (!av->vscale || !av->vrate) {
        if (av->avih_us) { av->vscale = av->avih_us; av->vrate = 1000000; } else { av->vscale = 1; av->vrate = 15; }
    }
    if (av->vrate / av->vscale > 240 || (uint64_t)av->vrate * 2 < av->vscale) { av->vscale = 1; av->vrate = 15; }   /* absurd rates */
    if (av->aidx >= 0) {
        int ok = (av->ach == 1 || av->ach == 2) && av->arate >= 8000 && av->arate <= 48000;
        if (av->afmt == 1) ok = ok && (av->abits == 8 || av->abits == 16);
        else if (av->afmt == 0x11) ok = ok && av->abits == 4 && av->ablock >= 4 * av->ach + 4 && av->ablock <= 8192 && (av->ach == 1 || (av->ablock - 8) % 8 == 0) &&
                                        av->aspb == (uint32_t)adpcm_ima_frames(av->ablock, (int)av->ach);
        else ok = 0;
        if (ok) av->has_audio = 1; else av->audio_unsupported = 1;
    }
    cv = ca = 0;
    scan(av, 12, end, 0, 2, 0, &cv, &ca);               /* count again (pass 2: headers are not read twice) now that audio validity is known */
    if (!cv) return -NTOS_EINVAL;
    av->v = av->ra(av->rctx, NULL, (size_t)cv * sizeof(struct avi_ent));
    if (av->has_audio && ca) {
        av->a = av->ra(av->rctx, NULL, (size_t)ca * sizeof(struct avi_ent));
        av->acum = av->ra(av->rctx, NULL, ((size_t)ca + 1) * sizeof(uint32_t));
        if (!av->a || !av->acum) { avi_close(av); return -NTOS_ENOMEM; }
    }
    if (!av->v) { avi_close(av); return -NTOS_ENOMEM; }
    uint32_t cv2 = 0, ca2 = 0;
    scan(av, 12, end, 0, 1, 0, &cv2, &ca2);
    av->nv = cv2; av->na = ca2;
    if (!av->nv) { avi_close(av); return -NTOS_EINVAL; }
    if (!av->na) av->has_audio = 0;
    if (av->has_audio) {
        uint64_t t = 0;
        for (uint32_t i = 0; i < av->na; i++) {
            av->acum[i] = (uint32_t)(t > 0xFFFFFFFFu ? 0xFFFFFFFFu : t);
            t += avi_audio_frames(av, i);
        }
        av->acum[av->na] = (uint32_t)(t > 0xFFFFFFFFu ? 0xFFFFFFFFu : t);
    }
    av->duration_ms = avi_frame_ms(av, av->nv);
    return 0;
}

void avi_close(struct avi *av)
{
    if (!av->ra) return;
    if (av->v) av->ra(av->rctx, av->v, 0);
    if (av->a) av->ra(av->rctx, av->a, 0);
    if (av->acum) av->ra(av->rctx, av->acum, 0);
    av->v = NULL; av->a = NULL; av->acum = NULL; av->nv = av->na = 0;
}

uint64_t avi_frame_ms(const struct avi *av, uint32_t i) { return (uint64_t)i * 1000u * av->vscale / av->vrate; }

uint32_t avi_frame_at(const struct avi *av, uint64_t ms)
{
    uint64_t i = ms * av->vrate / (1000u * (uint64_t)av->vscale);
    return i >= av->nv ? av->nv - 1 : (uint32_t)i;
}

const uint8_t *avi_video(const struct avi *av, uint32_t i, size_t *len)
{
    if (i >= av->nv) { *len = 0; return NULL; }
    *len = av->v[i].size;
    return av->d + av->v[i].off;
}

uint32_t avi_audio_chunk_at(const struct avi *av, uint64_t pos)
{
    uint32_t lo = 0, hi = av->na;                           /* first chunk whose start is > pos, minus one */
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (av->acum[mid] <= pos) lo = mid + 1; else hi = mid;
    }
    return lo ? lo - 1 : 0;
}

/* ---- IMA ADPCM ---- */
static const int8_t IDX_ADJ[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
static const uint16_t STEP[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060,
    1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484,
    7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };

int adpcm_ima_frames(size_t block_align, int ch)
{
    if (ch < 1 || ch > 2 || block_align < (size_t)(4 * ch)) return 0;
    return (int)((block_align - (size_t)(4 * ch)) * 8 / (size_t)(4 * ch)) + 1;
}

struct ima { int pred, idx; };

static int16_t ima_nibble(struct ima *s, unsigned nib)
{
    int step = STEP[s->idx];
    int diff = step >> 3;
    if (nib & 1) diff += step >> 2;
    if (nib & 2) diff += step >> 1;
    if (nib & 4) diff += step;
    if (nib & 8) diff = -diff;
    s->pred += diff;
    if (s->pred > 32767) s->pred = 32767;
    if (s->pred < -32768) s->pred = -32768;
    s->idx += IDX_ADJ[nib];
    if (s->idx < 0) s->idx = 0;
    if (s->idx > 88) s->idx = 88;
    return (int16_t)s->pred;
}

int adpcm_ima_block(const uint8_t *in, size_t n, int ch, int16_t *out, int cap_frames)
{
    int frames = adpcm_ima_frames(n, ch);
    if (frames < 1 || frames > cap_frames) return 0;
    if (ch == 2 && (n - 8) % 8) return 0;
    struct ima st[2];
    for (int c = 0; c < ch; c++) {
        st[c].pred = (int16_t)rd16(in + 4 * c);
        st[c].idx = in[4 * c + 2];
        if (st[c].idx > 88) return 0;
        out[c] = (int16_t)st[c].pred;
    }
    const uint8_t *p = in + 4 * ch;
    int f = 1;
    if (ch == 1) {
        for (size_t i = 0; i < n - 4; i++) {
            out[f++] = ima_nibble(&st[0], p[i] & 15);
            out[f++] = ima_nibble(&st[0], p[i] >> 4);
        }
    } else {
        for (size_t g = 0; g + 8 <= (n - 8); g += 8) {                  /* 4 bytes of channel 0 then 4 of channel 1 = 8 frames */
            for (int c = 0; c < 2; c++)
                for (int k = 0; k < 4; k++) {
                    uint8_t b = p[g + (size_t)c * 4 + (size_t)k];
                    out[(f + 2 * k) * 2 + c] = ima_nibble(&st[c], b & 15);
                    out[(f + 2 * k + 1) * 2 + c] = ima_nibble(&st[c], b >> 4);
                }
            f += 8;
        }
    }
    return frames;
}
