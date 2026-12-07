# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Generates the WebP test vectors in host/testdata/webp (needs Pillow built with WebP): for each case <name>.webp, made by libwebp through Pillow,
and <name>.png, what libwebp decodes it to (RGBA). The browser tests decode both and compare: lossless must match exactly, lossy within a tolerance
(the names starting with ll_ are lossless, lo_ lossy). Run: python host/webpgen.py. The files are small and committed; this script is only
needed to change them."""
import io
import random
from pathlib import Path

from PIL import Image, ImageDraw

HERE = Path(__file__).resolve().parent
OUT = HERE / "testdata" / "webp"


def photo(w, h, x0=40, y0=30):
    im = Image.open(HERE / "testdata" / "photo.jpg").convert("RGB")
    return im.crop((x0, y0, x0 + w, y0 + h))


def cases():
    rnd = random.Random(7)
    g = Image.new("RGB", (64, 48))
    g.putdata([(x * 4, y * 5, (x + y) * 2) for y in range(48) for x in range(64)])
    yield "ll_grad", g, dict(lossless=True, method=4)
    a = Image.new("RGBA", (40, 40))
    a.putdata([(x * 6, 255 - y * 6, (x ^ y) * 7 & 255, min(255, x * 7 + y * 3)) for y in range(40) for x in range(40)])
    yield "ll_alpha", a, dict(lossless=True, exact=True)
    for n in (2, 4, 16, 200):
        p = Image.new("RGB", (37, 21))
        cols = [(rnd.randrange(256), rnd.randrange(256), rnd.randrange(256)) for _ in range(n)]
        p.putdata([cols[(x * 3 + y * 5 + (x * y) // 7) % n] for y in range(21) for x in range(37)])
        yield "ll_pal%d" % n, p, dict(lossless=True, method=6)
    nz = Image.new("RGB", (24, 24))
    nz.putdata([(rnd.randrange(256), rnd.randrange(256), rnd.randrange(256)) for _ in range(24 * 24)])
    yield "ll_noise", nz, dict(lossless=True)
    for i, (w, h) in enumerate(((1, 1), (3, 2), (17, 5), (100, 1), (1, 60))):
        s = Image.new("RGBA", (w, h))
        s.putdata([(rnd.randrange(256), rnd.randrange(40), 200, 255 if i % 2 else rnd.randrange(256)) for _ in range(w * h)])
        yield "ll_size%dx%d" % (w, h), s, dict(lossless=True, exact=True)
    t = Image.new("RGB", (128, 40), (250, 250, 240))
    d = ImageDraw.Draw(t)
    for i in range(6):
        d.text((4 + i * 3, 3 + i * 6), "WebP lossless text %d" % i, fill=(10 * i, 40, 120))
    d.rectangle((90, 5, 120, 35), outline=(200, 0, 0))
    yield "ll_text", t, dict(lossless=True, method=6)
    yield "ll_photo", photo(96, 64), dict(lossless=True, method=6, quality=100)
    yield "ll_photo_q0", photo(96, 64, 10, 10), dict(lossless=True, method=0, quality=0)
    yield "ll_photo_big", photo(200, 150, 0, 0), dict(lossless=True, method=4, quality=75)
    # lossy
    yield "lo_photo", photo(96, 64), dict(quality=80)
    yield "lo_photo_odd", photo(75, 53, 20, 20), dict(quality=60, method=6)
    yield "lo_photo_q95", photo(64, 48, 100, 40), dict(quality=95)
    yield "lo_photo_q10", photo(80, 80, 30, 0), dict(quality=10)
    yield "lo_grad", g, dict(quality=75)
    yield "lo_flat", Image.new("RGB", (48, 32), (30, 90, 160)), dict(quality=80)
    yield "lo_tiny", photo(3, 2, 50, 50), dict(quality=80)
    yield "lo_alpha", a, dict(quality=75, alpha_quality=100)
    yield "lo_alpha_q", a, dict(quality=75, alpha_quality=40)
    yield "lo_filter", photo(96, 64, 5, 50), dict(quality=50, sns_strength=100, filter_strength=100, filter_sharpness=3)
    yield "lo_simple", photo(96, 64, 5, 50), dict(quality=50, method=0)
    yield "lo_big", photo(200, 150, 0, 0), dict(quality=70, method=4)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    for name, im, kw in cases():
        b = io.BytesIO()
        im.save(b, "WEBP", **kw)
        data = b.getvalue()
        dec = Image.open(io.BytesIO(data)).convert("RGBA")
        (OUT / (name + ".webp")).write_bytes(data)
        dec.save(OUT / (name + ".png"), optimize=True)
        print("%-16s %5d bytes %dx%d" % (name, len(data), im.width, im.height))


if __name__ == "__main__":
    main()
