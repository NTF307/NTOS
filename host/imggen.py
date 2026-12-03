# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Test image generation (Pillow + hand-written PNG/BMP encoders).
import warnings
warnings.filterwarnings("ignore")

Each case yields (name, file_bytes, expected_argb_bytes_or_None, kind) where kind is
'exact' (lossless, bytes must match), 'jpeg-444'/'jpeg-sub' (tolerance vs Pillow) or
'unsupported' (decoder must return an error, not crash).
Expected data is straight ARGB little-endian (b, g, r, a per pixel).
"""
import io
import random
import struct
import zlib

from PIL import Image, ImageDraw


def argb(px):
    return b"".join(bytes((b, g, r, a)) for (r, g, b, a) in px)


# ---------------------------------------------------------------- PNG encoder
def _chunk(t, d):
    return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & (2**32 - 1))


def _pack_rows(samples, w, h, bd, nch):
    """samples[y][x*nch + c] -> list of row byte strings"""
    rows = []
    for y in range(h):
        r = samples[y]
        if bd == 8:
            rows.append(bytes(r))
        elif bd == 16:
            rows.append(b"".join(struct.pack(">H", v) for v in r))
        else:
            out, acc, n = bytearray(), 0, 0
            for v in r:
                acc = (acc << bd) | v
                n += bd
                if n == 8:
                    out.append(acc); acc = n = 0
            if n:
                out.append(acc << (8 - n))
            rows.append(bytes(out))
    return rows


def _filter_rows(rows, bpp, mode, rnd):
    out, prev = bytearray(), bytes(len(rows[0]))
    for r in rows:
        f = mode if mode < 5 else rnd.randrange(5)
        out.append(f)
        for i, v in enumerate(r):
            a = r[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 0: p = 0
            elif f == 1: p = a
            elif f == 2: p = b
            elif f == 3: p = (a + b) >> 1
            else:
                pp = a + b - c
                pa, pb, pc = abs(pp - a), abs(pp - b), abs(pp - c)
                p = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
            out.append((v - p) & 255)
        prev = r
    return bytes(out)


ADAM7 = [(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)]


def png_encode(samples, w, h, ct, bd, nch, interlace=False, filt=5, plte=None, trns=None,
               idat_split=0, seed=1):
    rnd = random.Random(seed)
    bpp = max(1, nch * bd // 8)
    if not interlace:
        rows = _pack_rows(samples, w, h, bd, nch)
        raw = _filter_rows(rows, bpp, filt, rnd)
    else:
        raw = b""
        for (x0, y0, dx, dy) in ADAM7:
            xs = list(range(x0, w, dx)); ys = list(range(y0, h, dy))
            if not xs or not ys:
                continue
            sub = [[v for x in xs for v in samples[y][x * nch:(x + 1) * nch]] for y in ys]
            raw += _filter_rows(_pack_rows(sub, len(xs), len(ys), bd, nch), bpp, filt, rnd)
    z = zlib.compress(raw, 6)
    ih = struct.pack(">IIBBBBB", w, h, bd, ct, 0, 0, 1 if interlace else 0)
    out = b"\x89PNG\r\n\x1a\n" + _chunk(b"IHDR", ih)
    if plte is not None:
        out += _chunk(b"PLTE", b"".join(bytes(c[:3]) for c in plte))
    if trns is not None:
        out += _chunk(b"tRNS", trns)
    out += _chunk(b"tEXt", b"Comment\0ntos test")
    if idat_split:
        for i in range(0, len(z), idat_split):
            out += _chunk(b"IDAT", z[i:i + idat_split])
    else:
        out += _chunk(b"IDAT", z)
    return out + _chunk(b"IEND", b"")


def _scale(v, bd):
    return v if bd == 8 else v * 255 // ((1 << bd) - 1) if bd < 8 else v >> 8


def png_cases(rnd):
    W, H = 23, 17
    for interlace in (False, True):
        for filt in (0, 1, 2, 3, 4, 5):
            tag = f"i{int(interlace)}f{filt}"
            # gray
            for bd in (1, 2, 4, 8, 16):
                mx = (1 << bd) - 1
                s = [[rnd.randrange(mx + 1) for _ in range(W)] for _ in range(H)]
                exp = argb([(_scale(v, bd),) * 3 + (255,) for r in s for v in r])
                yield f"png_gray{bd}_{tag}", png_encode(s, W, H, 0, bd, 1, interlace, filt), exp, "exact"
            # gray with tRNS key
            s = [[rnd.randrange(4) for _ in range(W)] for _ in range(H)]
            exp = argb([((v * 85,) * 3 + (0 if v == 2 else 255,)) for r in s for v in r])
            yield f"png_gray2_trns_{tag}", png_encode(s, W, H, 0, 2, 1, interlace, filt, trns=struct.pack(">H", 2)), exp, "exact"
            # rgb
            for bd in (8, 16):
                mx = (1 << bd) - 1
                s = [[rnd.randrange(mx + 1) for _ in range(W * 3)] for _ in range(H)]
                exp = argb([(_scale(r[x * 3], bd), _scale(r[x * 3 + 1], bd), _scale(r[x * 3 + 2], bd), 255)
                            for r in s for x in range(W)])
                yield f"png_rgb{bd}_{tag}", png_encode(s, W, H, 2, bd, 3, interlace, filt, idat_split=97), exp, "exact"
            # rgb with tRNS colour key (8 bit)
            s = [[rnd.choice((10, 200)) for _ in range(W * 3)] for _ in range(H)]
            exp = argb([(r[x * 3], r[x * 3 + 1], r[x * 3 + 2], 0 if (r[x * 3], r[x * 3 + 1], r[x * 3 + 2]) == (10, 10, 10) else 255)
                        for r in s for x in range(W)])
            yield f"png_rgb8_trns_{tag}", png_encode(s, W, H, 2, 8, 3, interlace, filt, trns=struct.pack(">HHH", 10, 10, 10)), exp, "exact"
            # palette
            for bd in (1, 2, 4, 8):
                n = min(1 << bd, 256)
                pal = [(rnd.randrange(256), rnd.randrange(256), rnd.randrange(256)) for _ in range(n)]
                s = [[rnd.randrange(n) for _ in range(W)] for _ in range(H)]
                al = [rnd.randrange(256) for _ in range(max(1, n - 1))]
                exp = argb([pal[v] + (al[v] if v < len(al) else 255,) for r in s for v in r])
                yield f"png_pal{bd}_{tag}", png_encode(s, W, H, 3, bd, 1, interlace, filt, plte=pal,
                                                       trns=bytes(al)), exp, "exact"
            # gray alpha, rgba
            for bd in (8, 16):
                mx = (1 << bd) - 1
                s = [[rnd.randrange(mx + 1) for _ in range(W * 2)] for _ in range(H)]
                exp = argb([(_scale(r[x * 2], bd),) * 3 + (_scale(r[x * 2 + 1], bd),) for r in s for x in range(W)])
                yield f"png_ga{bd}_{tag}", png_encode(s, W, H, 4, bd, 2, interlace, filt), exp, "exact"
                s = [[rnd.randrange(mx + 1) for _ in range(W * 4)] for _ in range(H)]
                exp = argb([tuple(_scale(r[x * 4 + k], bd) for k in range(4)) for r in s for x in range(W)])
                yield f"png_rgba{bd}_{tag}", png_encode(s, W, H, 6, bd, 4, interlace, filt), exp, "exact"
    # tiny / odd sizes (Adam7 empty passes)
    for (w, h) in ((1, 1), (2, 1), (1, 5), (3, 3), (9, 2), (64, 48)):
        s = [[rnd.randrange(256) for _ in range(w * 4)] for _ in range(h)]
        exp = argb([tuple(r[x * 4 + k] for k in range(4)) for r in s for x in range(w)])
        yield f"png_rgba8_{w}x{h}_adam7", png_encode(s, w, h, 6, 8, 4, True, 5), exp, "exact"
        yield f"png_rgba8_{w}x{h}", png_encode(s, w, h, 6, 8, 4, False, 5), exp, "exact"
    # Pillow-written PNG (real-world encoder), compressed with optimize
    img = photo(97, 61)
    b = io.BytesIO(); img.save(b, "PNG", optimize=True)
    yield "png_pillow_rgb", b.getvalue(), argb([p + (255,) for p in img.getdata()]), "exact"
    big = Image.frombytes("RGB", (300, 200), bytes(rnd.randrange(256) for _ in range(300 * 200 * 3)))
    b = io.BytesIO(); big.save(b, "PNG", compress_level=0)     # stored blocks
    yield "png_pillow_stored", b.getvalue(), argb([p + (255,) for p in big.getdata()]), "exact"


# ---------------------------------------------------------------- BMP encoder
def bmp_encode(w, h, bpp, rows, pal=None, top_down=False, masks=None, hdr=40):
    """rows: list of pixel-data rows (already packed), bottom-up order unless top_down"""
    stride = ((w * bpp + 31) // 32) * 4
    data = b"".join(r.ljust(stride, b"\0") for r in (rows if top_down else rows[::-1]))
    comp = 3 if masks else 0
    pal_b = b"".join(bytes((c[2], c[1], c[0], 0)) for c in pal) if pal else b""
    mask_b = b"".join(struct.pack("<I", m) for m in masks) if masks else b""
    info = struct.pack("<IiiHHIIiiII", hdr, w, -h if top_down else h, 1, bpp, comp, len(data), 2835, 2835,
                       len(pal) if pal else 0, 0)
    off = 14 + hdr + len(mask_b) + len(pal_b)
    return b"BM" + struct.pack("<IHHI", off + len(data), 0, 0, off) + info + mask_b + pal_b + data


def bmp_cases(rnd):
    W, H = 19, 13
    for td in (False, True):
        t = "td" if td else "bu"
        px = [[(rnd.randrange(256), rnd.randrange(256), rnd.randrange(256)) for _ in range(W)] for _ in range(H)]
        rows = [b"".join(bytes((p[2], p[1], p[0])) for p in r) for r in px]
        yield f"bmp_24_{t}", bmp_encode(W, H, 24, rows, top_down=td), argb([p + (255,) for r in px for p in r]), "exact"
        # 32 bpp BI_RGB with alpha bytes (alpha used when non-zero) and opaque (all zero)
        pxa = [[p + (rnd.randrange(1, 256),) for p in r] for r in px]
        rows = [b"".join(bytes((p[2], p[1], p[0], p[3])) for p in r) for r in pxa]
        yield f"bmp_32a_{t}", bmp_encode(W, H, 32, rows, top_down=td), argb([p for r in pxa for p in r]), "exact"
        rows = [b"".join(bytes((p[2], p[1], p[0], 0)) for p in r) for r in px]
        yield f"bmp_32x_{t}", bmp_encode(W, H, 32, rows, top_down=td), argb([p + (255,) for r in px for p in r]), "exact"
        # 32 bpp bitfields RGBX
        rows = [b"".join(struct.pack("<I", p[0] << 24 | p[1] << 16 | p[2] << 8) for p in r) for r in px]
        yield f"bmp_32bf_{t}", bmp_encode(W, H, 32, rows, top_down=td, masks=(255 << 24, 255 << 16, 255 << 8)), \
            argb([p + (255,) for r in px for p in r]), "exact"
        # 16 bpp 565 and 555
        for name, masks, sc in (("565", (0xF800, 0x07E0, 0x001F), (5, 6, 5)), ("555", None, (5, 5, 5))):
            vals = [[(rnd.randrange(1 << sc[0]), rnd.randrange(1 << sc[1]), rnd.randrange(1 << sc[2])) for _ in range(W)] for _ in range(H)]
            rows = []
            for r in vals:
                if masks: rows.append(b"".join(struct.pack("<H", a << 11 | b << 5 | c) for a, b, c in r))
                else: rows.append(b"".join(struct.pack("<H", a << 10 | b << 5 | c) for a, b, c in r))
            sc_ = lambda v, bits: v * 255 // ((1 << bits) - 1)
            exp = argb([(sc_(a, sc[0]), sc_(b, sc[1]), sc_(c, sc[2]), 255) for r in vals for a, b, c in r])
            yield f"bmp_16_{name}_{t}", bmp_encode(W, H, 16, rows, top_down=td, masks=masks), exp, "exact"
        # palettised 1/4/8
        for bpp in (1, 4, 8):
            n = 1 << bpp
            pal = [(rnd.randrange(256), rnd.randrange(256), rnd.randrange(256)) for _ in range(n)]
            idx = [[rnd.randrange(n) for _ in range(W)] for _ in range(H)]
            rows = []
            for r in idx:
                bits = "".join(format(v, f"0{bpp}b") for v in r)
                bits += "0" * (-len(bits) % 8)
                rows.append(bytes(int(bits[i:i + 8], 2) for i in range(0, len(bits), 8)))
            yield f"bmp_pal{bpp}_{t}", bmp_encode(W, H, bpp, rows, pal=pal, top_down=td), \
                argb([pal[v] + (255,) for r in idx for v in r]), "exact"
    # Pillow-written
    img = photo(41, 33)
    for mode in ("RGB", "RGBA", "L", "P", "1"):
        im = img.convert(mode)
        b = io.BytesIO(); im.save(b, "BMP")
        yield f"bmp_pillow_{mode}", b.getvalue(), argb(list(im.convert("RGBA").getdata())), "exact"
    # RLE is unsupported on purpose
    d = bytearray(bmp_encode(4, 4, 8, [b"\0" * 4] * 4, pal=[(0, 0, 0)] * 256))
    d[30:34] = struct.pack("<I", 1)
    yield "bmp_rle8_unsupported", bytes(d), None, "unsupported"


# ---------------------------------------------------------------- JPEG
def photo(w, h):
    """Smooth synthetic 'photo': gradients + soft blobs (chroma-friendly)."""
    img = Image.new("RGB", (w, h))
    px = img.load()
    for y in range(h):
        for x in range(w):
            px[x, y] = (int(40 + 180 * x / max(1, w - 1)), int(30 + 190 * y / max(1, h - 1)),
                        int(200 - 120 * (x + y) / max(1, w + h - 2)))
    d = ImageDraw.Draw(img)
    d.ellipse((w // 5, h // 5, w // 2, h // 2 + 4), fill=(230, 200, 60))
    d.rectangle((w * 5 // 8, h // 2, w * 7 // 8, h * 7 // 8), fill=(40, 120, 90))
    from PIL import ImageFilter
    return img.filter(ImageFilter.GaussianBlur(1.5))


def jpeg_cases(rnd):
    for (w, h) in ((64, 48), (37, 29), (8, 8), (1, 1), (130, 17)):
        img = photo(max(w, 2), max(h, 2)).resize((w, h))
        for sub, name in ((0, "444"), (1, "422"), (2, "420")):
            for opt in (False, True):
                b = io.BytesIO()
                img.save(b, "JPEG", quality=90, subsampling=sub, optimize=opt)
                ref = Image.open(io.BytesIO(b.getvalue())).convert("RGB")
                yield f"jpeg_{w}x{h}_{name}{'_opt' if opt else ''}", b.getvalue(), \
                    argb([p + (255,) for p in ref.getdata()]), "jpeg-444" if sub == 0 else "jpeg-sub"
    img = photo(64, 48)
    g = img.convert("L")
    b = io.BytesIO(); g.save(b, "JPEG", quality=92)
    ref = Image.open(io.BytesIO(b.getvalue())).convert("RGB")
    yield "jpeg_gray", b.getvalue(), argb([p + (255,) for p in ref.getdata()]), "jpeg-444"
    for q in (10, 50, 100):
        b = io.BytesIO(); img.save(b, "JPEG", quality=q, subsampling=0)
        ref = Image.open(io.BytesIO(b.getvalue())).convert("RGB")
        yield f"jpeg_q{q}", b.getvalue(), argb([p + (255,) for p in ref.getdata()]), "jpeg-444"
    try:
        b = io.BytesIO(); img.save(b, "JPEG", quality=85, subsampling=2, restart_marker_blocks=3)
        ref = Image.open(io.BytesIO(b.getvalue())).convert("RGB")
        assert b"\xff\xdd" in b.getvalue()
        yield "jpeg_restart", b.getvalue(), argb([p + (255,) for p in ref.getdata()]), "jpeg-sub"
    except (TypeError, AssertionError):
        pass
    b = io.BytesIO(); img.save(b, "JPEG", quality=85, progressive=True)
    yield "jpeg_progressive_unsupported", b.getvalue(), None, "unsupported"
    b = io.BytesIO(); img.convert("CMYK").save(b, "JPEG", quality=85)
    yield "jpeg_cmyk_unsupported", b.getvalue(), None, "unsupported"


def all_cases(seed=7):
    rnd = random.Random(seed)
    yield from png_cases(rnd)
    yield from bmp_cases(rnd)
    yield from jpeg_cases(rnd)


if __name__ == "__main__":
    # write a few small sample files for the committed testdata dir + demo photo
    import sys
    from pathlib import Path
    out = Path(__file__).parent / "testdata"
    out.mkdir(exist_ok=True)
    keep = {"png_rgba8_64x48", "png_pal4_i1f5", "bmp_24_bu", "bmp_pal8_td", "jpeg_64x48_420", "png_pillow_rgb"}
    for name, data, _, _ in all_cases():
        if name in keep:
            ext = "png" if name.startswith("png") else "bmp" if name.startswith("bmp") else "jpg"
            (out / f"{name}.{ext}").write_bytes(data)
    photo(240, 160).save(out / "photo.jpg", quality=88, subsampling=2)
    print("wrote samples to", out)
