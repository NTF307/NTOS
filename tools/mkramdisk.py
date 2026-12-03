#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Write an NTRD archive (include/ntos/ramdisk.h).

    python tools/mkramdisk.py -o build/RAMDISK.IMG --root DIR [--add arc/path=host/file ...]
    python tools/mkramdisk.py --list build/RAMDISK.IMG

Layout: header(24) | entries(24 each) | string table | file data (16-byte aligned; files under fonts/ page aligned).
Directories get an entry with NTRD_FLAG_DIR and data_offset 0. Entries are sorted by path.
"""
import argparse
import os
import struct
import sys
import zlib
from pathlib import Path

NTRD_MAGIC = 0x4452544E
NTRD_VERSION = 1
FLAG_DIR, FLAG_EXEC, FLAG_COMPRESSED = 1, 2, 4
HDR = struct.Struct("<IHHIIII")        # magic ver flags count strtab_off strtab_size total
ENT = struct.Struct("<IIIIII")         # name_off flags data_off size orig_size crc32
assert HDR.size == 24 and ENT.size == 24

EXEC_EXT = {".elf", ".app", ".exe"}


def collect(root, extra):
    """-> {archive_path: (host_path|None, is_dir)}"""
    items = {}
    if root:
        root = Path(root)
        for p in sorted(root.rglob("*")):
            rel = p.relative_to(root).as_posix()
            items[rel] = (None if p.is_dir() else p, p.is_dir())
    for spec in extra:
        arc, _, host = spec.partition("=")
        arc = arc.strip("/")
        items[arc] = (Path(host), False)
    # make sure every parent directory has an entry
    for arc in list(items):
        parts = arc.split("/")
        for i in range(1, len(parts)):
            items.setdefault("/".join(parts[:i]), (None, True))
    return dict(sorted(items.items()))


def build(items):
    names = list(items)
    strtab = bytearray()
    name_off = {}
    for n in names:
        name_off[n] = len(strtab)
        strtab += n.encode("ascii") + b"\0"
    count = len(names)
    strtab_off = HDR.size + ENT.size * count
    data_start = (strtab_off + len(strtab) + 15) & ~15
    blobs, entries, pos = [], [], data_start
    placed = {}                                          # identical files share one copy of the data (multi-call binaries)
    for n in names:
        host, is_dir = items[n]
        if is_dir:
            entries.append(ENT.pack(name_off[n], FLAG_DIR, 0, 0, 0, 0))
            continue
        data = Path(host).read_bytes()
        flags = FLAG_EXEC if (Path(n).suffix.lower() in EXEC_EXT or n.startswith("bin/")) else 0
        if data and data in placed and not n.startswith("fonts/"):
            entries.append(ENT.pack(name_off[n], flags, placed[data], len(data), len(data), zlib.crc32(data)))
            continue
        if n.startswith("fonts/"):                       # mapped zero-copy by SYS_MAP_FILE: keep page aligned
            pos = (pos + 4095) & ~4095
        entries.append(ENT.pack(name_off[n], flags, pos, len(data), len(data), zlib.crc32(data)))
        blobs.append((pos, data))
        placed.setdefault(data, pos)
        pos = (pos + len(data) + 15) & ~15
    total = pos
    out = bytearray(total)
    HDR.pack_into(out, 0, NTRD_MAGIC, NTRD_VERSION, 0, count, strtab_off, len(strtab), total)
    for i, e in enumerate(entries):
        out[HDR.size + i * ENT.size: HDR.size + (i + 1) * ENT.size] = e
    out[strtab_off:strtab_off + len(strtab)] = strtab
    for p, d in blobs:
        out[p:p + len(d)] = d
    return bytes(out)


def parse(img):
    """Read-back: -> {path: (flags, bytes|None)}; validates structure and CRCs."""
    magic, ver, _fl, count, so, ss, total = HDR.unpack_from(img, 0)
    assert magic == NTRD_MAGIC and ver == NTRD_VERSION, "bad NTRD header"
    assert total == len(img), f"total_size {total} != {len(img)}"
    out = {}
    for i in range(count):
        noff, flags, doff, size, osize, crc = ENT.unpack_from(img, HDR.size + i * ENT.size)
        end = img.index(b"\0", so + noff)
        assert end < so + ss
        name = img[so + noff:end].decode("ascii")
        if flags & FLAG_DIR:
            out[name] = (flags, None)
            continue
        assert doff % 16 == 0 and doff + size <= total, f"bad data range for {name}"
        data = img[doff:doff + size]
        assert zlib.crc32(data) == crc, f"crc mismatch for {name}"
        out[name] = (flags, data)
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-o", "--output")
    ap.add_argument("--root", help="directory whose tree becomes the archive")
    ap.add_argument("--add", action="append", default=[], metavar="ARC=HOST")
    ap.add_argument("--list", metavar="IMG", help="list and verify an existing archive")
    a = ap.parse_args(argv)
    if a.list:
        for name, (fl, d) in parse(Path(a.list).read_bytes()).items():
            print(f"{'d' if fl & FLAG_DIR else '-'} {0 if d is None else len(d):8d}  {name}")
        return 0
    if not a.output:
        ap.error("-o is required")
    img = build(collect(a.root, a.add))
    parse(img)  # self-check
    Path(a.output).parent.mkdir(parents=True, exist_ok=True)
    Path(a.output).write_bytes(img)
    print(f"mkramdisk: {a.output} {len(img)} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
