# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Host test of fs/fat: Python-built FAT12/16/32 images (long names, fragmentation, nested dirs) are walked
by the real C code under ASan/UBSan and compared with a manifest; then corrupt-image fuzzing and chain loops.
    python tools/test_fat.py [fuzz-iterations]"""
import os
import random
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import mkfat  # noqa: E402
import toolchain  # noqa: E402


def files_for(rng):
    f = {"README.TXT": b"hello\n", "Long File Name.txt": rng.randbytes(5000), "empty.dat": b"",
         "café €.txt": b"unicode name", "lower.txt": b"abc", "dir/sub/deep/file.bin": rng.randbytes(70000),
         "dir/second.bin": rng.randbytes(513), "dir/A B C.cfg": b"x" * 512, "big.bin": rng.randbytes(300000),
         "exact512.bin": rng.randbytes(512), "exact1024.bin": rng.randbytes(1024), "emptydir": None}
    for i in range(40):
        f[f"many/file number {i:03d}.dat"] = rng.randbytes(rng.randrange(0, 3000))
    return f


def main():
    iters = int(sys.argv[1]) if len(sys.argv) > 1 else 300
    passed = failed = 0
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        exe = td / "test_fat.exe"
        r = subprocess.run([toolchain.tool("clang"), "-O1", "-g", "-std=c11", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                            "-Wall", "-Wextra", str(ROOT / "host" / "test_fat.c"), str(ROOT / "fs" / "fat" / "fat.c"), "-o", str(exe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            return 1
        res_dir = subprocess.run([toolchain.tool("clang"), "-print-resource-dir"], capture_output=True, text=True).stdout.strip()
        env = dict(os.environ)
        env["PATH"] = str(Path(res_dir) / "lib" / "windows") + os.pathsep + env["PATH"]
        env.setdefault("ASAN_OPTIONS", "detect_leaks=0")

        def run(*a):
            return subprocess.run([str(exe), *map(str, a)], capture_output=True, text=True, timeout=600, env=env)

        def check(ok, what, out=""):
            nonlocal passed, failed
            if ok:
                passed += 1
            else:
                failed += 1
                print("FAIL", what, out.strip()[:600])

        rng = random.Random(307)
        images = []
        for fat in (12, 16, 32):
            for frag in (False, True):
                files = files_for(rng)
                if fat == 12:
                    files = {k: v for k, v in files.items() if k != "big.bin"}     # fits a floppy
                    files["big.bin"] = rng.randbytes(300000)
                name = f"fat{fat}{'f' if frag else ''}"
                img = td / (name + ".img"); man = td / (name + ".txt")
                data = mkfat.make(files, fat=fat, fragment=frag, seed=len(images), lower_case_83=True)
                img.write_bytes(data)
                expect = dict(files)
                # manifest: directories implied by paths too
                full = dict(expect)
                for p in list(expect):
                    parts = p.split("/")
                    for i in range(1, len(parts)):
                        full.setdefault("/".join(parts[:i]), None)
                man.write_bytes(mkfat.manifest(full).encode("utf-8"))
                res = run("check", img, man, "NTOSTEST", "0x1234ABCD")
                check(res.returncode == 0 and res.stdout.startswith("OK"), f"check {name}", res.stdout + res.stderr)
                images.append(img)
        for img in images:
            res = run("loop", img)
            check(res.returncode == 0 and "OK" in res.stdout, f"chain loops {img.name}", res.stdout + res.stderr)
        for i, img in enumerate(images):
            res = run("fuzz", img, 1000 + i, iters)
            check(res.returncode == 0 and "OK fuzz" in res.stdout, f"fuzz {img.name}", res.stdout + res.stderr)
            if res.returncode == 0:
                print(img.name, res.stdout.strip())
    print(f"test_fat: {passed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
