/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Kernel audio mixer (SYS_AUDIO_OPEN/WRITE/VOLUME). Every open stream owns a ~100 ms ring of the app's own PCM
 * (s16le, 8-48 kHz, 1 or 2 channels). The sound driver asks for a period of 48 kHz stereo through
 * audiodev_fill(), from its deferred-work handler (never from the interrupt itself); the mixer resamples each stream
 * linearly, applies per-stream and master volume, sums with saturation and wakes blocked writers. An empty stream
 * contributes silence. The device is started on the first open and left running (it plays silence when idle).
 * Capture (SYS_AUDIO_CAPTURE/READ): one reader at a time; the driver pushes 48 kHz stereo into a 100 ms ring with
 * audiodev_capture() while the capture fd is open, a mono reader gets the channels averaged. `micsim` on the kernel command line
 * replaces the device by a built-in 440 Hz source (tests). */
#include "proc.h"
#include "vfs.h"
#include <ntos/audio.h>

#define MAX_STREAMS 8
#define BUF_MS_DIV  10                   /* ring = rate / 10 frames = 100 ms */

struct astream {
    int used, closing;
    uint32_t rate, ch, cap;              /* cap in frames */
    int16_t *buf;
    uint32_t rd, wr;                     /* monotonic frame counters; wr - rd = queued frames */
    uint64_t played, written;            /* 64-bit totals for SYS_AUDIO_STATUS */
    uint32_t pos;                        /* 16.16 position inside the frame at rd */
    uint32_t vol;                        /* 0..100 */
    struct waitq wq;
};

static ntos_spinlock amx;                /* guards the stream table and the rings */
static struct astream st[MAX_STREAMS];
static struct ntos_audiodev *adev;
static int started;
static uint32_t master = 100;
static struct mutex open_mx = MUTEX_INIT;


int audiodev_register(struct ntos_audiodev *dev)
{
    if (adev) return -NTOS_EBUSY;                           /* one output device */
    adev = dev;
    kprintf("NTOS: audio: %s registered (%u frames/period)\n", dev->name, dev->period_frames);
    return 0;
}

static inline int16_t sat(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }

void audiodev_fill(struct ntos_audiodev *dev, int16_t *buf, uint32_t frames)
{
    spin_lock(&amx);

    for (uint32_t i = 0; i < frames; i++) {
        int32_t l = 0, r = 0;
        for (int k = 0; k < MAX_STREAMS; k++) {
            struct astream *s = &st[k];
            if (!s->used) continue;
            uint32_t avail = s->wr - s->rd;
            if (avail == 1 && s->rate != NTOS_AUDIO_RATE) {              /* interpolation needs a next frame: wait for it, or on close drop the stray one */
                if (s->closing) s->rd = s->wr;
                continue;
            }
            if (avail == 0) continue;
            uint32_t f0 = s->rd % s->cap, f1 = avail > 1 ? (s->rd + 1) % s->cap : f0;
            int32_t a0 = s->buf[f0 * s->ch], b0 = s->buf[f1 * s->ch];
            int32_t a1 = s->ch == 2 ? s->buf[f0 * 2 + 1] : a0, b1 = s->ch == 2 ? s->buf[f1 * 2 + 1] : b0;
            int32_t fr = (int32_t)(s->pos & 0xFFFF);
            int32_t sl = a0 + (((b0 - a0) * fr) >> 16), sr = a1 + (((b1 - a1) * fr) >> 16);
            l += sl * (int32_t)s->vol / 100;
            r += sr * (int32_t)s->vol / 100;
            s->pos += ((uint64_t)s->rate << 16) / NTOS_AUDIO_RATE;
            uint32_t adv = s->pos >> 16;
            if (adv) { uint32_t a = adv > avail ? avail : adv; s->pos &= 0xFFFF; s->rd += a; s->played += a; }
        }
        uint32_t mv = dev && dev->hw_volume ? 100 : master;                 /* a device with hardware volume applies the master itself */
        buf[2 * i] = sat(l * (int32_t)mv / 100);
        buf[2 * i + 1] = sat(r * (int32_t)mv / 100);
    }
    for (int k = 0; k < MAX_STREAMS; k++) {
        struct astream *s = &st[k];
        if (!s->used) continue;
        if (s->closing && s->wr == s->rd) { s->used = 0; int16_t *b = s->buf; s->buf = 0; kfree(b); continue; }
        spin_lock(&s->wq.lock);
        waitq_wake_all(&s->wq);
        spin_unlock(&s->wq.lock);
    }
    spin_unlock(&amx);
}

