# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Minimal ISO 9660 image builder (test fixture for fs/iso9660): level-1 names plus Rock Ridge NM long names.
No path tables, no boot catalog: enough for the NTOS reader and for QEMU to attach as a CD-ROM."""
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


def make(files, label="NTOSISO", mtime=1767225600, hidden=()):
    """files: {"dir/sub/name.ext": bytes}. Returns the image."""
    tree = {}
    for path, data in files.items():
        node = tree
        parts = path.strip("/").split("/")
        for p in parts[:-1]:
            node = node.setdefault(p, {})
        node[parts[-1]] = data

    # layout: assign extents (dirs first in BFS order, then files)
    blocks = [None] * 18                                  # 0..15 system area, 16 PVD, 17 terminator
    nodes = []                                            # (dict_node, parent_index)

    def collect(node, parent):
        idx = len(nodes)
        nodes.append({"node": node, "parent": parent, "extent": 0, "size": 0})
        for name in sorted(node):
            if isinstance(node[name], dict):
                collect(node[name], idx)
        return idx
    collect(tree, 0)

    def build_dir(i, extents, file_extents):
        d = nodes[i]
        used = set()
        recs = [dir_record(d["extent"], 0, 2, b"\0", mtime), dir_record(nodes[d["parent"]]["extent"], 0, 2, b"\1", mtime)]
        for name in sorted(d["node"], key=lambda s: s.upper()):
            v = d["node"][name]
            isd = isinstance(v, dict)
            iname = iso_name(name, isd, used)
            on_disk = (iname if isd else iname + ";1")
            su = nm(name) if name != on_disk else b""
            flags = 2 if isd else (1 if name in hidden else 0)
            if isd:
                j = next(k for k, n in enumerate(nodes) if n["node"] is v)
                recs.append(("D", j, on_disk.encode(), su))
            else:
                recs.append(("F", name, on_disk.encode(), su))
        return recs

    # first pass: sizes of directories (records must not cross block boundaries)
    def pack(i, resolve):
        d = nodes[i]
        out = bytearray()
        for r in build_dir(i, None, None):
            if isinstance(r, bytes):
                rec = r
            else:
                kind, ref, nb, su = r
                if kind == "D":
                    rec = dir_record(nodes[ref]["extent"], nodes[ref]["size"], 2, nb, mtime, su)
                else:
                    ext, size = resolve(ref, d)
                    rec = dir_record(ext, size, 1 if ref in hidden else 0, nb, mtime, su)
            if len(out) % BLK + len(rec) > BLK:
                out += bytes(BLK - len(out) % BLK)
            out += rec
        return bytes(out) + bytes((-len(out)) % BLK or 0)

    for i in range(len(nodes)):
        nodes[i]["size"] = len(pack(i, lambda ref, d: (0, 0))) or BLK
    pos = 18
    for n in nodes:
        n["extent"] = pos
        pos += max(1, n["size"] // BLK)
    file_ext = {}
    for i, n in enumerate(nodes):
        for name, v in n["node"].items():
            if not isinstance(v, dict):
                file_ext[(i, name)] = (pos, len(v))
                pos += max(0, (len(v) + BLK - 1) // BLK)
    total = pos
    img = bytearray(total * BLK)
    for i, n in enumerate(nodes):
        data = pack(i, lambda ref, d, i=i: file_ext[(i, ref)])
        assert len(data) == n["size"], (len(data), n["size"])
        img[n["extent"] * BLK:n["extent"] * BLK + len(data)] = data
        for name, v in n["node"].items():
            if not isinstance(v, dict) and v:
                e, s = file_ext[(i, name)]
                img[e * BLK:e * BLK + s] = v
    root = nodes[0]
    pvd = bytearray(BLK)
    pvd[0] = 1
    pvd[1:6] = b"CD001"
    pvd[6] = 1
    pvd[8:40] = b" " * 32
    pvd[40:72] = label.encode().ljust(32)
    pvd[80:88] = both32(total)
    pvd[120:124] = both16(1)
    pvd[124:128] = both16(1)
    pvd[128:132] = both16(BLK)
    pvd[156:190] = dir_record(root["extent"], root["size"], 2, b"\0", mtime)[:34]
    pvd[881] = 1
    img[16 * BLK:17 * BLK] = pvd
    term = bytearray(BLK)
    term[0] = 255
    term[1:6] = b"CD001"
    term[6] = 1
    img[17 * BLK:18 * BLK] = term
    return bytes(img)


if __name__ == "__main__":
    import sys
    out = sys.argv[1]
    open(out, "wb").write(make({"README.TXT": b"hello from the cd\n", "docs/Long File Name.txt": b"long name\n" * 50,
                                "docs/sub/deep.bin": bytes(range(256)) * 20}))
    print("wrote", out)
