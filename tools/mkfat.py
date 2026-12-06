# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Build FAT12/16/32 volumes (long names, nested directories, optionally fragmented chains) from a
dict {path: bytes | None}; None = directory. Used by the FAT tests (host/test_fat.py). Pure Python.

    img = mkfat.make({"A.TXT": b"hi", "Long Name.txt": b"x", "dir/sub/f.bin": b"..."}, fat=16)
"""
import random
import re
import struct
import zlib


def _sum(sn):
    s = 0
    for c in sn:
        s = (((s & 1) << 7) | (s >> 1)) + c & 0xFF
    return s


def _is83(name):
    return bool(re.fullmatch(r"[A-Z0-9_!#$%&'()@^`{}~-]{1,8}(\.[A-Z0-9_!#$%&'()@^`{}~-]{1,3})?", name))


def _entries(name, used, ts):
    """-> (list of 32-byte entries preceding the short entry, 11-byte short name)"""
    if _is83(name):
        base, _, ext = name.partition(".")
        sn = base.ljust(8).encode() + ext.ljust(3).encode()
        return [], sn
    base, _, ext = name.rpartition(".") if "." in name else (name, "", "")
    clean = lambda s: re.sub(r"[^A-Z0-9_]", "", s.upper().replace(" ", ""))
    b, e = clean(base)[:6] or "FILE", clean(ext)[:3]
    n = 1
    while True:
        suf = "~%d" % n
        sn = (b[:8 - len(suf)] + suf).ljust(8).encode() + e.ljust(3).encode()
        if sn not in used:
            break
        n += 1
    crc = _sum(sn)
    u = name.encode("utf-16-le")
    units = [u[i:i + 2] for i in range(0, len(u), 2)] + [b"\x00\x00"]
    while len(units) % 13:
        units.append(b"\xff\xff")
    out = []
    cnt = len(units) // 13
    for i in range(cnt):
        chunk = units[i * 13:(i + 1) * 13]
        ordv = (i + 1) | (0x40 if i == cnt - 1 else 0)
        e32 = bytes([ordv]) + b"".join(chunk[0:5]) + b"\x0f\x00" + bytes([crc]) + b"".join(chunk[5:11]) + b"\x00\x00" + b"".join(chunk[11:13])
        out.append(e32)
    return out[::-1], sn


def make(files, fat=16, sectors=None, spc=None, fragment=False, serial=0x1234ABCD, label="NTOSTEST", seed=1,
         lower_case_83=False):
    rng = random.Random(seed)
    # tree
    tree = {}
    for path, data in files.items():
        parts = path.strip("/").split("/")
        d = tree
        for p in parts[:-1]:
            d = d.setdefault(p, {})
        if data is None:
            d.setdefault(parts[-1], {})
        else:
            d[parts[-1]] = data
    if spc is None:
        spc = 1
    if sectors is None:
        sectors = {12: 2880, 16: 8192, 32: 67000}[fat]
    if fat == 32:
        rsv, rootent = 32, 0
    else:
        rsv, rootent = 1, 512 if fat == 16 else 224
    rootsec = (rootent * 32 + 511) // 512
    # FAT size by iteration
    fsz = 1
    while True:
        ncl = (sectors - rsv - 2 * fsz - rootsec) // spc
        need = {12: (ncl + 2) * 3 // 2, 16: (ncl + 2) * 2, 32: (ncl + 2) * 4}[fat]
        if fsz * 512 >= need:
            break
        fsz += 1
    ncl = (sectors - rsv - 2 * fsz - rootsec) // spc
    lo, hi = {12: (1, 4084), 16: (4085, 65524), 32: (65525, 1 << 28)}[fat]
    if not lo <= ncl <= hi:
        raise ValueError(f"cluster count {ncl} does not fit FAT{fat} (spc={spc}, sectors={sectors})")
    data_start = rsv + 2 * fsz + rootsec
    img = bytearray(sectors * 512)
    fatv = [0] * (ncl + 2)
    free = list(range(2, ncl + 2))
    if fragment:
        rng.shuffle(free)
    freeit = iter(free)

    def alloc(nbytes):
        n = max(1, -(-nbytes // (spc * 512)))
        cl = [next(freeit) for _ in range(n)]
        eoc = {12: 0xFFF, 16: 0xFFFF, 32: 0x0FFFFFFF}[fat]
        for a, b in zip(cl, cl[1:]):
            fatv[a] = b
        fatv[cl[-1]] = eoc
        return cl

    def write_clusters(cl, data):
        for i, c in enumerate(cl):
            off = (data_start + (c - 2) * spc) * 512
            chunk = data[i * spc * 512:(i + 1) * spc * 512]
            img[off:off + len(chunk)] = chunk

    ts = (0x5A21, 0x6000)   # date 2025-01-01, time 12:00:00

    def build_dir(node, parent_cl, self_cl):
        used = set()
        raw = bytearray()
        if self_cl is not None:   # '.' and '..'
            raw = bytearray()
            for nm, cl in ((b".          ", self_cl), (b"..         ", parent_cl)):
                raw += struct.pack("<11sBBBHHHHHHHI", nm, 0x10, 0, 0, ts[1], ts[0], ts[0], cl >> 16, ts[1], ts[0], cl & 0xFFFF, 0)
        for name, val in node.items():
            pre, sn = _entries(name, used, ts)
            used.add(sn)
            if isinstance(val, dict):
                sub_cl = alloc(1)
                attr, size, first = 0x10, 0, sub_cl[0]
                sub = build_dir(val, self_cl if self_cl is not None else 0, first)
                sub_cl = alloc_extend(sub_cl, len(sub))
                write_clusters(sub_cl, sub)
            else:
                size = len(val)
                attr = 0x20
                if size:
                    cl = alloc(size)
                    write_clusters(cl, val)
                    first = cl[0]
                else:
                    first = 0
            nt = 0x18 if (lower_case_83 and _is83(name) and name.lower() == name) else 0
            for e in pre:
                raw += e
            raw += struct.pack("<11sBBBHHHHHHHI", sn, attr, nt, 0, ts[1], ts[0], ts[0], first >> 16, ts[1], ts[0], first & 0xFFFF, size)
        return bytes(raw)

    def alloc_extend(cl, nbytes):
        need = max(1, -(-nbytes // (spc * 512)))
        eoc = {12: 0xFFF, 16: 0xFFFF, 32: 0x0FFFFFFF}[fat]
        while len(cl) < need:
            n = next(freeit)
            fatv[cl[-1]] = n
            fatv[n] = eoc
            cl.append(n)
        return cl

    if fat == 32:
        root_cl = alloc(1)
        raw = build_dir(tree, 0, None)
        root_cl = alloc_extend(root_cl, len(raw))
        write_clusters(root_cl, raw)
        rootc = root_cl[0]
    else:
        raw = build_dir(tree, 0, None)
        if len(raw) > rootent * 32:
            raise ValueError("root directory full")
        off = (rsv + 2 * fsz) * 512
        img[off:off + len(raw)] = raw
        rootc = 0
    # FAT
    fatv[0] = {12: 0xFF8, 16: 0xFFF8, 32: 0x0FFFFFF8}[fat]
    fatv[1] = {12: 0xFFF, 16: 0xFFFF, 32: 0x0FFFFFFF}[fat]
    fb = bytearray(fsz * 512)
    for c, v in enumerate(fatv):
        if fat == 12:
            o = c + c // 2
            if c & 1:
                fb[o] = (fb[o] & 0x0F) | ((v & 0xF) << 4); fb[o + 1] = v >> 4 & 0xFF
            else:
                fb[o] = v & 0xFF; fb[o + 1] = (fb[o + 1] & 0xF0) | (v >> 8 & 0xF)
        elif fat == 16:
            struct.pack_into("<H", fb, c * 2, v)
        else:
            struct.pack_into("<I", fb, c * 4, v)
    for i in range(2):
        img[(rsv + i * fsz) * 512:(rsv + (i + 1) * fsz) * 512] = fb
    # boot sector
    bs = bytearray(512)
    bs[0:3] = b"\xEB\x3C\x90"
    bs[3:11] = b"NTOSMKFS"
    struct.pack_into("<HBHBHHBHHHII", bs, 11, 512, spc, rsv, 2, rootent, sectors if sectors < 65536 else 0, 0xF8, fsz if fat != 32 else 0, 32, 64, 0, sectors if sectors >= 65536 else 0)
    if fat == 32:
        struct.pack_into("<IHHIHH", bs, 36, fsz, 0, 0, rootc, 1, 6)
        struct.pack_into("<BBBI11s8s", bs, 64, 0x80, 0, 0x29, serial, label.ljust(11).encode(), b"FAT32   ")
    else:
        struct.pack_into("<BBBI11s8s", bs, 36, 0x80, 0, 0x29, serial, label.ljust(11).encode(), (b"FAT%d" % fat).ljust(8))
    if fat == 32:                                   # FSInfo (sector 1): lead/struct/trail signatures, free count and the next free cluster hint
        nfree = sum(1 for v in fatv[2:] if v == 0)
        nxt = next((c for c in range(2, ncl + 2) if fatv[c] == 0), 0xFFFFFFFF)
        fi = bytearray(512)
        struct.pack_into("<I", fi, 0, 0x41615252)
        struct.pack_into("<III", fi, 484, 0x61417272, nfree, nxt)
        struct.pack_into("<I", fi, 508, 0xAA550000)
        img[512:1024] = fi
    bs[510:512] = b"\x55\xAA"
    img[0:512] = bs
    return bytes(img)


def manifest(files):
    """lines 'path size crc32' for every file (directories: 'path -')"""
    out = []
    for p, d in sorted(files.items()):
        out.append(f"{p} - -" if d is None else f"{p} {len(d)} {zlib.crc32(d):08x}")
    return "\n".join(out) + "\n"
