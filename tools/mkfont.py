#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Pre-rasterise glyph atlases for the NTOS GUI (build-time only, needs Pillow).

Output: gui/fontdata.c  (committed; regenerate with `python tools/mkfont.py`)

Per font/size the data is:
  glyph table (U+0020..U+00FF, 224 entries, then the EXTRA code points, 8 bytes each)
  4 bpp coverage bitmaps, cropped to the glyph bbox, rows padded to bytes.
Glyph record: u16 off (into bitmap data), u8 w, u8 h, i8 bx, i8 by, u8 adv, u8 pad.
  bx = left bearing in px, by = pixels from glyph top to baseline (top = baseline - by,
  so rows start at y = baseline - by), adv = advance in 1/8 px.
"""
import sys
from pathlib import Path
from PIL import ImageFont

ROOT = Path(__file__).resolve().parent.parent
FD = ROOT / "third_party" / "fonts"

# name, file, px size, weight, optical size (None = n/a), monospace
FONTS = [
    ("ui_12",   "inter/Inter.ttf",                   12, 400, 14, False),
    ("ui_14",   "inter/Inter.ttf",                   14, 400, 14, False),
    ("ui_20",   "inter/Inter.ttf",                   20, 400, 20, False),
    ("ui_b14",  "inter/Inter.ttf",                   14, 600, 14, False),
    ("mono_13", "jetbrains-mono/JetBrainsMono.ttf",  13, 400, None, True),
]
FIRST, LAST = 0x20, 0xFF
# Extra code points after the Latin-1 table, in this order: euro, en/em dash, curly quotes, bullet, ellipsis.
# Keep in step with ntos_font_extra[] in gui/font.c (host test "font extras" checks both).
EXTRA = [0x20AC, 0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2026]
CODEPOINTS = list(range(FIRST, LAST + 1)) + EXTRA


def raster(path, size, weight, opsz):
    f = ImageFont.truetype(str(FD / path), size)
    axes = f.get_variation_axes()
    vals = []
    for a in axes:
        n = a["name"]
        vals.append(weight if n == b"Weight" else (opsz or a["default"]) if n == b"Optical size" else a["default"])
    f.set_variation_by_axes(vals)
    asc, desc = f.getmetrics()
    glyphs = []
    for cp in CODEPOINTS:
        ch = chr(cp)
        adv = f.getlength(ch)
        # 'L' anchor puts origin at (0, ascender top); bbox is relative to that.
        bb = f.getbbox(ch, anchor="ls")  # relative to baseline origin
        if cp == 0xA0 or bb is None or bb[2] <= bb[0] or bb[3] <= bb[1]:
            glyphs.append((adv, None))
            continue
        x0, y0, x1, y1 = bb
        w, h = x1 - x0, y1 - y0
        mask = f.getmask(ch, mode="L", anchor="ls")
        # mask size may be a bit different from bbox: use mask's own bbox
        mb = mask.getbbox()
        mw, mh = mask.size
        data = list(mask)
        # glyph offset from the font: use getbbox for placement, mask is drawn at that box
        glyphs.append((adv, (x0, y0, mw, mh, data)))
    return asc, desc, glyphs


def pack(asc, desc, glyphs, mono):
    table = bytearray()
    bm = bytearray()
    for adv, g in glyphs:
        a8 = int(round(adv * 8))
        if g is None:
            table += bytes([0, 0, 0, 0, 0, 0, a8, 0])
            continue
        x0, y0, w, h, data = g
        off = len(bm)
        assert off < 65536, "font bitmap data exceeds 64 KB"
        for r in range(h):
            row = data[r * w:(r + 1) * w]
            q = [min(15, (v * 15 + 127) // 255) for v in row]
            if len(q) & 1:
                q.append(0)
            for i in range(0, len(q), 2):
                bm.append(q[i] << 4 | q[i + 1])
        table += (off.to_bytes(2, "little") + bytes([w, h]) +
                  (x0 & 0xFF).to_bytes(1, "little") + ((-y0) & 0xFF).to_bytes(1, "little") +
                  bytes([a8 & 0xFF, 0]))
        # advance may exceed 255/8 = 31 px only for huge fonts; assert
        assert a8 < 256
    return bytes(table), bytes(bm)


def carray(name, data):
    out = [f"static const unsigned char {name}[{len(data)}] = {{"]
    for i in range(0, len(data), 24):
        out.append("    " + ",".join(str(b) for b in data[i:i + 24]) + ",")
    out.append("};")
    return "\n".join(out)


# ---------------------------------------------------------------- wordmark outlines
def _flatten_glyphs(text, tol=1.2):
    """Return {char: [contour, ...]} with contours as lists of (x, y) in font units, y down, origin at
    cap-height line (y=0) so the baseline is at y=capheight."""
    from fontTools.ttLib import TTFont
    from fontTools.varLib import instancer
    from fontTools.pens.basePen import BasePen
    f = TTFont(str(FD / "space-grotesk" / "SpaceGrotesk.ttf"))
    f = instancer.instantiateVariableFont(f, {"wght": 700})
    cap = f["OS/2"].sCapHeight
    gs = f.getGlyphSet()
    cmap = f.getBestCmap()

    class P(BasePen):
        def __init__(self, gs):
            super().__init__(gs)
            self.contours, self.cur = [], None

        def _moveTo(self, p):
            self.cur = [p]

        def _lineTo(self, p):
            self.cur.append(p)

        def _qCurveToOne(self, c, p):
            p0 = self.cur[-1]
            dev = abs(p0[0] - 2 * c[0] + p[0]) + abs(p0[1] - 2 * c[1] + p[1])
            n = max(2, int((max(dev, 1e-6) / 4 / tol) ** 0.5 + 1))
            for i in range(1, n + 1):
                t = i / n
                x = (1 - t) ** 2 * p0[0] + 2 * (1 - t) * t * c[0] + t * t * p[0]
                y = (1 - t) ** 2 * p0[1] + 2 * (1 - t) * t * c[1] + t * t * p[1]
                self.cur.append((x, y))

        def _curveToOne(self, c1, c2, p):
            p0 = self.cur[-1]
            dev = max(abs(p0[0] - 3 * c1[0] + 3 * c2[0] - p[0]), abs(p0[1] - 3 * c1[1] + 3 * c2[1] - p[1])) + 1e-6
            n = max(2, int((dev / tol) ** 0.5 + 1))
            for i in range(1, n + 1):
                t = i / n
                a, b, c, d = (1 - t) ** 3, 3 * (1 - t) ** 2 * t, 3 * (1 - t) * t * t, t ** 3
                self.cur.append((a * p0[0] + b * c1[0] + c * c2[0] + d * p[0], a * p0[1] + b * c1[1] + c * c2[1] + d * p[1]))

        def _closePath(self):
            if self.cur and len(self.cur) > 2:
                pts = self.cur[:-1] if self.cur[0] == self.cur[-1] else self.cur
                self.contours.append(pts)
            self.cur = None

        _endPath = _closePath

    res = {}
    for ch in set(text):
        pen = P(gs)
        gs[cmap[ord(ch)]].draw(pen)
        res[ch] = [[(x, cap - y) for (x, y) in c] for c in pen.contours]   # y down, 0 = cap line (cap - y flips)
    return res, cap


def _simplify(c, eps=0.35):
    out = []
    for pt in c:
        pt = (round(pt[0]), round(pt[1]))
        if not out or pt != out[-1]:
            out.append(pt)
    if len(out) > 1 and out[0] == out[-1]:
        out.pop()
    changed = True
    while changed and len(out) > 3:     # drop collinear points
        changed = False
        for i in range(len(out)):
            a, b, d = out[i - 1], out[i], out[(i + 1) % len(out)]
            cross = (b[0] - a[0]) * (d[1] - a[1]) - (b[1] - a[1]) * (d[0] - a[0])
            if abs(cross) <= eps * (abs(d[0] - a[0]) + abs(d[1] - a[1])):
                out.pop(i); changed = True; break
    return out


# ink-left position of each glyph, measured from the brand mockup (display px, cap height 122)
_WM_X = {"N": 0, "T": 123, "O": 236, "S": 364}
_WM_CAP_PX = 122


def wordmark():
    glyphs, cap = _flatten_glyphs("NTOS")
    unit = cap / _WM_CAP_PX                      # font units per mockup px
    groups = [("NT", "ntos_wm_nt"), ("OS", "ntos_wm_os")]
    out = ["/* SPDX-License-Identifier: GPL-3.0-or-later",
           " * Copyright (C) 2026 NTF307 and NTOS contributors */",
           "/* GENERATED by tools/mkfont.py -- do not edit.",
           " * Wordmark outlines flattened from Space Grotesk Bold (OFL 1.1), see third_party/fonts/space-grotesk/.",
           " * Units: cap height = %d, y down, 0 = top of the capitals, baseline at y = %d. */" % (cap, cap),
           '#include "logo.h"', ""]
    total_pts = 0
    for chars, name in groups:
        pts, counts = [], []
        for ch in chars:
            xmin = min(x for c in glyphs[ch] for (x, y) in c)
            dx = _WM_X[ch] * unit - xmin
            for c in glyphs[ch]:
                sc = _simplify([(x + dx, y) for (x, y) in c])
                counts.append(len(sc))
                pts += [v for pt in sc for v in pt]
        total_pts += len(pts) // 2
        out.append("static const int16_t %s_pts[%d] = {%s};" % (name, len(pts), ",".join(map(str, pts))))
        out.append("static const uint16_t %s_cnt[%d] = {%s};" % (name, len(counts), ",".join(map(str, counts))))
        out.append("const struct ntos_poly %s = { %s_pts, %s_cnt, %d };" % (name, name, name, len(counts)))
        out.append("")
    width = max(_WM_X["S"] * unit + (max(x for c in glyphs["S"] for (x, y) in c) - min(x for c in glyphs["S"] for (x, y) in c)), 0)
    out.append("const int ntos_wm_width = %d;     /* in the same units, for a cap height of %d */" % (round(width), cap))
    out.append("const int ntos_wm_cap = %d;" % cap)
    (ROOT / "gui" / "wordmark_data.c").write_text(chr(10).join(out) + chr(10), encoding="utf-8", newline=chr(10))
    print("wordmark: %d points, width %d units for cap %d" % (total_pts, round(width), cap))


def blob(path):
    """Write the standalone atlas (.fnt), format documented in gui/font.h."""
    import struct
    import zlib
    n = len(FONTS)
    body = bytearray(n * 24)                     # directory, patched below
    ents = []
    for i, (name, fpath, size, weight, opsz, mono) in enumerate(FONTS):
        asc, desc, glyphs = raster(fpath, size, weight, opsz)
        table, bm = pack(asc, desc, glyphs, mono)
        to = 32 + len(body); body += table
        body += bytes(-len(body) % 4)
        bo = 32 + len(body); body += bm
        body += bytes(-len(body) % 4)
        ents.append(struct.pack("<BBBBIIIII", i, asc, desc, 1 if mono else 0, to, len(table), bo, len(bm), 0))
    body[:n * 24] = b"".join(ents)
    total = 32 + len(body)
    hdr = struct.pack("<4sHHIIHHHHII", b"NTFN", 2, 32, total, zlib.crc32(bytes(body)) & 0xFFFFFFFF, n, FIRST, LAST, 0, 32, 0)
    assert len(hdr) == 32
    Path(path).write_bytes(hdr + bytes(body))
    print(f"wrote {path}: {total} bytes")


def main():
    if "--blob" in sys.argv:
        blob(sys.argv[sys.argv.index("--blob") + 1])
        return
    out = ["/* SPDX-License-Identifier: GPL-3.0-or-later",
           " * Copyright (C) 2026 NTF307 and NTOS contributors */",
           "/* GENERATED by tools/mkfont.py -- do not edit.",
           " * Inter (OFL 1.1, rsms) and JetBrains Mono (OFL 1.1); see third_party/fonts/. */",
           '#include "font.h"', "", "#ifndef NTOS_FONT_NO_BUILTIN", ""]
    total = 0
    desc_lines = []
    for name, path, size, weight, opsz, mono in FONTS:
        asc, desc, glyphs = raster(path, size, weight, opsz)
        table, bm = pack(asc, desc, glyphs, mono)
        total += len(table) + len(bm)
        print(f"{name:8} size={size:2} asc={asc} desc={desc} table={len(table)} bitmaps={len(bm)}")
        out.append(carray(f"{name}_tab", table).replace("static const unsigned char", "static const unsigned char __attribute__((aligned(2)))"))
        out.append(carray(f"{name}_bm", bm))
        out.append(f"const struct ntos_font ntos_font_{name} = {{ {asc}, {desc}, {1 if mono else 0}, "
                   f"{name}_tab, {name}_bm }};\n")
    out.append("#endif /* NTOS_FONT_NO_BUILTIN */")
    (ROOT / "gui" / "fontdata.c").write_text("\n".join(out) + "\n", encoding="utf-8", newline="\n")
    print(f"total font data: {total} bytes ({total/1024:.1f} KB)")
    wordmark()


if __name__ == "__main__":
    main()
