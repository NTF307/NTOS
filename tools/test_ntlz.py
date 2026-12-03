# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Host test for lib/lzma.c against Python's LZMA encoder (tools/ntlz.py).

Builds a tiny Windows harness around lib/lzma.c, then round-trips: empty, tiny,
random, highly repetitive, mixed, every built boot file that exists, plus
corrupted and truncated streams (which must fail cleanly, never crash).
Run from the repo root: python tools/test_ntlz.py
"""
import os
import random
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import ntlz        # noqa: E402
import toolchain   # noqa: E402

HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include "lzma.h"
int main(int argc, char **argv) {
    FILE *f = fopen(argv[1], "rb"); if (!f) return 3;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *in = malloc(n + 1); fread(in, 1, n, f); fclose(f);
    unsigned long long un = 0;
    if (!ntlz_probe(in, n, &un)) { puts("noprobe"); return 1; }
    if (un > (1ull << 28)) { puts("toolarge"); return 1; }
    unsigned char *out = malloc(un + 1); static unsigned short work[NTLZ_WORK_SIZE / 2];
    if (ntlz_decode(in, n, out, un, work)) { puts("corrupt"); return 1; }
    f = fopen(argv[2], "wb"); fwrite(out, 1, un, f); fclose(f);
    return 0;
}
"""


def main():
    passed = failed = 0
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        (td / "h.c").write_text(HARNESS)
        exe = td / "ntlz_test.exe"
        r = subprocess.run([toolchain.tool("clang"), "-O1", "-std=c11", "-fsanitize=address,undefined",
                            "-I", str(ROOT / "lib"), "-I", str(ROOT / "include"),
                            str(td / "h.c"), str(ROOT / "lib" / "lzma.c"), "-o", str(exe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            return 1
        res_dir = subprocess.run([toolchain.tool("clang"), "-print-resource-dir"], capture_output=True, text=True).stdout.strip()
        env = dict(os.environ)          # ASan runtime DLL lives in the clang resource dir
        env["PATH"] = str(Path(res_dir) / "lib" / "windows") + os.pathsep + env["PATH"]
        env.setdefault("ASAN_OPTIONS", "detect_leaks=0")

        def decode(packed):
            p, o = td / "in.ntlz", td / "out.bin"
            p.write_bytes(packed)
            if o.exists():
                o.unlink()
            res = subprocess.run([str(exe), str(p), str(o)], capture_output=True, text=True, timeout=60, env=env)
            return res.returncode, (o.read_bytes() if o.exists() else None), res.stdout + res.stderr

        def check(ok, what):
            nonlocal passed, failed
            if ok:
                passed += 1
            else:
                failed += 1
                print("FAIL", what)

        rnd = random.Random(307)
        cases = {
            "empty": b"",
            "one byte": b"A",
            "zeros 1M": bytes(1 << 20),
            "random 64K": bytes(rnd.getrandbits(8) for _ in range(65536)),
            "text": b"NTOS is a small operating system. " * 3000,
            "short repeats": bytes(rnd.choice(b"abcab") for _ in range(200000)),
            "mixed": b"".join(bytes(rnd.getrandbits(8) for _ in range(rnd.randint(1, 300))) * rnd.randint(1, 40)
                               for _ in range(400)),
        }
        for name in ("NTOS.SYS", "RAMDISK.IMG", "stage2.bin"):
            for p in (ROOT / "build").rglob(name):
                cases[f"build {name}"] = p.read_bytes()
                break
        for name, data in cases.items():
            packed = ntlz.pack(data)
            rc, out, msg = decode(packed)
            check(rc == 0 and out == data, f"round trip {name} ({len(data)} B): rc={rc} {msg.strip()}")

        # damage must be detected or at least never crash / overrun (ASan would abort with rc != 0/1)
        base = ntlz.pack(cases["mixed"])
        for i in range(60):
            b = bytearray(base)
            k = rnd.randrange(24, len(b))
            b[k] ^= 1 << rnd.randrange(8)
            rc, out, msg = decode(bytes(b))
            check(rc in (0, 1) and "AddressSanitizer" not in msg and "runtime error" not in msg,
                  f"bit flip {i} at {k}: rc={rc} {msg.strip()[:200]}")
        for cut in (24, 25, 30, len(base) // 2, len(base) - 1):   # the last bytes may only hold the end marker
            b = bytearray(base[:cut])
            b[12:16] = (cut - 24).to_bytes(4, "little")
            rc, out, msg = decode(bytes(b))
            check((rc == 1 or (rc == 0 and out == cases["mixed"])) and "AddressSanitizer" not in msg, f"truncated at {cut}: rc={rc} {msg.strip()[:200]}")
        rc, _, _ = decode(b"NTLX" + base[4:])
        check(rc == 1, "bad magic rejected")

    print(f"ntlz tests: {passed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
