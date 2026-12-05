/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* play: play a WAV file (PCM, 8/16-bit, 1-2 channels, 8-48 kHz) through the kernel mixer.
 *   play FILE.wav          play a file
 *   play -t HZ MS [VOL]    generated tone (48 kHz stereo; no sample data needed)
 *   play -m RATE HZ MS [VOL]  mono tone at RATE (8000..48000)
 *   play -mkwav FILE HZ MS RATE   write a mono 16-bit test WAV
 *   play -dc VALUE MS      constant sample value
 *   play -chime            the short two-note system sound, generated
 *   play rec [SECONDS]     record from the default input (48 kHz stereo, default 1 s); prints frames, elapsed ms, the pitch
 *                          (zero crossings of the left channel) and the peak: "NTOS: rec ok frames=N ms=M hz=H peak=P"
 * VOL is the stream volume in percent (default 100). Prints "NTOS: play ok frames=N" on the serial log when done. */
#include <ntos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int out_fd = -1;
static unsigned long total_frames;

static int16_t tri_sine(uint32_t phase, int amp)          /* parabolic sine approximation, phase 0..65535 */
{
    int32_t p = (int32_t)(phase & 0x7FFF);
    int32_t v = (p * (32768 - p)) >> 14;                    /* 0..16384 */
    v = v * amp / 16384;
    return (int16_t)((phase & 0x8000) ? -v : v);
}

static int put(const void *buf, size_t n)
{
    const uint8_t *p = buf;
    while (n) {
        long k = sys_audio_write(out_fd, p, n);
        if (k <= 0) return -1;
        p += k; n -= (size_t)k;
    }
    return 0;
}

static int tone_ex(unsigned rate, int nch, unsigned hz, unsigned ms, int amp)
{
    int16_t buf[512];
    uint32_t phase = 0, step = (uint32_t)(((uint64_t)hz << 16) / rate);
    unsigned long frames = (unsigned long)ms * rate / 1000;
    while (frames) {
        unsigned n = frames > 256 ? 256 : (unsigned)frames;
        for (unsigned i = 0; i < n; i++) {
            int16_t s = tri_sine(phase, amp);
            phase += step;
            if (nch == 2) buf[2 * i] = buf[2 * i + 1] = s; else buf[i] = s;
        }
        if (put(buf, n * 2 * (unsigned)nch)) return -1;
        frames -= n;
        total_frames += n;
    }
    return 0;
}

static int tone(unsigned hz, unsigned ms, int amp) { return tone_ex(48000, 2, hz, ms, amp); }

static unsigned le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }
static unsigned le16(const uint8_t *p) { return p[0] | p[1] << 8; }

static int play_wav(const char *path)
{
    int fd = sys_open(path, NTOS_O_READ);
    if (fd < 0) { printf("play: cannot open %s (%d)\n", path, fd); return 1; }
    uint8_t h[12], ch[8];
    if (sys_read(fd, h, 12) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) { printf("play: not a WAV file\n"); return 1; }
    unsigned rate = 0, nch = 0, bits = 0, fmt = 0;
    for (;;) {                                              /* walk the chunks up to "data" */
        if (sys_read(fd, ch, 8) != 8) { printf("play: no data chunk\n"); return 1; }
        unsigned len = le32(ch + 4);
        if (!memcmp(ch, "fmt ", 4)) {
            uint8_t f[16];
            if (len < 16 || sys_read(fd, f, 16) != 16) { printf("play: bad fmt chunk\n"); return 1; }
            fmt = le16(f); nch = le16(f + 2); rate = le32(f + 4); bits = le16(f + 14);
            for (unsigned skip = len - 16 + (len & 1); skip; ) { uint8_t t[32]; unsigned c = skip > 32 ? 32 : skip; if (sys_read(fd, t, c) <= 0) break; skip -= c; }
        } else if (!memcmp(ch, "data", 4)) {
            if (fmt != 1 || (bits != 16 && bits != 8) || (nch != 1 && nch != 2) || rate < 8000 || rate > 48000) {
                printf("play: unsupported format (tag %u, %u ch, %u bit, %u Hz)\n", fmt, nch, bits, rate);
                return 1;
            }
            out_fd = sys_audio_open(rate, (int)nch);
            if (out_fd < 0) { printf("play: no audio device (%d)\n", out_fd); return 1; }
            uint8_t in[1024];
            int16_t pcm[1024];
            unsigned left = len;
            while (left) {
                unsigned want = left > sizeof in ? (unsigned)sizeof in : left;
                long k = sys_read(fd, in, want);
                if (k <= 0) break;
                left -= (unsigned)k;
                unsigned frame = nch * bits / 8;
                unsigned n = (unsigned)k / frame * frame;
                if (bits == 16) { memcpy(pcm, in, n); if (put(pcm, n)) return 1; }
                else {
                    for (unsigned i = 0; i < n; i++) pcm[i] = (int16_t)(((int)in[i] - 128) << 8);
                    if (put(pcm, n * 2)) return 1;
                }
                total_frames += n / frame;
            }
            return 0;
        } else {
            for (unsigned skip = len + (len & 1); skip; ) { uint8_t t[32]; unsigned c = skip > 32 ? 32 : skip; if (sys_read(fd, t, c) <= 0) return 1; skip -= c; }
        }
    }
}

