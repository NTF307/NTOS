# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Reads a PDF written by the browser's Print to PDF (raster pages: Flate image strips with PNG predictors), checks it and writes each page as a
PPM next to it (page1.ppm, ...). Usage: python host/pdfcheck.py FILE.pdf [OUTDIR]"""
import re, sys, zlib
from pathlib import Path

def objs(data):
    xref = int(re.search(rb"startxref\n(\d+)\n%%EOF", data).group(1))
    n = int(re.match(rb"xref\n0 (\d+)\n", data[xref:]).group(1))
    off = [int(data[xref + len(f"xref\n0 {n}\n") + 20 * i:][:10]) for i in range(n)]
    return n, off

def unpredict(raw, w, h):
    row = w * 3 + 1
    out = bytearray(w * 3 * h)
    for y in range(h):
        f = raw[y * row]
        line = bytearray(raw[y * row + 1:(y + 1) * row])
        prev = out[(y - 1) * w * 3:y * w * 3] if y else bytearray(w * 3)
        for i in range(len(line)):
            a = line[i - 3] if (f == 1 and i >= 3) else 0
            line[i] = (line[i] + (a if f == 1 else prev[i] if f == 2 else 0)) & 255
        out[y * w * 3:(y + 1) * w * 3] = line
    return bytes(out)

def main():
    data = Path(sys.argv[1]).read_bytes()
    outd = Path(sys.argv[2]) if len(sys.argv) > 2 else Path(sys.argv[1]).parent
    n, off = objs(data)
    pages = [i for i in range(1, n) if data[off[i]:].split(b"\n", 2)[1].startswith(b"<< /Type /Page ")]
    for pi, pid in enumerate(pages, 1):
        body = data[off[pid]:data[off[pid]:].index(b"endobj") + off[pid]]
        content = int(re.search(rb"/Contents (\d+) 0 R", body).group(1))
        cs = data[off[content]:]
        cs = cs[cs.index(b"stream\n") + 7:cs.index(b"endstream")]
        strips = re.findall(rb"q ([\d.]+) 0 0 ([\d.]+) ([\d.]+) ([\d.]+) cm /I(\d+) Do Q", cs)
        imgs = dict((int(k), int(v)) for k, v in re.findall(rb"/I(\d+) (\d+) 0 R", body))
        rows = b""
        w = 0
        for s in strips:
            o = off[imgs[int(s[4])]]
            hd = data[o:data[o:].index(b"stream\n") + o]
            w, h = (int(re.search(rb"/%s (\d+)" % k, hd).group(1)) for k in (b"Width", b"Height"))
            ln = int(re.search(rb"/Length (\d+)", hd).group(1))
            raw = zlib.decompress(data[o + len(hd) + 7:o + len(hd) + 7 + ln])
            assert len(raw) == (w * 3 + 1) * h, (len(raw), w, h)
            rows += unpredict(raw, w, h)
        H = len(rows) // (w * 3)
        (outd / f"page{pi}.ppm").write_bytes(b"P6\n%d %d\n255\n" % (w, H) + rows)
        print(f"page {pi}: {len(strips)} strips, {w}x{H}, {len(set(rows[i:i+3] for i in range(0, len(rows), 3)))} colours")

main()
