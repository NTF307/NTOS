#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Build and run the hosted tests of the browser engine (browser/): parsers, cascade, layout goldens, inflate, fuzzing.

    python host/build_browser.py             build + run (ASan/UBSan when available)
    python host/build_browser.py --no-run    build only
"""
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_net as bn  # noqa: E402

ROOT = bn.ROOT


def main():
    san = bn.pick_sanitizers()
    bn.OUT.mkdir(parents=True, exist_ok=True)
    exe = bn.OUT / "browser_test.exe"
    bdir = ROOT / "browser"
    srcs = sorted(bdir.glob("*.c")) + sorted((bdir / "test").glob("*.c"))
    gui = [ROOT / "gui" / p for p in ("font.c", "fontdata.c", "draw.c", "theme.c", "image/inflate.c", "image/image.c", "image/bmp.c", "image/png.c", "image/jpeg.c")]
    gui = [g for g in gui if g.exists()]
    bn.run([bn.tool("clang"), *bn.hosted_flags(san), "-I", str(ROOT / "gui"), *srcs, *gui, "-o", exe])
    if "--no-run" in sys.argv:
        return 0
    env = bn.asan_env() if san and "address" in " ".join(san) else None
    return subprocess.run([str(exe), str(bdir / "test"), *[a for a in sys.argv[1:] if a == "-v"]], env=env).returncode


if __name__ == "__main__":
    sys.exit(main())