/* ---- streams as files ------------------------------------------------------------------------------------- */
static int stream_new(struct proc *p, uint32_t rate, uint32_t ch)
{
    if (!adev) return -NTOS_ENODEV;
    if (rate < 8000 || rate > NTOS_AUDIO_RATE || (ch != 1 && ch != 2)) return -NTOS_EINVAL;
    uint32_t cap = rate / BUF_MS_DIV;
    int16_t *buf = kmalloc((size_t)cap * ch * 2);
    struct file *f = kzalloc(sizeof *f);
    if (!buf || !f) { kfree(buf); kfree(f); return -NTOS_ENOMEM; }
    mutex_lock(&open_mx);
    int slot = -1;
    spin_lock(&amx);
    for (int i = 0; i < MAX_STREAMS; i++) if (!st[i].used) { slot = i; break; }
    if (slot >= 0) {
        struct astream *s = &st[slot];
        s->used = 1; s->closing = 0; s->rate = rate; s->ch = ch; s->cap = cap; s->buf = buf;
        s->rd = s->wr = 0; s->played = s->written = 0; s->pos = 0; s->vol = 100;
        s->wq = (struct waitq)WAITQ_INIT;
    }
    spin_unlock(&amx);
    if (slot < 0) { mutex_unlock(&open_mx); kfree(buf); kfree(f); return -NTOS_EMFILE; }
    f->refs = 1;
    f->flags = NTOS_O_WRITE;
    f->aud = slot + 1;
    int fd = fd_alloc(p, f);
    if (fd < 0) { spin_lock(&amx); st[slot].used = 0; spin_unlock(&amx); kfree(buf); kfree(f); mutex_unlock(&open_mx); return fd; }
    if (!started) {
        int rc = adev->ops->start(adev);
        if (rc < 0) {
            kprintf("NTOS: audio: %s start failed (%d)\n", adev->name, rc);
            fd_close(p, fd);                                    /* frees the file, which releases the slot */
            mutex_unlock(&open_mx);
            return -NTOS_EIO;
        }
        started = 1;
    }
    mutex_unlock(&open_mx);
    return fd;
}

static void cap_release(void);

void audiofile_close(int slot)                                  /* last reference: let the mixer drain what is queued */
{
    if (slot == MAX_STREAMS) { cap_release(); return; }          /* the capture fd */
    spin_lock(&amx);
    struct astream *s = &st[slot];
    if (s->wr == s->rd) { s->used = 0; int16_t *b = s->buf; s->buf = 0; kfree(b); }
    else s->closing = 1;
    spin_unlock(&amx);
}

ssize_t audiofile_write(struct file *f, const void *ubuf, size_t n, int user)
{
    if (f->aud - 1 == MAX_STREAMS) return -NTOS_EBADF;           /* a capture fd cannot be written */
    struct astream *s = &st[f->aud - 1];
    uint32_t fsz = s->ch * 2;
    n -= n % fsz;
    if (n == 0) return 0;
    struct proc *p = current()->proc;
    uint8_t tmp[1024];
    size_t done = 0;
    while (done < n) {
        size_t c = n - done < sizeof tmp ? n - done : sizeof tmp;
        c -= c % fsz;
        spin_lock(&amx);
        uint32_t room = s->cap - (s->wr - s->rd);
        spin_unlock(&amx);
        if (room == 0 || !started) {
            spin_lock(&s->wq.lock);
            waitq_wait_timeout(&s->wq, 50);
            spin_unlock(&s->wq.lock);
            if (p && p->killed) return done ? (ssize_t)done : -NTOS_EAGAIN;
            continue;
        }
        if (c > (size_t)room * fsz) c = (size_t)room * fsz;
        if (user) { if (copy_from_user(tmp, (const uint8_t *)ubuf + done, c)) return done ? (ssize_t)done : -NTOS_EFAULT; }
        else memcpy(tmp, (const uint8_t *)ubuf + done, c);
        spin_lock(&amx);
        for (size_t o = 0; o < c; o += fsz) {                     /* only this writer advances wr: room can only have grown */
            uint32_t fi = s->wr % s->cap;
            memcpy(&s->buf[fi * s->ch], tmp + o, fsz);
            s->wr++;
            s->written++;
        }
        spin_unlock(&amx);
        done += c;
    }
    return (ssize_t)done;
}

