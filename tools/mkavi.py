# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Builds small AVI files for the video player: MJPEG video (Pillow) + PCM or IMA-ADPCM audio, all synthetic
(an animated scene and a short tune), so the demo clip and the test fixtures need no source footage.

  python tools/mkavi.py OUT.avi [--w 256 --h 144 --fps 10 --secs 4 --quality 30 --audio adpcm|pcm8|pcm16|none
                                 --rate 8000 --channels 1]
  python tools/mkavi.py --fixtures DIR      the files host/test_apps.c expects
"""
import argparse
import io
import math
import struct
import sys
from pathlib import Path

from PIL import Image, ImageDraw

STEP = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
        107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
        876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428,
        4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
        22385, 24623, 27086, 29794, 32767]
ADJ = [-1, -1, -1, -1, 2, 4, 6, 8]


def clamp(v, lo, hi):
    return lo if v < lo else hi if v > hi else v


class Ima:
    def __init__(self, first):
        self.pred = first
        self.idx = 0

    def enc(self, s):
        step = STEP[self.idx]
        diff = s - self.pred
        nib = 0
        if diff < 0:
            nib = 8
            diff = -diff
        d = step >> 3
        if diff >= step:
            nib |= 4; diff -= step; d += step
        if diff >= step >> 1:
            nib |= 2; diff -= step >> 1; d += step >> 1
        if diff >= step >> 2:
            nib |= 1; d += step >> 2
        self.pred = clamp(self.pred - d if nib & 8 else self.pred + d, -32768, 32767)
        self.idx = clamp(self.idx + ADJ[nib & 7], 0, 88)
        return nib


def adpcm_block(chans, block):
    """chans: per-channel sample lists of equal length n = frames per block -> block bytes"""
    ch = len(chans)
    st = [Ima(c[0]) for c in chans]
    out = bytearray()
    for c in range(ch):
        out += struct.pack("<hBB", chans[c][0], 0, 0)
    n = len(chans[0])
    if ch == 1:
        nib = [st[0].enc(s) for s in chans[0][1:]]
        for i in range(0, len(nib), 2):
            out.append(nib[i] | nib[i + 1] << 4)
    else:
        nib = [[st[c].enc(s) for s in chans[c][1:]] for c in range(2)]
        for g in range(0, n - 1, 8):
            for c in range(2):
                for k in range(4):
                    out.append(nib[c][g + 2 * k] | nib[c][g + 2 * k + 1] << 4)
    assert len(out) == block, (len(out), block)
    return bytes(out)


def tune(rate, secs, channels):
    """a short arpeggio; returns per-channel int lists"""
    notes = [262, 330, 392, 523, 392, 330, 262, 196]
    total = int(rate * secs)
    per = max(1, total // (len(notes) * 2))
    chans = [[0] * total for _ in range(channels)]
    for i in range(total):
        n = notes[(i // per) % len(notes)]
        env = 1.0 - ((i % per) / per) * 0.85
        v = int(9000 * env * math.sin(2 * math.pi * n * i / rate))
        for c in range(channels):
            chans[c][i] = v if c == 0 else int(v * 0.7)
    return chans


def frame_image(w, h, i, n):
    t = i / max(1, n - 1)
    img = Image.new("RGB", (w, h))
    d = ImageDraw.Draw(img)
    for y in range(h):
        k = y / h
        d.line([(0, y), (w, y)], fill=(int(30 + 60 * k), int(40 + 90 * (1 - k) * (0.6 + 0.4 * t)), int(110 + 80 * k)))
    bx = int((w - 40) * (0.5 + 0.5 * math.sin(t * math.pi * 2)))
    by = int(h * 0.55 + h * 0.2 * math.cos(t * math.pi * 4))
    r = max(6, h // 8)
    d.ellipse([bx, by, bx + 2 * r, by + 2 * r], fill=(240, 90, 60))
    d.rectangle([0, h - h // 6, w, h], fill=(25, 22, 24))
    d.rectangle([4, h - h // 6 + 2, 4 + int((w - 8) * t), h - 3], fill=(240, 240, 230))
    d.text((6, 6), "NTOS %02d" % i, fill=(255, 255, 255))
    return img


def jpeg(img, q):
    b = io.BytesIO()
    img.save(b, "JPEG", quality=q, optimize=True, subsampling=2)      # 4:2:0
    return b.getvalue()


def chunk(cc, data):
    pad = b"\0" if len(data) & 1 else b""
    return cc + struct.pack("<I", len(data)) + data + pad


def lst(kind, body):
    return b"LIST" + struct.pack("<I", len(body) + 4) + kind + body


def build(w, h, fps, secs, q, audio, rate, channels, handler=b"MJPG"):
    n = max(1, int(round(fps * secs)))
    frames = [jpeg(frame_image(w, h, i, n), q) for i in range(n)]
    achunks = []
    afmt = None
    if audio != "none":
        dur = n / fps
        total = int(rate * dur)
        pcm = tune(rate, dur, channels)
        if audio == "adpcm":
            block = 256 * channels
            fpb = (block - 4 * channels) * 8 // (4 * channels) + 1
            per_frame = max(1, int(round(rate / fps / fpb)))          # blocks per video frame
            nblocks = (total + fpb - 1) // fpb
            blocks = []
            for b in range(nblocks):
                part = [c[b * fpb:(b + 1) * fpb] for c in pcm]
                part = [p + [0] * (fpb - len(p)) for p in part]
                blocks.append(adpcm_block(part, block))
            for i in range(n):
                achunks.append(b"".join(blocks[i * nblocks // n:(i + 1) * nblocks // n]))
            afmt = struct.pack("<HHIIHHHH", 0x11, channels, rate, rate * block // fpb, block, 4, 2, fpb)
        else:
            bits = 8 if audio == "pcm8" else 16
            raw = bytearray()
            for i in range(total):
                for c in range(channels):
                    s = pcm[c][i]
                    raw += bytes([(s >> 8) + 128 & 255]) if bits == 8 else struct.pack("<h", s)
            bpf = channels * bits // 8
            per = int(rate / fps) * bpf
            for i in range(n):
                achunks.append(bytes(raw[i * per:(i + 1) * per]) if i < n - 1 else bytes(raw[i * per:]))
            afmt = struct.pack("<HHIIHH", 1, channels, rate, rate * bpf, bpf, bits)
    movi = b""
    idx = b""
    off = 4
    for i in range(n):
        c = chunk(b"00dc", frames[i])
        idx += b"00dc" + struct.pack("<III", 0x10, off, len(frames[i]))
        movi += c; off += len(c)
        if achunks:
            c = chunk(b"01wb", achunks[i])
            idx += b"01wb" + struct.pack("<III", 0, off, len(achunks[i]))
            movi += c; off += len(c)
    us = int(round(1000000 / fps))
    avih = struct.pack("<IIIIIIIIIIIIII", us, 0, 0, 0x10, n, 0, 2 if afmt else 1, 0, w, h, 0, 0, 0, 0)
    strh_v = struct.pack("<4s4sIHHIIIIIIIIhhhh", b"vids", handler, 0, 0, 0, 0, 1, int(round(fps)), 0, n, 0, 0xFFFFFFFF, 0, 0, 0, w, h)
    strf_v = struct.pack("<IiiHH4sIiiII", 40, w, h, 1, 24, b"MJPG", w * h * 3, 0, 0, 0, 0)
    hdrl = chunk(b"avih", avih) + lst(b"strl", chunk(b"strh", strh_v) + chunk(b"strf", strf_v))
    if afmt:
        scale = {"adpcm": (256 * channels, rate * 256 * channels // ((256 * channels - 4 * channels) * 8 // (4 * channels) + 1)),
                 "pcm8": (channels, rate * channels), "pcm16": (2 * channels, rate * 2 * channels)}[audio]
        alen = sum(len(a) for a in achunks) // scale[0]
        strh_a = struct.pack("<4sIIHHIIIIIIIIhhhh", b"auds", 0, 0, 0, 0, 0, scale[0], scale[1], 0, alen, 0, 0xFFFFFFFF, scale[0], 0, 0, 0, 0)
        hdrl += lst(b"strl", chunk(b"strh", strh_a) + chunk(b"strf", afmt))
    body = lst(b"hdrl", hdrl) + lst(b"movi", movi) + chunk(b"idx1", idx)
    return b"RIFF" + struct.pack("<I", len(body) + 4) + b"AVI " + body


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out", nargs="?")
    ap.add_argument("--w", type=int, default=256)
    ap.add_argument("--h", type=int, default=144)
    ap.add_argument("--fps", type=float, default=10)
    ap.add_argument("--secs", type=float, default=4)
    ap.add_argument("--quality", type=int, default=30)
    ap.add_argument("--audio", default="adpcm", choices=["adpcm", "pcm8", "pcm16", "none"])
    ap.add_argument("--rate", type=int, default=8000)
    ap.add_argument("--channels", type=int, default=1)
    ap.add_argument("--fixtures")
    a = ap.parse_args()
    if a.fixtures:
        d = Path(a.fixtures)
        d.mkdir(parents=True, exist_ok=True)
        (d / "clip_adpcm.avi").write_bytes(build(64, 48, 10, 2, 60, "adpcm", 11025, 1))
        (d / "clip_adpcm_st.avi").write_bytes(build(64, 48, 10, 1, 60, "adpcm", 22050, 2))
        (d / "clip_pcm16.avi").write_bytes(build(48, 32, 10, 1, 60, "pcm16", 8000, 2))
        (d / "clip_pcm8.avi").write_bytes(build(48, 32, 10, 1, 60, "pcm8", 8000, 1))
        (d / "clip_silent.avi").write_bytes(build(48, 32, 10, 1, 60, "none", 8000, 1))
        (d / "clip_wide.avi").write_bytes(build(160, 90, 12, 2, 50, "adpcm", 8000, 1))
        return
    if not a.out:
        ap.error("OUT.avi or --fixtures")
    data = build(a.w, a.h, a.fps, a.secs, a.quality, a.audio, a.rate, a.channels)
    Path(a.out).write_bytes(data)
    print(a.out, len(data), "bytes")


if __name__ == "__main__":
    sys.exit(main())
