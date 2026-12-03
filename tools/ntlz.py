# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""NTLZ packer: wraps a raw LZMA1 stream in the 24-byte header described in lib/lzma.h.

    python tools/ntlz.py IN OUT      compress IN into OUT
Library use: pack(data) -> bytes.
"""
import lzma
import struct
import sys

LC, LP, PB = 3, 0, 2
DICT = 1 << 23            # 8 MiB: bigger than any boot file, so repeats anywhere in the file are found


def pack(data: bytes, dict_size: int = DICT) -> bytes:
    filt = [{"id": lzma.FILTER_LZMA1, "preset": 9 | lzma.PRESET_EXTREME,
             "dict_size": dict_size, "lc": LC, "lp": LP, "pb": PB}]
    stream = lzma.compress(data, format=lzma.FORMAT_RAW, filters=filt)
    props = (PB * 5 + LP) * 9 + LC
    return struct.pack("<4sBBHIIQ", b"NTLZ", props, 0, 0, dict_size, len(stream), len(data)) + stream


def main(argv):
    if len(argv) != 3:
        print(__doc__)
        return 2
    data = open(argv[1], "rb").read()
    out = pack(data)
    open(argv[2], "wb").write(out)
    print(f"ntlz: {argv[1]} {len(data)} -> {len(out)} bytes ({100 * len(out) // max(1, len(data))}%)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