/* ---- capture ---------------------------------------------------------------------------------------------- */
#define CAP_FRAMES 4800                  /* 100 ms at 48 kHz */
static struct {
    int open, started, sim;
    uint32_t ch, rd, wr;                 /* monotonic frame counters; wr - rd = frames waiting */
    int16_t *buf;                        /* stereo */
    uint64_t captured, nread, sim_t0, sim_gen;
    uint32_t sim_phase;
    struct waitq wq;
} cp;

void audiodev_capture(struct ntos_audiodev *dev, const int16_t *buf, uint32_t frames)
{
    (void)dev;
    spin_lock(&amx);
    if (cp.open && cp.buf) {
        for (uint32_t i = 0; i < frames; i++) {
            if (cp.wr - cp.rd >= CAP_FRAMES) cp.rd++;                   /* overflow: drop the oldest frame */
            uint32_t fi = cp.wr % CAP_FRAMES;
            cp.buf[2 * fi] = buf[2 * i]; cp.buf[2 * fi + 1] = buf[2 * i + 1];
            cp.wr++; cp.captured++;
        }
        spin_lock(&cp.wq.lock);
        waitq_wake_all(&cp.wq);
        spin_unlock(&cp.wq.lock);
    }
    spin_unlock(&amx);
}

static void sim_pump(void)               /* micsim: the frames due since the last call, a 440 Hz tone at 48 kHz */
{
    uint64_t due = (time_ms() - cp.sim_t0) * 48 - cp.sim_gen;
    if (due > CAP_FRAMES) { cp.sim_gen += due - CAP_FRAMES; due = CAP_FRAMES; }
    while (due) {
        int16_t b[128];
        uint32_t n = due > 64 ? 64 : (uint32_t)due;
        for (uint32_t i = 0; i < n; i++) {
            int32_t x = (int32_t)(cp.sim_phase & 0x7FFF), v = ((x * (32768 - x)) >> 14) * 16000 / 16384;
            b[2 * i] = b[2 * i + 1] = (int16_t)((cp.sim_phase & 0x8000) ? -v : v);
            cp.sim_phase += 601;                                        /* 440 Hz */
        }
        audiodev_capture(0, b, n);
        cp.sim_gen += n; due -= n;
    }
}

static void cap_release(void)
{
    spin_lock(&amx);
    int started = cp.started;
    int16_t *b = cp.buf;
    cp.open = cp.started = 0; cp.buf = 0;
    spin_unlock(&amx);
    if (started && adev && adev->ops->capture_stop) adev->ops->capture_stop(adev);
    kfree(b);
}

