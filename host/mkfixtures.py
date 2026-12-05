# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Generate the extra image-viewer fixtures (progressive JPEG, damaged PNG, text posing as PNG)
and, next to them in ../zips, the ZIP fixtures for gui/app/zip.c (good and hostile archives)."""
import struct
import sys
import zipfile
from pathlib import Path

from PIL import Image

HERE = Path(__file__).resolve().parent


def make(out: Path):
    out.mkdir(parents=True, exist_ok=True)
    Image.open(HERE / "testdata" / "photo.jpg").convert("RGB").save(out / "progressive.jpg", progressive=True, quality=85)
    png = (HERE / "testdata" / "png_rgba8_64x48.png").read_bytes()
    (out / "broken.png").write_bytes(png[: len(png) // 2])
    (out / "notanimage.png").write_text("This is just a text file with a .png name.\n")
    make_zips(out.parent / "zips")
    return out


def _zip(path: Path, entries, method=zipfile.ZIP_DEFLATED):
    with zipfile.ZipFile(path, "w", method) as z:
        for name, data in entries:
            z.writestr(zipfile.ZipInfo(name, (2026, 12, 4, 0, 0, 0)), data, compress_type=method)


def _central(data: bytes):
    """offsets of the central directory entries"""
    i = 0
    while (i := data.find(b"PK\x01\x02", i)) >= 0:
        yield i
        i += 4


def make_zips(out: Path):
    out.mkdir(parents=True, exist_ok=True)
    text = ("NTOS zip test line\n" * 400).encode()
    _zip(out / "good.zip", [("readme.txt", b"hello from a zip\n"), ("docs/", b""), ("docs/long.txt", text),
                            ("docs/deep/x.bin", bytes(range(256)) * 8), ("empty.txt", b"")])
    with zipfile.ZipFile(out / "good.zip", "a", zipfile.ZIP_STORED) as z:
        z.writestr("stored.txt", b"stored, not compressed")
    _zip(out / "dotdot.zip", [("ok.txt", b"fine"), ("../evil.txt", b"escape")])
    _zip(out / "absolute.zip", [("/etc/evil.txt", b"escape")])
    _zip(out / "drive.zip", [("C:/evil.txt", b"escape")])
    _zip(out / "backslash.zip", [("win#path.txt", b"backslash dirs")])        # some Windows tools wrote '\'
    (out / "backslash.zip").write_bytes((out / "backslash.zip").read_bytes().replace(b"win#path", b"win\\path"))
    data = (out / "good.zip").read_bytes()
    enc = bytearray(data)                              # encrypted: flag bit 0 on every entry
    for i in _central(data):
        enc[i + 8] |= 1
    (out / "encrypted.zip").write_bytes(bytes(enc))
    bz = bytearray(data)                               # method 12 (bzip2) on the first entry
    i = next(_central(data))
    struct.pack_into("<H", bz, i + 10, 12)
    (out / "bzip2.zip").write_bytes(bytes(bz))
    crc = bytearray(data)                              # a flipped byte in stored.txt: CRC mismatch
    crc[data.find(b"stored, not compressed")] ^= 0x20
    (out / "badcrc.zip").write_bytes(bytes(crc))
    lie = bytearray(data)                              # docs/long.txt claims 100 bytes: the decoder must stop
    for i in _central(data):
        nlen = struct.unpack_from("<H", data, i + 28)[0]
        if data[i + 46:i + 46 + nlen] == b"docs/long.txt":
            struct.pack_into("<I", lie, i + 24, 100)
    (out / "liar.zip").write_bytes(bytes(lie))
    (out / "truncated.zip").write_bytes(data[: len(data) // 2])
    (out / "notazip.zip").write_bytes(b"just text\n" * 10)


if __name__ == "__main__":
    make(Path(sys.argv[1]))
