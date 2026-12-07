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
import fatcheck  # noqa: E402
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
        # ---- write tests: random operations vs a model, checked by the independent fatcheck.py ----
        wexe = td / "test_fat_w.exe"
        r = subprocess.run([toolchain.tool("clang"), "-O1", "-g", "-std=c11", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                            "-Wall", "-Wextra", str(ROOT / "host" / "test_fat_w.c"), str(ROOT / "fs" / "fat" / "fat.c"), "-o", str(wexe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            return 1

        def runw(*a):
            return subprocess.run([str(wexe), *map(str, a)], capture_output=True, text=True, timeout=900, env=env)

        nops = int(os.environ.get("FAT_OPS", "150"))
        for fat, frag, seed, mode in [(f, g, s, m) for m in ("ops", "injops") for f in (12, 16, 32) for g in (False, True) for s in (1, 2)]:
            if True:
                if True:
                    base = td / f"w{fat}{frag}{seed}.img"
                    base.write_bytes(mkfat.make({}, fat=fat, fragment=frag, seed=seed))
                    out, man = td / "wout.img", td / "wout.txt"
                    res = runw(mode, base, seed * 7919 + fat, nops, out, man)
                    ok = res.returncode == 0 and res.stdout.startswith("OK")
                    detail = res.stdout + res.stderr
                    if ok:
                        errs, tree, info = fatcheck.check(out.read_bytes(), strict=(mode == "ops"))      # injops: a failed shrink may leak its tail
                        want = {}
                        for line in man.read_text(encoding="utf-8").splitlines():
                            p, sz, crc = line.rsplit(" ", 2)
                            want[p] = None if sz == "-" else (int(sz), crc)
                        import zlib
                        got = {p: (None if d is None else (len(d), "%08x" % zlib.crc32(d))) for p, d in tree.items()}
                        if errs:
                            ok, detail = False, "fatcheck: " + "; ".join(errs[:5])
                        elif got != want:
                            diff = sorted(set(got.items(), key=str) ^ set(want.items(), key=str)) if False else [k for k in set(got) | set(want) if got.get(k) != want.get(k)]
                            ok, detail = False, "tree differs from model: " + ", ".join(diff[:5])
                        else:
                            detail = f"{info}"
                    check(ok, f"write {mode} FAT{fat}{' frag' if frag else ''} seed {seed}", detail)
                    if ok:
                        print(f"write {mode} FAT{fat}{' frag' if frag else ''} seed {seed}: {nops} ops OK, fatcheck clean ({info['owned']} clusters, lost {info['lost']})")

        # ---- PANIC.LOG: a contiguous file must skip the FAT12 cluster whose entry straddles two FAT sectors ----
        cb = td / "contig.img"
        cb.write_bytes(mkfat.make({"KEEP.TXT": b"x" * 3000}, fat=12, sectors=2880, spc=1, seed=3))
        res = runw("contig", cb)
        check(res.returncode == 0 and res.stdout.startswith("OK"), "contiguous file skips a straddling FAT12 cluster", res.stdout + res.stderr)
        # ---- fat_create_contig: EEXIST, and one failing device write at every position leaves the volume as it was (free count, entries, fatcheck) ----
        for fat in (12, 16, 32):
            cimg, cout = td / f"contig2-{fat}.img", td / f"contig2-{fat}.out"
            cimg.write_bytes(mkfat.make({"KEEP.TXT": b"x" * 3000}, fat=fat, seed=5))     # FAT32 images carry a valid FSInfo
            res = runw("contig2", cimg, cout)
            ok = res.returncode == 0 and res.stdout.startswith("OK")
            detail = res.stdout + res.stderr
            if ok:
                errs, _tree, _info = fatcheck.check(cout.read_bytes(), strict=True)
                if errs:
                    ok, detail = False, "fatcheck: " + "; ".join(errs[:5])
            check(ok, f"fat_create_contig FAT{fat}: EEXIST, failure injection, free count, fatcheck", detail)

        # ---- mount-time lost-cluster sweep: a removed-behind-its-back file is freed, a failed truncate leaves nothing lost (strict fsck of every run), read-only mounts are untouched ----
        for fat in (12, 16, 32):
            simg = td / f"sweep{fat}.img"
            data = bytearray(mkfat.make({"KEEP.TXT": b"x" * 3000, "dir/two.bin": bytes(range(256)) * 9}, fat=fat, seed=7))
            simg.write_bytes(bytes(data))
            res = runw("sweep", simg, td / f"sweepout{fat}")
            ok = res.returncode == 0 and res.stdout.startswith("OK")
            detail = res.stdout + res.stderr
            if ok:
                runs = sorted(td.glob(f"sweepout{fat}.*.img"))
                for im in runs:
                    errs, _tree, _info = fatcheck.check(im.read_bytes(), strict=True)
                    if errs:
                        ok, detail = False, f"{im.name} fatcheck: " + "; ".join(errs[:4])
                        break
                else:
                    detail = f"{len(runs)} dumped runs strict-clean; " + res.stdout.strip()
            check(ok, f"mount-time lost-cluster sweep FAT{fat}", detail)
            if ok:
                print(f"FAT{fat}: {detail}")

        # ---- fat_check (the read-only fsck): clean volume, every kind of damage counted, never writes, a failing read at every position gives an error ----
        cexe = td / "test_fat_check.exe"
        r = subprocess.run([toolchain.tool("clang"), "-O1", "-g", "-std=c11", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                            "-Wall", "-Wextra", str(ROOT / "host" / "test_fat_check.c"), str(ROOT / "fs" / "fat" / "fat.c"), "-o", str(cexe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            return 1
        for fat in (12, 16, 32):
            cimg = td / f"check{fat}.img"
            cimg.write_bytes(mkfat.make({"x.txt": b"hello"}, fat=fat, seed=11))
            res = subprocess.run([str(cexe), str(cimg)], capture_output=True, text=True, timeout=300, env=env)
            check(res.returncode == 0, f"fat_check FAT{fat}", (res.stdout + res.stderr).strip())
            print(res.stdout.strip().splitlines()[-1] if res.stdout.strip() else res.stderr.strip())

        # ---- failure injection: one device write / read fails at every position inside each write call; the volume mounts, untouched files are intact,
        # a call that reported success has happened, a failed one left the old or the full new state, and fatcheck (strict) is clean after remount + sweep ----
        iexe = td / "test_fat_inject.exe"
        r = subprocess.run([toolchain.tool("clang"), "-O1", "-g", "-std=c11", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                            "-Wall", "-Wextra", str(ROOT / "host" / "test_fat_inject.c"), str(ROOT / "fs" / "fat" / "fat.c"), "-o", str(iexe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            return 1
        for fat in (12, 16, 32):
            iimg = td / f"inject{fat}.img"
            iimg.write_bytes(mkfat.make({"x.txt": b"hello"}, fat=fat, seed=9))
            res = subprocess.run([str(iexe), str(iimg), str(td / f"injout{fat}")], capture_output=True, text=True, timeout=900, env=env)
            ok = res.returncode == 0 and res.stdout.startswith("OK")
            detail = res.stdout + res.stderr
            if ok:
                runs = sorted(td.glob(f"injout{fat}.*.img"))
                for im in runs:
                    errs, _tree, _info = fatcheck.check(im.read_bytes(), strict=True)
                    if errs:
                        ok, detail = False, f"{im.name} fatcheck: " + "; ".join(errs[:4])
                        break
                else:
                    detail = f"{len(runs)} dumped runs strict-clean; " + res.stdout.strip()
            check(ok, f"failure injection FAT{fat}", detail)
            if ok:
                print(f"FAT{fat}: {detail}")

        # ---- power loss at every Nth sector write: structural invariants + untouched files intact ----
        base_files = {"KEEP1.TXT": b"keep me" * 100, "dir/keep two.bin": bytes(range(256)) * 12, "Another Long Name.dat": b"z" * 5000}
        # 1.44 MB geometry, 1 sector per cluster: chains span several FAT sectors (341 FAT12 entries each), so a chain link and the
        # cluster it points to can sit in different ones. The filler puts the first free cluster just below a FAT-sector boundary.
        floppy = [(f"floppy{k}", dict(base_files, **{"FILLER.BIN": bytes(range(251)) * (k * 2)})) for k in (320, 330, 650, 660)]
        for fat, points, tag in [(12, 120, ""), (16, 40, ""), (32, 25, "")] + [(12, 200, t) for t, _ in floppy]:
            base = td / f"c{fat}{tag}.img"
            if tag:
                base_files_used = dict(floppy)[tag]
                base.write_bytes(mkfat.make(base_files_used, fat=12, sectors=2880, spc=1, seed=3))
            else:
                base.write_bytes(mkfat.make(base_files, fat=fat, seed=3))
                base_files_used = base_files
            cnt = runw("crash", base, 11 + fat, 60, -1, td / "c.out")
            total = int(cnt.stdout.split("WRITES")[1].split()[0]) if "WRITES" in cnt.stdout else 0
            check(total > 20, f"crash FAT{fat}: count writes", cnt.stdout + cnt.stderr)
            bad = 0
            pts = sorted(set([0, 1, 2, 3, total - 1, total] + [total * i // points for i in range(points)]))
            for n in pts:
                res = runw("crash", base, 11 + fat, 60, n, td / "c.out")
                if res.returncode > 1:
                    bad += 1; print(f"crash FAT{fat}{tag} N={n}: harness error {res.stdout}{res.stderr}")
                    continue
                errs, tree, info = fatcheck.check((td / "c.out").read_bytes(), strict=False)
                lost = [p for p, d in base_files_used.items() if tree.get(p) != d]
                if errs or lost:
                    bad += 1
                    print(f"crash FAT{fat}{tag} after {n}/{total} writes: {errs[:3]} damaged: {lost}")
            check(bad == 0, f"power loss FAT{fat}{tag}: {len(pts)} cut points of {total} writes", f"{bad} bad")
            if bad == 0:
                print(f"power loss FAT{fat}{tag}: {len(pts)} cut points over {total} writes: no cross-links, chains valid, pre-existing files intact")
        for i, img in enumerate(images):
            res = run("fuzz", img, 1000 + i, iters)
            check(res.returncode == 0 and "OK fuzz" in res.stdout, f"fuzz {img.name}", res.stdout + res.stderr)
            if res.returncode == 0:
                print(img.name, res.stdout.strip())
    print(f"test_fat: {passed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
