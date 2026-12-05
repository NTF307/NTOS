# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Generate the extra image-viewer fixtures (progressive JPEG, damaged PNG, text posing as PNG)
and, next to them in ../zips and ../addons, the ZIP fixtures for gui/app/zip.c and the add-on package
fixtures for gui/app/addon.c (good and hostile ones)."""
import struct
import sys
import zipfile
import zlib
from pathlib import Path

from PIL import Image

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "tools"))
import mkaddon  # noqa: E402
import ntlz     # noqa: E402


def make(out: Path):
    out.mkdir(parents=True, exist_ok=True)
    Image.open(HERE / "testdata" / "photo.jpg").convert("RGB").save(out / "progressive.jpg", progressive=True, quality=85)
    png = (HERE / "testdata" / "png_rgba8_64x48.png").read_bytes()
    (out / "broken.png").write_bytes(png[: len(png) // 2])
    (out / "notanimage.png").write_text("This is just a text file with a .png name.\n")
    make_zips(out.parent / "zips")
    make_addons(out.parent / "addons")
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


GOOD_MANIFEST = "name=demo\ntitle=Demo Add-on\nversion=1.0\ndesc=Test package\napp1=Hello|bin/hello\napp2=Docs|docs/readme.txt\n"


def _raw(manifest, payload, crc=None, psize=None, packed=None):
    """an .NPK built by hand, so the header can lie"""
    m = manifest.encode()
    blob = packed if packed is not None else ntlz.pack(payload)
    return (b"NPK1" + struct.pack("<III", len(m), len(payload) if psize is None else psize,
                                  zlib.crc32(payload) if crc is None else crc) + m + blob)


def _entry(name, data=b"x"):
    n = name.encode()
    return struct.pack("<HHI", len(n), 0, len(data)) + n + data


def _one(name, data=b"x"):
    return struct.pack("<I", 1) + _entry(name, data)


def make_addons(out: Path):
    out.mkdir(parents=True, exist_ok=True)
    text = ("NTOS add-on test line\n" * 300).encode()
    files = {"bin/hello": b"\x7fELF-not-really" + bytes(range(256)) * 4, "docs/readme.txt": text, "empty": b""}
    good = mkaddon.pack(GOOD_MANIFEST, files)
    (out / "good.npk").write_bytes(good)
    (out / "v2.npk").write_bytes(mkaddon.pack(GOOD_MANIFEST.replace("1.0", "2.0"), {"bin/hello": b"version two"}))
    (out / "other.npk").write_bytes(mkaddon.pack("name=another\ntitle=Another\n", {"x.txt": b"x"}))
    m = "name=bad\ntitle=Bad\n"
    (out / "dotdot.npk").write_bytes(_raw(m, _one("../evil.txt")))
    (out / "absolute.npk").write_bytes(_raw(m, _one("/etc/evil.txt")))
    (out / "backslash.npk").write_bytes(_raw(m, _one("a\\b.txt")))
    (out / "addoninf.npk").write_bytes(_raw(m, _one("ADDON.INF", b"name=other\ntitle=x\n")))
    (out / "dup.npk").write_bytes(_raw(m, struct.pack("<I", 2) + _entry("a.txt") + _entry("a.txt")))
    (out / "badname.npk").write_bytes(_raw("name=../evil\ntitle=Bad\n", _one("a.txt")))
    (out / "noname.npk").write_bytes(_raw("title=Bad\n", _one("a.txt")))
    (out / "badapp.npk").write_bytes(_raw(m + "app1=Evil|../../sys/bin/sh\n", _one("a.txt")))
    (out / "badcrc.npk").write_bytes(_raw(m, _one("a.txt"), crc=1))
    (out / "liar.npk").write_bytes(_raw(m, _one("a.txt", b"x" * 100)[:-50]))                 # the file runs past the end
    (out / "sizelie.npk").write_bytes(_raw(m, _one("a.txt"), psize=5000))                    # header and NTLZ disagree
    huge = bytearray(ntlz.pack(_one("a.txt")))
    struct.pack_into("<Q", huge, 16, 64 << 20)                                               # claims 64 MB unpacked
    (out / "huge.npk").write_bytes(_raw(m, _one("a.txt"), psize=64 << 20, packed=bytes(huge)))
    (out / "truncated.npk").write_bytes(good[: len(good) // 2])
    (out / "notnpk.npk").write_bytes(b"just text\n" * 10)


if __name__ == "__main__":
    make(Path(sys.argv[1]))
