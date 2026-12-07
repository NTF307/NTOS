#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Build and run the hosted tests of the browser engine (browser/): parsers, cascade, layout goldens, inflate, fuzzing.

    python host/build_browser.py             build + run (ASan/UBSan when available)
    python host/build_browser.py --no-run    build only
    python host/build_browser.py --fuzz [N [target]]   mutation fuzzing, N inputs per target (default 20000), fixed seeds
"""
import gzip
import random
import struct
import subprocess
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_net as bn  # noqa: E402

ROOT = bn.ROOT


def make_fixtures(d):
    """Python-encoded gzip/zlib/raw-deflate files for the encoding tests (deterministic)."""
    d.mkdir(parents=True, exist_ok=True)
    rnd = random.Random(7)
    words = ["alpha", "beta", "gamma", "<div>", "</div>", "hello", "world", "NTOS", "\n", "  "]
    payloads = {
        "empty": b"",
        "hello": b"hello, world",
        "text": " ".join(rnd.choice(words) for _ in range(30000)).encode(),
        "rand": bytes(rnd.getrandbits(8) for _ in range(70000)),
        "zeros": bytes(300000),
    }
    def chunk(t, b):
        return struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b) & 0xFFFFFFFF)
    rows = b"".join(b"\x00" + bytes([200, 30, 30, 255]) * 2 + b"" for _ in range(2))   # 2x2 RGBA, filter 0
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")
    (d / "tiny.png").write_bytes(png)
    for name, data in payloads.items():
        (d / (name + ".raw")).write_bytes(data)
        for lvl in (0, 1, 6, 9):
            (d / f"{name}.l{lvl}.gz").write_bytes(gzip.compress(data, lvl, mtime=0))
            (d / f"{name}.l{lvl}.zz").write_bytes(zlib.compress(data, lvl))
            c = zlib.compressobj(lvl, zlib.DEFLATED, -15)
            (d / f"{name}.l{lvl}.df").write_bytes(c.compress(data) + c.flush())
        # gzip with every optional header field (FEXTRA, FNAME, FCOMMENT, FHCRC)
        c = zlib.compressobj(6, zlib.DEFLATED, -15)
        body = c.compress(data) + c.flush()
        hdr = b"\x1f\x8b\x08" + bytes([4 | 8 | 16 | 2]) + struct.pack("<IBB", 0, 0, 3)
        hdr += struct.pack("<H", 5) + b"extra" + b"name.txt\0" + b"a comment\0"
        hdr += struct.pack("<H", zlib.crc32(hdr) & 0xFFFF)
        (d / (name + ".full.gz")).write_bytes(hdr + body + struct.pack("<II", zlib.crc32(data), len(data) & 0xFFFFFFFF))


def main():
    san = bn.pick_sanitizers()
    bn.OUT.mkdir(parents=True, exist_ok=True)
    exe = bn.OUT / "browser_test.exe"
    bdir = ROOT / "browser"
    srcs = sorted(bdir.glob("*.c")) + sorted((bdir / "test").glob("*.c"))
    gui = [ROOT / "gui" / p for p in ("font.c", "fontdata.c", "draw.c", "theme.c", "image/inflate.c", "image/image.c", "image/bmp.c", "image/png.c", "image/jpeg.c", "image/webp.c", "image/pngenc.c")]
    gui = [g for g in gui if g.exists()]
    bn.run([bn.tool("clang"), *bn.hosted_flags(san), "-I", str(ROOT / "gui"), *srcs, *gui, "-o", exe])
    if "--no-run" in sys.argv:
        return 0
    env = bn.asan_env() if san and "address" in " ".join(san) else None
    fix = bn.OUT / "bfix"
    make_fixtures(fix)
    # --fuzz [N [target]] runs only the fuzzer (default 20000 inputs per target); -v is passed through, as are --fuzz-from / --fuzz-one
    args = [a for a in sys.argv[1:] if a != "--no-run"]
    return subprocess.run([str(exe), str(bdir / "test"), str(fix), *args], env=env).returncode


if __name__ == "__main__":
    sys.exit(main())
