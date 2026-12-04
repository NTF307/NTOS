#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Pure-Python FAT12 1.44 MB floppy writer + read-back checker for NTOS.

    python tools/mkfloppy.py -o build/ntos.img --stage1 s1.bin --stage2 s2.bin \
        --file NTOS.SYS=build/NTOS.SYS --file EFI/BOOT/BOOTX64.EFI=build/BOOTX64.EFI
    python tools/mkfloppy.py --check build/ntos.img

BPB is exactly the one in docs/ARCHITECTURE.md (512 B/sector, 1 sector/cluster,
64 reserved sectors, 2 FATs of 9 sectors, 224 root entries, 2880 sectors, media F0,
18 spt, 2 heads). Sector 0 = stage1 (BPB bytes 3..61 are written here, authoritative),
sectors 1..63 = stage2, then FAT1, FAT2, root dir, data. Files are stored contiguously.
"""
import argparse
import struct
import sys
from pathlib import Path

BPS, SPC, RESERVED, NFATS, ROOT_ENTRIES = 512, 1, 64, 2, 224
TOTAL, MEDIA, SPF, SPT, HEADS = 2880, 0xF0, 9, 18, 2
IMG_SIZE = TOTAL * BPS
FAT_LBA = RESERVED
ROOT_LBA = RESERVED + NFATS * SPF
ROOT_SECTORS = (ROOT_ENTRIES * 32 + BPS - 1) // BPS
DATA_LBA = ROOT_LBA + ROOT_SECTORS
NCLUSTERS = (TOTAL - DATA_LBA) // SPC
STAGE2_SECTORS = RESERVED - 1
VOLUME_ID = 0x4E544F53
LABEL = b"NTOS       "
# fixed timestamp (reproducible images): 2026-01-01 00:00:00
DATE = ((2026 - 1980) << 9) | (1 << 5) | 1
TIME = 0
ATTR_DIR, ATTR_VOL = 0x10, 0x08

assert 4085 > NCLUSTERS, "must be FAT12"


def bpb_bytes():
    """Bytes 3..61 of the boot sector (OEM name .. filesystem type)."""
    return (b"NTOS    " + struct.pack("<HBHBHHBHHHII", BPS, SPC, RESERVED, NFATS, ROOT_ENTRIES,
                                     TOTAL, MEDIA, SPF, SPT, HEADS, 0, 0)
            + struct.pack("<BBBI", 0, 0, 0x29, VOLUME_ID) + LABEL + b"FAT12   ")


def short_name(name):
    base, dot, ext = name.upper().partition(".")
    if not (1 <= len(base) <= 8 and len(ext) <= 3) or "." in ext:
        raise ValueError(f"not an 8.3 name: {name}")
    for ch in base + ext:
        if not (ch.isalnum() or ch in "_-~"):
            raise ValueError(f"bad character {ch!r} in {name}")
    return base.ljust(8).encode() + ext.ljust(3).encode()


def is_short(name):
    try:
        short_name(name)
        return True
    except ValueError:
        return False


def lfn_entries(long, name11):
    """VFAT long-name entries (last part first, as stored) for `long`, tied to the 8.3 alias by checksum."""
    s = 0
    for b in name11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    u = [ord(c) for c in long] + [0]
    u += [0xFFFF] * (-len(u) % 13)
    parts = [u[i:i + 13] for i in range(0, len(u), 13)]
    out = []
    for k, part in enumerate(parts):
        seq = (k + 1) | (0x40 if k == len(parts) - 1 else 0)
        e = struct.pack("<B5HBBB6HH2H", seq, *part[0:5], 0x0F, 0, s, *part[5:11], 0, *part[11:13])
        out.append(e)
    return b"".join(reversed(out))


class Dir:
    def __init__(self, parent_cluster):
        self.entries = []              # (name11, attr, cluster, size)
        self.sub = {}                  # name -> Dir
        self.parent = parent_cluster   # filled in during layout
        self.cluster = 0


class Builder:
    def __init__(self):
        self.root = Dir(0)
        self.files = []                # (Dir, name11, data)
        self.next_cluster = 2
        self.fat = [0] * (NCLUSTERS + 2)
        self.fat[0] = 0xF00 | MEDIA
        self.fat[1] = 0xFFF
        self.data = {}                 # cluster -> 512 bytes

    def add_file(self, path, data):
        """Directory names must be 8.3; a file name that is not (or is not all upper case) gets a VFAT long name and a
        NAME~N.EXT alias."""
        parts = path.strip("/").split("/")
        d = self.root
        for p in parts[:-1]:
            d = d.sub.setdefault(short_name(p), Dir(0))
        long = None
        if is_short(parts[-1]) and parts[-1] == parts[-1].upper():     # lower case kept by a long name
            name11 = short_name(parts[-1])
        else:
            long = parts[-1]
            stem, _, ext = long.rpartition(".") if "." in long else (long, "", "")
            clean = lambda t: "".join(ch for ch in t.upper() if ch.isalnum() or ch in "_-")
            for n in range(1, 10):
                name11 = (clean(stem)[:6] + "~" + str(n)).ljust(8).encode() + clean(ext)[:3].ljust(3).encode()
                if name11 not in d.entries:
                    break
        d.entries.append(name11)
        self.files.append((d, name11, data, long))

    def alloc(self, nbytes):
        n = max(1, (nbytes + BPS * SPC - 1) // (BPS * SPC)) if nbytes else 0
        if n == 0:
            return 0, 0
        first = self.next_cluster
        if first - 2 + n > NCLUSTERS:
            raise SystemExit(f"mkfloppy: image full (need {n} more clusters)")
        for i in range(n):
            c = first + i
            self.fat[c] = c + 1 if i + 1 < n else 0xFFF
        self.next_cluster += n
        return first, n

    def write_chain(self, first, n, blob):
        blob = blob.ljust(n * BPS * SPC, b"\0")
        for i in range(n):
            self.data[first + i] = blob[i * BPS:(i + 1) * BPS]

    def build(self, stage1, stage2):
        # 1. file data, contiguous, in the order added
        placed = {}
        for d, name, data, _ in self.files:
            first, n = self.alloc(len(data))
            if n:
                self.write_chain(first, n, data)
            placed[(id(d), name)] = (first, len(data))
        # 2. directories: allocate clusters (root is fixed-size, not in the data area)
        dirs = []
        def walk(d):
            for name, sd in d.sub.items():
                sd.parent = d
                nbytes = (2 + len(sd.sub)) * 32 + sum(32 + (len(lfn_entries(x[3], x[1])) if x[3] else 0) for x in self.files if x[0] is sd)
                sd.cluster, sd.n = self.alloc(nbytes)
                dirs.append((name, d, sd))
                walk(sd)
        walk(self.root)
        # 3. directory contents
        def dir_bytes(d, is_root):
            out = b""
            if not is_root:
                out += self.ent(b".".ljust(11), ATTR_DIR, d.cluster, 0)
                out += self.ent(b"..".ljust(11), ATTR_DIR, 0 if d.parent is self.root else d.parent.cluster, 0)
            for name, sd in d.sub.items():
                out += self.ent(name, ATTR_DIR, sd.cluster, 0)
            for fd, name, data, long in self.files:
                if fd is d:
                    first, size = placed[(id(fd), name)]
                    if long:
                        out += lfn_entries(long, name)
                    out += self.ent(name, 0x20, first, size)
            return out
        for name, parent, sd in dirs:
            self.write_chain(sd.cluster, sd.n, dir_bytes(sd, False))
        root = dir_bytes(self.root, True)
        if len(root) > ROOT_ENTRIES * 32:
            raise SystemExit("mkfloppy: root directory full")
        # 4. assemble image
        img = bytearray(IMG_SIZE)
        if len(stage1) != BPS:
            raise SystemExit(f"mkfloppy: stage1 must be {BPS} bytes, got {len(stage1)}")
        if len(stage2) > STAGE2_SECTORS * BPS:
            raise SystemExit(f"mkfloppy: stage2 is {len(stage2)} bytes, max {STAGE2_SECTORS * BPS}")
        s1 = bytearray(stage1)
        s1[3:3 + len(bpb_bytes())] = bpb_bytes()
        img[0:BPS] = s1
        img[BPS:BPS + len(stage2)] = stage2
        fat = bytearray(SPF * BPS)
        for i in range(0, len(self.fat), 2):
            a = self.fat[i]
            b = self.fat[i + 1] if i + 1 < len(self.fat) else 0
            fat[i * 3 // 2:i * 3 // 2 + 3] = bytes((a & 0xFF, (a >> 8) | ((b & 0xF) << 4), b >> 4))
        for k in range(NFATS):
            o = (FAT_LBA + k * SPF) * BPS
            img[o:o + len(fat)] = fat
        img[ROOT_LBA * BPS:ROOT_LBA * BPS + len(root)] = root
        for c, blob in self.data.items():
            o = (DATA_LBA + (c - 2) * SPC) * BPS
            img[o:o + BPS] = blob
        self.used_clusters = self.next_cluster - 2
        return bytes(img)

    @staticmethod
    def ent(name11, attr, cluster, size):
        return struct.pack("<11sB10xHHHI", name11, attr, TIME, DATE, cluster, size)


# ----------------------------------------------------------------------------
# Read-back checker (independent of the writer's data structures)
# ----------------------------------------------------------------------------
def read_fat12(img):
    """Parse an image and return {PATH: bytes}. Raises AssertionError on any inconsistency."""
    assert len(img) == IMG_SIZE, f"image is {len(img)} bytes, expected {IMG_SIZE}"
    assert img[510:512] == b"\x55\xAA", "missing boot signature"
    assert img[0] in (0xEB, 0xE9), "boot sector must start with a jump"
    bps, spc, rsv, nfats, rootn, tot, media, spf, spt, heads = struct.unpack_from("<HBHBHHBHHH", img, 11)
    assert (bps, spc, rsv, nfats, rootn, tot, media, spf, spt, heads) == \
        (BPS, SPC, RESERVED, NFATS, ROOT_ENTRIES, TOTAL, MEDIA, SPF, SPT, HEADS), "BPB differs from ARCHITECTURE.md"
    assert img[54:62] == b"FAT12   "
    fats = [img[(rsv + k * spf) * bps:(rsv + (k + 1) * spf) * bps] for k in range(nfats)]
    assert all(f == fats[0] for f in fats), "FAT copies differ"
    fat = fats[0]
    root_lba = rsv + nfats * spf
    root_secs = (rootn * 32 + bps - 1) // bps
    data_lba = root_lba + root_secs
    ncl = (tot - data_lba) // spc
    assert ncl < 4085
    def fat_get(c):
        o = c * 3 // 2
        v = fat[o] | (fat[o + 1] << 8)
        return (v >> 4) if c & 1 else (v & 0xFFF)
    assert fat_get(0) == 0xF00 | media and fat_get(1) == 0xFFF
    seen = {}
    def chain(first, owner):
        out, c = [], first
        while c:
            assert 2 <= c < ncl + 2, f"{owner}: cluster {c} out of range"
            assert c not in seen, f"{owner}: cluster {c} cross-linked with {seen[c]}"
            seen[c] = owner
            out.append(c)
            nxt = fat_get(c)
            if nxt >= 0xFF8:
                break
            assert nxt >= 2, f"{owner}: bad FAT entry {nxt:#x} at cluster {c}"
            c = nxt
        return out
    def read_clusters(cl):
        return b"".join(img[(data_lba + (c - 2) * spc) * bps:(data_lba + (c - 1) * spc) * bps] for c in cl)
    result = {}
    def scan(raw, prefix, is_root):
        for i in range(0, len(raw), 32):
            e = raw[i:i + 32]
            if e[0] == 0:
                break
            if e[0] == 0xE5 or e[11] == 0x0F or e[11] & ATTR_VOL:
                continue
            name = e[0:8].decode("ascii").rstrip() + (("." + e[8:11].decode("ascii").rstrip()) if e[8:11] != b"   " else "")
            if name in (".", ".."):
                continue
            first = struct.unpack_from("<H", e, 26)[0]
            size = struct.unpack_from("<I", e, 28)[0]
            path = prefix + name
            if e[11] & ATTR_DIR:
                cl = chain(first, path)
                scan(read_clusters(cl), path + "/", False)
            else:
                cl = chain(first, path) if first else []
                data = read_clusters(cl)
                assert len(data) >= size and (size == 0 or len(cl) == (size + bps * spc - 1) // (bps * spc)), \
                    f"{path}: chain length does not match size {size}"
                result[path] = data[:size]
    scan(img[root_lba * bps:(root_lba + root_secs) * bps], "", True)
    free = sum(1 for c in range(2, ncl + 2) if fat_get(c) == 0)
    assert free + len(seen) == ncl, "orphaned clusters in FAT"
    result["\0free_bytes"] = free * spc * bps
    return result


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-o", "--output")
    ap.add_argument("--stage1")
    ap.add_argument("--stage2")
    ap.add_argument("--file", action="append", default=[], metavar="DEST=SRC")
    ap.add_argument("--check", metavar="IMG", help="verify an existing image and list its files")
    a = ap.parse_args(argv)
    if a.check:
        files = read_fat12(Path(a.check).read_bytes())
        free = files.pop("\0free_bytes")
        for k, v in files.items():
            print(f"{len(v):9d}  {k}")
        print(f"{free:9d}  bytes free")
        return 0
    if not (a.output and a.stage1 and a.stage2):
        ap.error("-o, --stage1 and --stage2 are required")
    b = Builder()
    for spec in a.file:
        dest, _, src = spec.partition("=")
        b.add_file(dest, Path(src).read_bytes())
    img = b.build(Path(a.stage1).read_bytes(), Path(a.stage2).read_bytes())
    files = read_fat12(img)                      # verify what we just wrote
    free = files.pop("\0free_bytes")
    for spec in a.file:
        dest, _, src = spec.partition("=")
        assert files[dest.upper()] == Path(src).read_bytes(), f"read-back mismatch: {dest}"
    Path(a.output).parent.mkdir(parents=True, exist_ok=True)
    Path(a.output).write_bytes(img)
    print(f"mkfloppy: {a.output} {len(img)} bytes, {free} bytes free")
    return 0


if __name__ == "__main__":
    sys.exit(main())
