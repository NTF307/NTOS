#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Render an HTML file with the browser engine to a PNG (host build, no network, images show as boxes).

    python host/render_page.py page.html out.png [width [height]]
"""
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_net as bn  # noqa: E402

ROOT = bn.ROOT


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    bn.OUT.mkdir(parents=True, exist_ok=True)
    exe = bn.OUT / "render_page.exe"
    bdir = ROOT / "browser"
    srcs = sorted(p for p in bdir.glob("*.c"))
    gui = [ROOT / "gui" / p for p in ("font.c", "fontdata.c", "draw.c", "theme.c", "image/inflate.c", "image/image.c", "image/bmp.c", "image/png.c", "image/jpeg.c", "image/webp.c")]
    gui = [g for g in gui if g.exists()]
    bn.run([bn.tool("clang"), *bn.hosted_flags([]), "-I", str(ROOT / "gui"), *srcs, *gui, ROOT / "host" / "render_page.c", "-o", exe])
    ppm = Path(sys.argv[2]).with_suffix(".ppm")
    r = subprocess.run([str(exe), sys.argv[1], str(ppm), *sys.argv[3:5]])
    if r.returncode:
        return r.returncode
    from PIL import Image
    Image.open(ppm).save(sys.argv[2])
    ppm.unlink()
    return 0


if __name__ == "__main__":
    sys.exit(main())