static int record(unsigned seconds)
{
    int fd = sys_audio_capture(48000, 2);
    if (fd < 0) { printf("play: no input device (%d)\n", fd); sys_debug_log("NTOS: rec FAIL no device"); return 1; }
    int16_t buf[512];
    unsigned long frames = 0, cross = 0, want = (unsigned long)seconds * 48000;
    int peak = 0, prev = 0;
    uint64_t t0 = sys_time_ms();
    while (frames < want) {
        long n = sys_audio_read(fd, buf, sizeof buf);
        if (n <= 0) break;
        for (long i = 0; i < n / 4; i++) {
            int v = buf[2 * i];
            if (v < 0 ? -v > peak : v > peak) peak = v < 0 ? -v : v;
            if (prev < 0 && v >= 0) cross++;
            prev = v;
        }
        frames += (unsigned long)n / 4;
    }
    unsigned ms = (unsigned)(sys_time_ms() - t0);
    struct ntos_audio_status as;
    int bad = sys_audio_status(fd, &as) != 0 || as.written < frames || as.played != frames;
    sys_close(fd);
    char m[96];
    snprintf(m, sizeof m, bad ? "NTOS: rec FAIL status" : "NTOS: rec ok frames=%lu ms=%u hz=%lu peak=%d", frames, ms, frames ? cross * 48000 / frames : 0, peak);
    sys_debug_log(m);
    return bad;
}

int main(int argc, char **argv)
{
    int rc = 0;
    if (argc >= 2 && !strcmp(argv[1], "rec")) return record(argc >= 3 ? (unsigned)atoi(argv[2]) : 1);
    if (argc >= 4 && !strcmp(argv[1], "-t")) {
        out_fd = sys_audio_open(48000, 2);
        if (out_fd < 0) { printf("play: no audio device (%d)\n", out_fd); sys_debug_log("NTOS: play FAIL no device"); return 1; }
        if (argc >= 5) sys_audio_volume(out_fd, atoi(argv[4]));
        rc = tone((unsigned)atoi(argv[2]), (unsigned)atoi(argv[3]), 16000);
    } else if (argc >= 6 && !strcmp(argv[1], "-mkwav")) {          /* -mkwav FILE HZ MS RATE: write a mono 16-bit test WAV */
        unsigned hz = (unsigned)atoi(argv[3]), ms = (unsigned)atoi(argv[4]), rate = (unsigned)atoi(argv[5]);
        unsigned frames = ms * rate / 1000, bytes = frames * 2;
        uint8_t h[44] = { 'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0, 1,0, 1,0, 0,0,0,0, 0,0,0,0, 2,0, 16,0, 'd','a','t','a' };
        unsigned riff = 36 + bytes, br = rate * 2;
        memcpy(h + 4, &riff, 4); memcpy(h + 24, &rate, 4); memcpy(h + 28, &br, 4); memcpy(h + 40, &bytes, 4);
        int fd = sys_open(argv[2], NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
        if (fd < 0) return 1;
        sys_write(fd, h, 44);
        uint32_t phase = 0, step = (uint32_t)(((uint64_t)hz << 16) / rate);
        for (unsigned f = 0; f < frames; ) {
            int16_t buf[256];
            unsigned n = frames - f > 256 ? 256 : frames - f;
            for (unsigned i = 0; i < n; i++) { buf[i] = tri_sine(phase, 16000); phase += step; }
            sys_write(fd, buf, n * 2);
            f += n;
        }
        sys_close(fd);
        return 0;
    } else if (argc >= 4 && !strcmp(argv[1], "-dc")) {            /* -dc VALUE MS: constant sample value (tests saturation) */
        out_fd = sys_audio_open(48000, 2);
        if (out_fd < 0) return 1;
        int16_t buf[512];
        for (int i = 0; i < 512; i++) buf[i] = (int16_t)atoi(argv[2]);
        for (unsigned f = (unsigned)atoi(argv[3]) * 48; f && !rc; ) { unsigned n = f > 256 ? 256 : f; rc = put(buf, n * 4); f -= n; total_frames += n; }
    } else if (argc >= 5 && !strcmp(argv[1], "-m")) {            /* -m RATE HZ MS [VOL]: mono tone at a lower rate (exercises the resampler) */
        out_fd = sys_audio_open((uint32_t)atoi(argv[2]), 1);
        if (out_fd < 0) { printf("play: no audio device (%d)\n", out_fd); return 1; }
        if (argc >= 6) sys_audio_volume(out_fd, atoi(argv[5]));
        rc = tone_ex((unsigned)atoi(argv[2]), 1, (unsigned)atoi(argv[3]), (unsigned)atoi(argv[4]), 16000);
    } else if (argc >= 2 && !strcmp(argv[1], "-chime")) {
        out_fd = sys_audio_open(48000, 2);
        if (out_fd < 0) return 1;
        rc = tone(660, 110, 9000) || tone(880, 160, 9000);
    } else if (argc >= 2) {
        rc = play_wav(argv[1]);
        if (out_fd < 0) return 1;
    } else {
        printf("usage: play FILE.wav | play -t HZ MS [VOL] | play -chime\n");
        return 2;
    }
    sys_sleep_ms(250);                                      /* let the mixer play out what is queued */
    if (!rc && out_fd >= 0) {                               /* SYS_AUDIO_STATUS: the ring (100 ms) must have drained */
        struct ntos_audio_status as;
        if (sys_audio_status(out_fd, &as) != 0 || as.written != total_frames || as.played + as.queued != as.written ||
            as.queued > (as.rate != 48000) || as.capacity != as.rate / 10 || as.room != as.capacity - as.queued) {
            printf("play: bad audio status written=%lu played=%lu queued=%u room=%u cap=%u rate=%u\n",
                   (unsigned long)as.written, (unsigned long)as.played, as.queued, as.room, as.capacity, as.rate);
            rc = 1;
        }
    }
    sys_close(out_fd);
    char m[64];
    snprintf(m, sizeof m, rc ? "NTOS: play FAIL" : "NTOS: play ok frames=%lu", total_frames);
    sys_debug_log(m);
    return rc ? 1 : 0;
}