static int capture_new(struct proc *p, uint32_t rate, uint32_t ch)
{
    if (rate != NTOS_AUDIO_RATE || (ch != 1 && ch != 2)) return -NTOS_EINVAL;
    int sim = cmdline_has("micsim");
    if (!sim && (!adev || !adev->ops->capture_start)) return -NTOS_ENODEV;
    int16_t *buf = kmalloc((size_t)CAP_FRAMES * 4);
    struct file *f = kzalloc(sizeof *f);
    if (!buf || !f) { kfree(buf); kfree(f); return -NTOS_ENOMEM; }
    mutex_lock(&open_mx);
    spin_lock(&amx);
    int busy = cp.open;
    if (!busy) {
        cp.open = 1; cp.started = 0; cp.sim = sim; cp.ch = ch; cp.buf = buf; cp.rd = cp.wr = 0;
        cp.captured = cp.nread = 0; cp.sim_t0 = time_ms(); cp.sim_gen = 0; cp.sim_phase = 0;
        cp.wq = (struct waitq)WAITQ_INIT;
    }
    spin_unlock(&amx);
    if (busy) { mutex_unlock(&open_mx); kfree(buf); kfree(f); return -NTOS_EBUSY; }
    f->refs = 1;
    f->flags = NTOS_O_READ;
    f->aud = MAX_STREAMS + 1;
    int fd = fd_alloc(p, f);
    if (fd < 0) { cap_release(); kfree(f); mutex_unlock(&open_mx); return fd; }
    if (!sim) {
        int rc = adev->ops->capture_start(adev);
        if (rc < 0) {
            kprintf("NTOS: audio: %s capture start failed (%d)\n", adev->name, rc);
            fd_close(p, fd);                                            /* releases the capture slot */
            mutex_unlock(&open_mx);
            return -NTOS_EIO;
        }
        cp.started = 1;
    }
    mutex_unlock(&open_mx);
    return fd;
}

static int64_t capture_read(struct proc *p, int fd, void *ubuf, size_t n)
{
    struct file *f = fd_get(p, fd);
    if (!f) return -NTOS_EBADF;
    if (f->aud != MAX_STREAMS + 1) { file_unref(f); return -NTOS_EBADF; }
    uint32_t fsz = cp.ch * 2;
    n -= n % fsz;
    size_t done = 0;
    uint8_t tmp[512];
    while (n && done < n) {
        if (cp.sim) sim_pump();
        size_t c = 0;
        spin_lock(&amx);
        uint32_t avail = cp.wr - cp.rd, fr = (uint32_t)((n - done < sizeof tmp ? n - done : sizeof tmp) / fsz);
        if (fr > avail) fr = avail;
        for (uint32_t i = 0; i < fr; i++, cp.rd++, cp.nread++) {
            uint32_t fi = cp.rd % CAP_FRAMES;
            int16_t l = cp.buf[2 * fi], r = cp.buf[2 * fi + 1];
            if (cp.ch == 2) { ((int16_t *)tmp)[2 * i] = l; ((int16_t *)tmp)[2 * i + 1] = r; }
            else ((int16_t *)tmp)[i] = (int16_t)(((int32_t)l + r) / 2);
        }
        c = (size_t)fr * fsz;
        spin_unlock(&amx);
        if (c) {
            if (copy_to_user((uint8_t *)ubuf + done, tmp, c)) { file_unref(f); return done ? (int64_t)done : -NTOS_EFAULT; }
            done += c;
        } else if (done) break;                                         /* got something: do not block for more */
        else {
            spin_lock(&cp.wq.lock);
            waitq_wait_timeout(&cp.wq, 20);
            spin_unlock(&cp.wq.lock);
            if (p && p->killed) { file_unref(f); return -NTOS_EAGAIN; }
        }
    }
    file_unref(f);
    return (int64_t)done;
}

