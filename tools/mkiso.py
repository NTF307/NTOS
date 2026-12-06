# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Minimal ISO 9660 image builder (test fixture for fs/iso9660): level-1 names plus Rock Ridge NM long names and/or a Joliet
(UCS-2) supplementary tree. No path tables, no boot catalog: enough for the NTOS reader and for QEMU to attach as a CD-ROM."""
import re
import struct
import time

BLK = 2048


def both32(v):
    return struct.pack("<I", v) + struct.pack(">I", v)


def both16(v):
    return struct.pack("<H", v) + struct.pack(">H", v)


def rec_date(t):
    g = time.gmtime(t)
    return bytes([g.tm_year - 1900, g.tm_mon, g.tm_mday, g.tm_hour, g.tm_min, g.tm_sec, 0])


def iso_name(name, is_dir, used):
    base, dot, ext = name.upper().rpartition(".") if "." in name else (name.upper(), "", "")
    clean = lambda s: re.sub(r"[^A-Z0-9_]", "_", s)
    base, ext = clean(base)[:8] or "_", clean(ext)[:3]
    cand = base + ("." + ext if ext and not is_dir else "")
    n = 1
    while cand in used:
        suffix = "~%d" % n
        cand = base[:8 - len(suffix)] + suffix + ("." + ext if ext and not is_dir else "")
        n += 1
    used.add(cand)
    return cand


def dir_record(extent, size, flags, name_bytes, t, su=b""):
    nl = len(name_bytes)
    pad = b"\0" if nl % 2 == 0 else b""
    body = bytes([0]) + both32(extent) + both32(size) + rec_date(t) + bytes([flags, 0, 0]) + both16(1) + bytes([nl]) + name_bytes + pad + su
    if (len(body) + 1) % 2:                               # record lengths are even
        body += b"\0"
    return bytes([len(body) + 1]) + body


def nm(real):
    out = b""
    raw = real.encode("utf-8")
    while raw:
        chunk, raw = raw[:250], raw[250:]
        out += b"NM" + bytes([5 + len(chunk), 1, 1 if raw else 0]) + chunk
    return out


def make(files, label="NTOSISO", mtime=1767225600, hidden=(), joliet=False, rock=True, multi=None, boot=None, hybrid=None):
    """files: {"dir/sub/name.ext": bytes}. joliet: add a Joliet tree (UCS-2BE names, SVD with escape %/E); rock: Rock Ridge NM names.
    multi: {"leaf name": (part_bytes, scatter)}: the file is stored as several extents of part_bytes (a multiple of 2048); scatter=True puts
    the parts in reverse order on the disc (not contiguous). boot: El Torito catalog entries [{"file": "boot/x.img", "platform": 0 (BIOS) or
    0xEF (UEFI), "media": 0 (no emulation), "sectors": 4}] (the first one is the default entry).
    hybrid: {"file": "boot/x.img", "mbr": 440 bytes of boot code}: the ISO's system area gets an MBR whose only partition (type 0xEF, active) is that file (a
    FAT volume): the ISO written to a USB stick / disk boots on BIOS (the MBR code) and UEFI (the ESP). Returns the image."""
    multi = multi or {}
    boot = boot or []
    tree = {}
    for path, data in files.items():
        node = tree
        parts = path.strip("/").split("/")
        for p in parts[:-1]:
            node = node.setdefault(p, {})
        node[parts[-1]] = data

    nodes = []                                            # directories: {"node", "parent", "extent", "size", "jextent", "jsize"}

    def collect(node, parent):
        idx = len(nodes)
        nodes.append({"node": node, "parent": parent, "extent": 0, "size": 0, "jextent": 0, "jsize": 0})
        for name in sorted(node):
            if isinstance(node[name], dict):
                collect(node[name], idx)
        return idx
    collect(tree, 0)

    def build_dir(i, j):
        d = nodes[i]
        used = set()
        e0, e1 = ("jextent", "jextent") if j else ("extent", "extent")
        recs = [dir_record(d[e0], 0, 2, b"\0", mtime), dir_record(nodes[d["parent"]][e1], 0, 2, b"\1", mtime)]
        for name in sorted(d["node"], key=lambda s: s.upper()):
            v = d["node"][name]
            isd = isinstance(v, dict)
            if j:                                         # Joliet: the real name in UCS-2BE, ";1" on files, no system use area
                on_disk = (name if isd else name + ";1").encode("utf-16-be")
                su = b""
            else:
                iname = iso_name(name, isd, used)
                on_disk = (iname if isd else iname + ";1").encode()
                su = nm(name) if rock and name != on_disk.decode() else b""
            flags = 2 if isd else (1 if name in hidden else 0)
            if isd:
                k = next(k for k, n in enumerate(nodes) if n["node"] is v)
                recs.append(("D", k, on_disk, su))
            else:
                recs.append(("F", name, on_disk, su))
        return recs

    def pack(i, resolve, j=False):                        # records must not cross block boundaries
        d = nodes[i]
        out = bytearray()
        for r in build_dir(i, j):
            if isinstance(r, bytes):
                rec = r
            else:
                kind, ref, nb, su = r
                if kind == "D":
                    rec = dir_record(nodes[ref]["jextent" if j else "extent"], nodes[ref]["jsize" if j else "size"], 2, nb, mtime, su)
                elif ref in multi:                        # several records, flag bit 7 on all but the last
                    ext, size = resolve(ref, d)
                    total = len(d["node"][ref])
                    chunk = multi[ref][0]
                    nparts = max(1, (total + chunk - 1) // chunk)
                    rec = b""
                    for k in range(nparts):
                        slot = nparts - 1 - k if multi[ref][1] else k
                        psize = min(chunk, total - k * chunk)
                        rec_k = dir_record(ext + slot * chunk // BLK, psize, (0x80 if k < nparts - 1 else 0), nb, mtime, su)
                        if len(out) % BLK + len(rec) + len(rec_k) > BLK and rec:
                            out += rec
                            rec = b""
                        if len(out) % BLK + len(rec) + len(rec_k) > BLK:
                            out += bytes(BLK - len(out) % BLK)
                        rec += rec_k
                else:
                    ext, size = resolve(ref, d)
                    rec = dir_record(ext, size, 1 if ref in hidden else 0, nb, mtime, su)
            if len(out) % BLK + len(rec) > BLK:
                out += bytes(BLK - len(out) % BLK)
            out += rec
        return bytes(out) + bytes((-len(out)) % BLK or 0)

    for i in range(len(nodes)):
        nodes[i]["size"] = len(pack(i, lambda ref, d: (0, 0))) or BLK
        if joliet:
            nodes[i]["jsize"] = len(pack(i, lambda ref, d: (0, 0), True)) or BLK
    nvd = 1 + (1 if boot else 0) + (1 if joliet else 0)
    pos = 17 + nvd                                        # 0..15 system area, 16 PVD, then the boot record (El Torito), the SVD (Joliet), the terminator
    cat_blk = 0
    if boot:
        cat_blk = pos
        pos += 1
    for n in nodes:
        n["extent"] = pos
        pos += max(1, n["size"] // BLK)
    if joliet:
        for n in nodes:
            n["jextent"] = pos
            pos += max(1, n["jsize"] // BLK)
    file_ext = {}
    for i, n in enumerate(nodes):
        for name, v in n["node"].items():
            if not isinstance(v, dict):
                file_ext[(i, name)] = (pos, len(v))
                span = len(v)
                if name in multi:                         # scattered parts occupy whole slots: the last slot is a full part long
                    span = max(1, (len(v) + multi[name][0] - 1) // multi[name][0]) * multi[name][0]
                pos += max(0, (span + BLK - 1) // BLK)
    total = pos
    img = bytearray(total * BLK)
    for i, n in enumerate(nodes):
        for j in ((False, True) if joliet else (False,)):
            data = pack(i, lambda ref, d, i=i: file_ext[(i, ref)], j)
            ext = n["jextent"] if j else n["extent"]
            assert len(data) == (n["jsize"] if j else n["size"]), (len(data), n["size"])
            img[ext * BLK:ext * BLK + len(data)] = data
        for name, v in n["node"].items():
            if not isinstance(v, dict) and v:
                e, s = file_ext[(i, name)]
                if name in multi:                         # part k lives in slot k (or reversed when scattered)
                    chunk, scat = multi[name]
                    np_ = max(1, (s + chunk - 1) // chunk)
                    for k in range(np_):
                        slot = np_ - 1 - k if scat else k
                        piece = v[k * chunk:(k + 1) * chunk]
                        img[(e + slot * chunk // BLK) * BLK:(e + slot * chunk // BLK) * BLK + len(piece)] = piece
                else:
                    img[e * BLK:e * BLK + s] = v
    root = nodes[0]

    def locate(path):                                     # (directory index, leaf) of a file path
        node, parts = tree, path.strip("/").split("/")
        for p in parts[:-1]:
            node = node[p]
        return next(k for k, n in enumerate(nodes) if n["node"] is node), parts[-1]

    def volume_descriptor(kind, ext, size, ucs):
        vd = bytearray(BLK)
        vd[0] = kind
        vd[1:6] = b"CD001"
        vd[6] = 1
        if ucs:
            vd[8:40] = b"".join(" ".encode("utf-16-be") for _ in range(16))
            vd[40:72] = label.encode("utf-16-be")[:32].ljust(32, b"\0")
            vd[88:91] = b"%/E"                            # UCS-2 level 3
        else:
            vd[8:40] = b" " * 32
            vd[40:72] = label.encode().ljust(32)
        vd[80:88] = both32(total)
        vd[120:124] = both16(1)
        vd[124:128] = both16(1)
        vd[128:132] = both16(BLK)
        vd[156:190] = dir_record(ext, size, 2, b"\0", mtime)[:34]
        vd[881] = 1
        return vd

    img[16 * BLK:17 * BLK] = volume_descriptor(1, root["extent"], root["size"], False)
    vdn = 17
    if boot:
        br = bytearray(BLK)
        br[1:6] = b"CD001"
        br[6] = 1
        br[7:30] = b"EL TORITO SPECIFICATION"
        br[71:75] = struct.pack("<I", cat_blk)
        img[vdn * BLK:(vdn + 1) * BLK] = br
        vdn += 1
        cat = bytearray(BLK)
        cat[0], cat[1] = 1, boot[0].get("platform", 0)                  # validation entry
        cat[4:28] = b"NTOS test".ljust(24, b" ")
        cat[30], cat[31] = 0x55, 0xAA
        cat[28:30] = struct.pack("<H", (-sum(struct.unpack("<16H", bytes(cat[:32])) ) ) & 0xFFFF)
        o = 32
        for k, b in enumerate(boot):
            if k:                                                       # every further entry gets its own section header
                cat[o:o + 32] = bytes([0x91 if k == len(boot) - 1 else 0x90, b.get("platform", 0)]) + struct.pack("<H", 1) + bytes(28)
                o += 32
            bi, bn = locate(b["file"])
            cat[o] = 0x88
            cat[o + 1] = b.get("media", 0)
            cat[o + 2:o + 4] = struct.pack("<H", b.get("load_seg", 0))
            cat[o + 6:o + 8] = struct.pack("<H", b.get("sectors", 1))
            cat[o + 8:o + 12] = struct.pack("<I", file_ext[(bi, bn)][0])
            o += 32
        img[cat_blk * BLK:(cat_blk + 1) * BLK] = cat
    if joliet:
        img[vdn * BLK:(vdn + 1) * BLK] = volume_descriptor(2, root["jextent"], root["jsize"], True)
        vdn += 1
    term = bytearray(BLK)
    term[0] = 255
    term[1:6] = b"CD001"
    term[6] = 1
    img[vdn * BLK:(vdn + 1) * BLK] = term
    if hybrid:
        bi, bn = locate(hybrid["file"])
        first = file_ext[(bi, bn)][0] * (BLK // 512)                    # the file's first 512-byte sector
        count = len(nodes[bi]["node"][bn]) // 512
        mbr = bytearray(512)
        code = hybrid["mbr"]
        mbr[:len(code)] = code
        mbr[440:444] = b"NTOS"                                          # disk signature
        mbr[446:462] = bytes([0x80, 0xFE, 0xFF, 0xFF, 0xEF, 0xFE, 0xFF, 0xFF]) + struct.pack("<II", first, count)
        mbr[510], mbr[511] = 0x55, 0xAA
        img[0:512] = mbr
    return bytes(img)


if __name__ == "__main__":
    import sys
    out = sys.argv[1]
    open(out, "wb").write(make({"README.TXT": b"hello from the cd\n", "docs/Long File Name.txt": b"long name\n" * 50,
                                "docs/sub/deep.bin": bytes(range(256)) * 20}))
    print("wrote", out)
