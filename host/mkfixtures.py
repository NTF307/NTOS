# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Generate the extra image-viewer fixtures (progressive JPEG, damaged PNG, text posing as PNG)."""
import sys
from pathlib import Path

from PIL import Image

HERE = Path(__file__).resolve().parent


def make(out: Path):
    out.mkdir(parents=True, exist_ok=True)
    Image.open(HERE / "testdata" / "photo.jpg").convert("RGB").save(out / "progressive.jpg", progressive=True, quality=85)
    png = (HERE / "testdata" / "png_rgba8_64x48.png").read_bytes()
    (out / "broken.png").write_bytes(png[: len(png) // 2])
    (out / "notanimage.png").write_text("This is just a text file with a .png name.\n")
    return out


if __name__ == "__main__":
    make(Path(sys.argv[1]))