int64_t audio_syscall(struct proc *p, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2)
{
    switch (nr) {
    case SYS_AUDIO_OPEN: return stream_new(p, (uint32_t)a0, (uint32_t)(a1 & 0xFF));
    case SYS_AUDIO_CAPTURE: return capture_new(p, (uint32_t)a0, (uint32_t)(a1 & 0xFF));
    case SYS_AUDIO_READ: return capture_read(p, (int)a0, (void *)a1, a2);
    case SYS_AUDIO_WRITE: {
        struct file *f = fd_get(p, (int)a0);
        if (!f) return -NTOS_EBADF;
        if (!f->aud) { file_unref(f); return -NTOS_EBADF; }
        ssize_t r = audiofile_write(f, (const void *)a1, a2, 1);
        file_unref(f);
        return r;
    }
    case SYS_AUDIO_VOLUME: {                                      /* (fd or -1 for master, percent 0..100 or _GET) */
        if ((uint32_t)a1 == NTOS_AUDIO_VOLUME_GET) {
            if ((int)a0 < 0) return adev ? (int64_t)master : -NTOS_ENODEV;
            struct file *f = fd_get(p, (int)a0);
            if (!f) return -NTOS_EBADF;
            if (!f->aud) { file_unref(f); return -NTOS_EBADF; }
            if (f->aud - 1 == MAX_STREAMS) { file_unref(f); return -NTOS_EINVAL; }
            int64_t v = st[f->aud - 1].vol;
            file_unref(f);
            return v;
        }
        uint32_t v = a1 > 100 ? 100 : (uint32_t)a1;
        if ((int)a0 < 0) {
            spin_lock(&amx); master = v; spin_unlock(&amx);
            if (adev && adev->ops->set_volume) adev->ops->set_volume(adev, adev->hw_volume ? (uint8_t)v : 100);   /* else hardware stays at unity: the mixer scales */
            return 0;
        }
        struct file *f = fd_get(p, (int)a0);
        if (!f) return -NTOS_EBADF;
        if (!f->aud) { file_unref(f); return -NTOS_EBADF; }
        if (f->aud - 1 == MAX_STREAMS) { file_unref(f); return -NTOS_EINVAL; }
        spin_lock(&amx); st[f->aud - 1].vol = v; spin_unlock(&amx);
        file_unref(f);
        return 0;
    }
    case SYS_AUDIO_STATUS: {
        struct file *f = fd_get(p, (int)a0);
        if (!f) return -NTOS_EBADF;
        if (!f->aud) { file_unref(f); return -NTOS_EBADF; }
        struct ntos_audio_status o;
        memset(&o, 0, sizeof o);
        if (f->aud - 1 == MAX_STREAMS) {                              /* capture fd */
            if (cp.sim) sim_pump();                                     /* micsim makes frames on demand: count the ones due by now */
            spin_lock(&amx);
            o.played = cp.nread; o.written = cp.captured; o.queued = cp.wr - cp.rd; o.room = 0; o.capacity = CAP_FRAMES; o.rate = NTOS_AUDIO_RATE;
            spin_unlock(&amx);
            file_unref(f);
            return copy_to_user((void *)a1, &o, sizeof o) ? -NTOS_EFAULT : 0;
        }
        spin_lock(&amx);
        struct astream *s = &st[f->aud - 1];
        o.played = s->played; o.written = s->written;
        o.queued = s->wr - s->rd; o.capacity = s->cap; o.room = s->cap - o.queued; o.rate = s->rate;
        spin_unlock(&amx);
        file_unref(f);
        return copy_to_user((void *)a1, &o, sizeof o) ? -NTOS_EFAULT : 0;
    }
    }
    return -NTOS_ENOSYS;
}

int audio_present(void) { return adev != 0; }

/* Volume keys on any keyboard work everywhere, like on other systems: steps of 5 %, Mute toggles back to the
 * level it had. Not saved; Settings > Sound is where the start-up level is chosen. */
void audio_media_key(uint8_t usage)
{
    static uint32_t before_mute;
    if (!adev) return;
    spin_lock(&amx);
    if (usage == 0x7F) { if (master) { before_mute = master; master = 0; } else master = before_mute ? before_mute : 50; }
    else if (usage == 0x80) master = master + 5 > 100 ? 100 : master + 5;
    else if (usage == 0x81) master = master < 5 ? 0 : master - 5;
    uint32_t v = master;
    spin_unlock(&amx);
    kprintf("NTOS: audio: volume %u%%\n", v);
    if (adev->hw_volume && adev->ops->set_volume) adev->ops->set_volume(adev, (uint8_t)v);
}

/* A driver with hw_volume calls this once its device is ready: sends the current master volume to it. */
void audio_sync_volume(struct ntos_audiodev *dev)
{
    spin_lock(&amx);
    uint32_t v = master;
    spin_unlock(&amx);
    if (dev->hw_volume && dev->ops->set_volume) dev->ops->set_volume(dev, (uint8_t)v);
}
