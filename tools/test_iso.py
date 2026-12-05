# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Hosted tests of fs/iso9660 (ASan + UBSan): ISO images from tools/mkiso.py are listed and every file is read back and checksummed
against what went in; mutated images (fuzz) must never crash or hang. Run: python tools/test_iso.py [fuzz_iterations]"""
import os
import random
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import mkiso  # noqa: E402
import toolchain  # noqa: E402


def main():
    iters = int(sys.argv[1]) if len(sys.argv) > 1 else 300
    passed = failed = 0
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        exe = td / "test_iso.exe"
        r = subprocess.run([toolchain.tool("clang"), "-O1", "-g", "-std=c11", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                            "-Wall", "-Wextra", str(ROOT / "host" / "test_iso.c"), str(ROOT / "fs" / "iso9660" / "iso9660.c"), "-o", str(exe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            return 1
        res_dir = subprocess.run([toolchain.tool("clang"), "-print-resource-dir"], capture_output=True, text=True).stdout.strip()
        env = dict(os.environ)
        env["PATH"] = str(Path(res_dir) / "lib" / "windows") + os.pathsep + env["PATH"]
        env.setdefault("ASAN_OPTIONS", "detect_leaks=0")

        def run(*a):
            return subprocess.run([str(exe), *map(str, a)], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=600, env=env)

        def check(ok, what, out=""):
            nonlocal passed, failed
            if ok:
                passed += 1
            else:
                failed += 1
                print("FAIL", what, out.strip()[:600])

        rng = random.Random(307)
        trees = {
            "basic": {"README.TXT": b"hello\n", "docs/Long File Name.txt": b"long\n" * 100, "docs/sub/deep.bin": bytes(range(256)) * 20, "empty.dat": b""},
            "many": {f"dir/file{i:04d}.txt": bytes([i & 255]) * (i % 700) for i in range(180)},          # a directory spanning several blocks
            "big": {"big.bin": bytes(rng.randrange(256) for _ in range(300000)), "z/zero.bin": bytes(70000)},
            "names": {"MiXeD Case.Name.With.Dots.TXT": b"a", "a" * 100 + ".txt": b"b", "UPPER.TXT": b"c", "lower.txt": b"d", "x": b"e"},
            # Joliet (no Rock Ridge): long, mixed-case, non-ASCII names come from the UCS-2 tree; "joliet+rr" has both and must list the same
            "joliet": {"Ein sehr langer Dateiname mit Leerzeichen.Und.Punkten.txt": b"j1", "Ünïcode Fïle ☃.txt": b"j2", "日本語/テスト ファイル.txt": b"j3" * 700,
                       "emoji 😀 name.dat": b"j4", "Mixed CASE/Sub Dir/deep file.bin": bytes(range(256)) * 9, "README": b"j5"},
            "joliet+rr": {"Long Name With Spaces And More Than Eight Chars.Dat": b"k1", "dir one/Fichier été.txt": b"k2" * 900},
            # multi-extent files: contiguous parts are one extent; scattered parts (up to 8 extents) are listed with an extent list, more are left out
            "multi": {"Split file.bin": bytes(rng.randrange(256) for _ in range(50000)), "Scatter file.bin": bytes(rng.randrange(256) for _ in range(30000)),
                      "Toomany file.bin": bytes(rng.randrange(256) for _ in range(40000)),
                      "plain.txt": b"plain"},
            "boot": {"boot/boot.img": bytes(rng.randrange(256) for _ in range(2048)), "efi/efiboot.img": bytes(rng.randrange(256) for _ in range(4096)), "README": b"r"},
        }
        opts = {"joliet": {"joliet": True, "rock": False}, "joliet+rr": {"joliet": True, "rock": True},
                "multi": {"multi": {"Split file.bin": (4096, False), "Scatter file.bin": (4096, True), "Toomany file.bin": (4096, True)}},
                "boot": {"boot": [{"file": "boot/boot.img", "platform": 0, "sectors": 4}, {"file": "efi/efiboot.img", "platform": 0xEF, "sectors": 8}]}}
        omit = {"multi": {"/Toomany file.bin"}}                  # 10 scattered parts: more than the 8 extents a file may have
        for tag, files in trees.items():
            img = td / f"{tag}.iso"
            img.write_bytes(mkiso.make(files, label="TEST " + tag.upper(), **opts.get(tag, {})))
            res = run("list", img)
            got = {}
            label = ""
            boots = []
            for line in res.stdout.splitlines():
                if line.startswith("label="):
                    label = line[6:]
                    continue
                if line.startswith("boot="):
                    boots.append(line[5:])
                    continue
                path, size, crc = line.rsplit(" ", 2)
                got[path] = (int(size), crc)
            want = {}
            for path, data in files.items():
                parts = path.split("/")
                for k in range(1, len(parts)):
                    want["/" + "/".join(parts[:k]) + "/"] = (0, "0")
                want["/" + path] = (len(data), "%08x" % (zlib.crc32(data) & 0xFFFFFFFF))
            for o in omit.get(tag, ()):
                want.pop(o, None)
            ok = res.returncode == 0 and got == want and label == "TEST " + tag.upper()
            if ok and tag == "boot":                              # the catalog: BIOS entry then UEFI entry, each pointing at its image
                raw = img.read_bytes()
                exp = [(0, 4, files["boot/boot.img"]), (0xEF, 8, files["efi/efiboot.img"])]
                ok = len(boots) == 2
                for b, (plat, secs, data) in zip(boots, exp):
                    f = b.split()
                    ok = ok and int(f[0]) == plat and int(f[1]) == 0 and int(f[2]) == secs and int(f[4]) == 0x88 and raw[int(f[3]) * 2048:int(f[3]) * 2048 + len(data)] == data
            elif ok and tag != "boot" and boots != ["none 1"]:
                ok = False                                        # a disc without a boot record reports "not bootable"
            check(ok, f"iso tree {tag}", f"rc={res.returncode} got={sorted(got.items())[:6]} want={sorted(want.items())[:6]} {res.stderr[:300]}" if not ok else "")
            if ok:
                print(f"iso {tag}: {len(files)} files listed, names + sizes + CRC32 of every file match, label ok")
        for i, tag in enumerate(trees):
            res = run("fuzz", td / f"{tag}.iso", 2000 + i, iters)
            check(res.returncode == 0 and "OK fuzz" in res.stdout, f"iso fuzz {tag}", res.stdout + res.stderr)
            if res.returncode == 0:
                print(f"iso fuzz {tag}: {res.stdout.strip()}")
    print(f"test_iso: {passed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
