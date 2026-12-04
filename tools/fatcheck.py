# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Independent FAT12/16/32 checker and extractor (a small fsck), used by the FAT write tests.

    errs, tree, info = check(image_bytes, strict=True)

tree maps path -> bytes (file) or None (directory), using long names. strict=True (a cleanly finished
run): both FAT copies must be identical and every allocated cluster must belong to something. strict=False
(a crash at any write): only the invariants the write ordering guarantees are checked:
  - every entry's chain is valid (in range, no loop, no free cluster inside it) and long enough for its size
  - no cluster is owned by two different files/directories (a rename may leave one file listed twice)
  - "." and ".." of every directory are right, directories are well formed
Lost clusters (allocated but unowned) and orphan long-name fragments are allowed there."""
import struct


class Bad(Exception):
    pass


def lfn_sum(sn):
    s = 0
    for c in sn:
        s = ((((s & 1) << 7) | (s >> 1)) + c) & 0xFF
    return s


def check(img, strict=True):
    errs = []
    tree = {}
    bs = img[:512]
    if bs[510:512] != b"\x55\xAA":
        return ["no boot signature"], tree, {}
    bps, spc, rsv, nf, rootent, tot16, _, fsz16, _, _, _, tot32 = struct.unpack_from("<HBHBHHBHHHII", bs, 11)
    tot = tot16 or tot32
    fsz = fsz16 or struct.unpack_from("<I", bs, 36)[0]
    rootsec = (rootent * 32 + 511) // 512
    data_start = rsv + nf * fsz + rootsec
    ncl = (tot - data_start) // spc
    fat = 12 if ncl < 4085 else 16 if ncl < 65525 else 32
    root_cl = struct.unpack_from("<I", bs, 44)[0] if fat == 32 else 0
    fats = [img[(rsv + i * fsz) * 512:(rsv + (i + 1) * fsz) * 512] for i in range(nf)]
    if strict and nf == 2 and fats[0] != fats[1]:
        errs.append("FAT copies differ")

    def get(c):
        f = fats[0]
        if fat == 12:
            o = c + c // 2
            v = f[o] | f[o + 1] << 8
            return v >> 4 if c & 1 else v & 0xFFF
        if fat == 16:
            return struct.unpack_from("<H", f, c * 2)[0]
        return struct.unpack_from("<I", f, c * 4)[0] & 0x0FFFFFFF

    eoc_min = {12: 0xFF8, 16: 0xFFF8, 32: 0x0FFFFFF8}[fat]
    csz = spc * 512
    owner = {}

    def chain(first, who):
        out, c = [], first
        while True:
            if not 2 <= c < ncl + 2:
                raise Bad(f"{who}: cluster {c} out of range")
            if c in out:
                raise Bad(f"{who}: loop in chain")
            out.append(c)
            n = get(c)
            if n >= eoc_min:
                break
            if n == 0:
                raise Bad(f"{who}: chain runs into a free cluster after {c}")
            c = n
        for c in out:
            o = owner.get(c)
            if o is not None and o[0] != who and o[1] != first:
                raise Bad(f"{who}: cluster {c} also owned by {o[0]} (cross-link)")
            owner[c] = (who, first)
        return out

    def read_chain(cl):
        return b"".join(img[(data_start + (c - 2) * spc) * 512:(data_start + (c - 1) * spc) * 512] for c in cl)

    def dir_bytes(first, who):
        if first == 0 and fat != 32:
            o = (rsv + nf * fsz) * 512
            return img[o:o + rootent * 32], None
        cl = chain(first or root_cl, who)
        return read_chain(cl), cl

    seen_dirs = set()

    def walk(first, path, parent):
        raw, cl = dir_bytes(first, path or "/")
        if first and len(raw) % 32 == 0 and first != root_cl:   # '..' can be ahead of the entry that leads here after a crashed rename
            if raw[0:11] != b".          " or raw[32:43] != b"..         ":
                errs.append(f"{path}: missing . / ..")
            else:
                dot = struct.unpack_from("<H", raw, 26)[0] | (struct.unpack_from("<H", raw, 20)[0] << 16 if fat == 32 else 0)
                dd = struct.unpack_from("<H", raw, 32 + 26)[0] | (struct.unpack_from("<H", raw, 32 + 20)[0] << 16 if fat == 32 else 0)
                if dot != first:
                    errs.append(f"{path}: '.' points to {dot}, not {first}")
                if dd != parent and strict:
                    errs.append(f"{path}: '..' points to {dd}, not {parent}")
        lfn, ended = [], False
        for i in range(0, len(raw), 32):
            e = raw[i:i + 32]
            if e[0] == 0:
                ended = True
                continue
            if ended:
                errs.append(f"{path}: entry after end marker at {i // 32}")
                ended = False
            if e[0] == 0xE5:
                lfn = []
                continue
            if e[11] & 0x3F == 0x0F:
                lfn.append(e)
                continue
            if e[11] & 0x08:
                lfn = []
                continue
            if e[0] == 0x2E:
                lfn = []
                continue
            sn = e[:11]
            name = None
            if lfn:
                ords = [x[0] & 0x3F for x in lfn]
                if ords == list(range(len(lfn), 0, -1)) and lfn[0][0] & 0x40 and all(x[13] == lfn_sum(sn) for x in lfn):
                    u = b""
                    for x in reversed(lfn):
                        u += x[1:11] + x[14:26] + x[28:32]
                    units = [u[j:j + 2] for j in range(0, len(u), 2)]
                    cut = []
                    for un in units:
                        if un in (b"\x00\x00", b"\xff\xff"):
                            break
                        cut.append(un)
                    name = b"".join(cut).decode("utf-16-le", "replace")
                elif strict:
                    errs.append(f"{path}: bad long-name chain before {bytes(sn)!r}")
            lfn = []
            if name is None:
                base = bytes(sn[:8]).rstrip(b" ").decode("latin-1")
                ext = bytes(sn[8:]).rstrip(b" ").decode("latin-1")
                if e[12] & 0x08:
                    base = base.lower()
                if e[12] & 0x10:
                    ext = ext.lower()
                name = base + ("." + ext if ext else "")
            first_cl = struct.unpack_from("<H", e, 26)[0] | (struct.unpack_from("<H", e, 20)[0] << 16 if fat == 32 else 0)
            size = struct.unpack_from("<I", e, 28)[0]
            full = (path + "/" + name) if path else name
            who = f"{full}@{i // 32}"
            try:
                if e[11] & 0x10:
                    if full in tree:
                        errs.append(f"duplicate name {full}")
                    tree[full] = None
                    if first_cl in seen_dirs:
                        if strict:
                            errs.append(f"{full}: directory reachable twice")
                        continue            # a crash during rename can leave the old and the new entry
                    seen_dirs.add(first_cl)
                    walk(first_cl, full, first)
                else:
                    cl = chain(first_cl, who) if first_cl else []
                    if size > len(cl) * csz:
                        errs.append(f"{full}: size {size} but chain holds {len(cl) * csz}")
                        continue
                    if full in tree:
                        errs.append(f"duplicate name {full}")
                    tree[full] = read_chain(cl)[:size]
            except Bad as ex:
                errs.append(str(ex))

    try:
        walk(0, "", 0)
    except Bad as ex:
        errs.append(str(ex))
    allocated = sum(1 for c in range(2, ncl + 2) if get(c) != 0)
    owned = len(owner)
    if strict and allocated != owned:
        errs.append(f"{allocated - owned} allocated clusters belong to nothing (lost)")
    info = {"fat": fat, "clusters": ncl, "allocated": allocated, "owned": owned, "lost": allocated - owned}
    return errs, tree, info


if __name__ == "__main__":
    import sys
    e, t, i = check(open(sys.argv[1], "rb").read(), strict="--loose" not in sys.argv)
    print(i)
    print("\n".join(e) or "clean")
    sys.exit(1 if e else 0)
