# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Add-on packages (.NPK, format in gui/app/addon.h) and add-on disks.

    python tools/mkaddon.py pack OUT.NPK MANIFEST [DEST=SRC ...]      one package
    python tools/mkaddon.py disk OUT.IMG LABEL PKG.NPK [PKG.NPK ...]  a 1.44 MB FAT12 data floppy with ADDONS/*.NPK
Library use: pack(manifest, {name: bytes}) -> bytes; disk(label, {"NAME.NPK": bytes}) -> image bytes.
"""
import struct
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mkfloppy  # noqa: E402
import ntlz      # noqa: E402

MANIFEST_MAX = 4096


def payload(files) -> bytes:
    out = [struct.pack("<I", len(files))]
    for name, data in files.items():
        n = name.encode()
        out.append(struct.pack("<HHI", len(n), 0, len(data)) + n + data)
    return b"".join(out)


def pack(manifest: str, files) -> bytes:
    m = manifest.encode()
    assert 0 < len(m) <= MANIFEST_MAX, "manifest too long"
    p = payload(files)
    return b"NPK1" + struct.pack("<III", len(m), len(p), zlib.crc32(p)) + m + ntlz.pack(p)


# a non-bootable boot sector: jumps over the BPB, prints a line and waits for a key, then reboots via int 19h
_MSG = b"This is an NTOS add-on disk, not a boot disk. Boot NTOS, then swap disks. Press a key.\r\n\0"


def _stage1() -> bytes:
    code = bytes([0xFA, 0x31, 0xC0, 0x8E, 0xD8, 0xFB,            # cli; xor ax,ax; mov ds,ax; sti
                  0xBE]) + struct.pack("<H", 0x7C00 + 62 + 22) + bytes([   # mov si, msg
                  0xAC, 0x08, 0xC0, 0x74, 0x06, 0xB4, 0x0E, 0xCD, 0x10, 0xEB, 0xF5,   # lodsb; or al,al; jz +6; int 10h; jmp
                  0x31, 0xC0, 0xCD, 0x16, 0xCD, 0x19])            # xor ax,ax; int 16h; int 19h
    s = bytearray(512)
    s[0:3] = b"\xEB\x3C\x90"                                      # jmp 0x3E
    s[62:62 + len(code)] = code
    s[62 + 22:62 + 22 + len(_MSG)] = _MSG
    s[510:512] = b"\x55\xAA"
    return bytes(s)


def disk(label: str, pkgs, extra=None) -> bytes:
    b = mkfloppy.Builder()
    for name, data in pkgs.items():
        b.add_file("ADDONS/" + name.upper(), data)
    for name, data in (extra or {}).items():
        b.add_file(name, data)
    img = bytearray(b.build(_stage1(), b""))
    lab = label.upper().encode()[:11].ljust(11)                  # own label + serial: never taken for the boot disk
    img[43:54] = lab
    img[39:43] = struct.pack("<I", zlib.crc32(lab) | 1)
    return bytes(img)


def main(argv):
    if len(argv) >= 3 and argv[1] == "pack":
        files = {}
        for spec in argv[4:]:
            dest, _, src = spec.partition("=")
            files[dest] = Path(src).read_bytes()
        data = pack(Path(argv[3]).read_text(), files)
        Path(argv[2]).write_bytes(data)
        print(f"mkaddon: {argv[2]} {len(data)} bytes ({sum(map(len, files.values()))} unpacked)")
        return 0
    if len(argv) >= 5 and argv[1] == "disk":
        img = disk(argv[3], {Path(p).name: Path(p).read_bytes() for p in argv[4:]})
        Path(argv[2]).write_bytes(img)
        print(f"mkaddon: {argv[2]} {len(img)} bytes")
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
