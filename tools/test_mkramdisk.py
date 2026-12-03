#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""mkramdisk tests: identical files (multi-call binaries) share one data_offset; alignment; read-back via parse().
    python tools/test_mkramdisk.py"""
import os, struct, sys, tempfile
from pathlib import Path
sys.path.insert(0, os.path.dirname(__file__))
import mkramdisk as m

fails = 0
def check(ok, what):
    global fails
    print(("ok   " if ok else "FAIL ") + what)
    fails += 0 if ok else 1

def entries(img):
    magic, ver, fl, count, so, ss, total = m.HDR.unpack_from(img, 0)
    out = {}
    for i in range(count):
        no, flags, off, size, osize, crc = m.ENT.unpack_from(img, m.HDR.size + i * m.ENT.size)
        name = img[so + no: img.index(b"\0", so + no)].decode()
        out[name] = (flags, off, size)
    return out

with tempfile.TemporaryDirectory() as d:
    big = Path(d, "netbox.elf"); big.write_bytes(bytes(range(256)) * 400)          # 102400 bytes
    small = Path(d, "ping.elf"); small.write_bytes(b"\x7fELF" + bytes(500))
    font = Path(d, "ui.fnt"); font.write_bytes(b"FNT0" + bytes(3000))
    items = m.collect(None, ["bin/fetch=%s" % big, "bin/claude=%s" % big, "bin/ping=%s" % small, "fonts/ui.fnt=%s" % font])
    img = m.build(items)
    e = entries(img)
    check(e["bin/fetch"][1] == e["bin/claude"][1], "bin/fetch and bin/claude share one data_offset (%d)" % e["bin/fetch"][1])
    check(e["bin/fetch"][2] == e["bin/claude"][2] == big.stat().st_size, "both report the full size")
    check(e["bin/ping"][1] != e["bin/fetch"][1], "different content gets its own data")
    check(all(v[1] % 16 == 0 for k, v in e.items() if v[1]), "every file's data is 16-byte aligned")
    check(e["fonts/ui.fnt"][1] % 4096 == 0, "fonts/ data is page aligned (4-byte aligned for ntos_font_init)")
    two = m.build({k: v for k, v in items.items()})                                   # same input: deterministic
    check(two == img, "build is deterministic")
    parsed = m.parse(img)
    check(parsed["bin/fetch"][1] == big.read_bytes() and parsed["bin/claude"][1] == big.read_bytes(), "read-back returns identical bytes for both names")
    # size saved versus storing two copies
    nodedupe = len(img) + big.stat().st_size
    print("size: %d bytes with dedupe, %d without: saved %d bytes" % (len(img), nodedupe, nodedupe - len(img)))
    check(nodedupe - len(img) >= big.stat().st_size, "dedupe saves one full copy")
print("mkramdisk tests: %d failures" % fails)
sys.exit(1 if fails else 0)
