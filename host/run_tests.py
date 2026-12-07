#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Run the hosted test-suite: C unit tests, decoder conformance vs. independently generated
references (and Pillow for JPEG), and mutation fuzzing. Prints pass/fail counts."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import imggen  # noqa: E402

EXE = ROOT / "build" / "host" / "ntos_host_test.exe"
JPEG_TOL = {"jpeg-444": (4, 0.8), "jpeg-sub": (96, 5.0)}   # (max abs diff, mean abs diff)


def run(*args):
    return subprocess.run([str(EXE), *map(str, args)], capture_output=True, text=True)


def main():
    passed = failed = 0
    fails = []

    r = run("unit")
    print(r.stdout.strip())
    if r.returncode:
        failed += 1; fails.append("unit tests")
    else:
        passed += 1

    r = run("hid")
    print(r.stdout.strip() or r.stderr.strip())
    if r.returncode:
        failed += 1; fails.append("hid tests")
    else:
        passed += 1

    r = run("wm")
    print(r.stdout.strip() or r.stderr.strip())
    if r.returncode:
        failed += 1; fails.append("wm tests")
    else:
        passed += 1

    sys.path.insert(0, str(ROOT / "tools"))
    from toolchain import tool
    for tname, what in (("test_e1000", "Intel PCH NIC id table (drivers/net/e1000_ids.h)"), ("test_rtl", "Realtek NIC id table (drivers/net/rtl_ids.h)"), ("test_igc", "Intel 2.5 GbE NIC id table (drivers/net/igc_ids.h)"), ("test_nicguard", "NIC probe guards (drivers/net/nic_guard.h)")):
        exe = ROOT / "build" / "host" / (tname + ".exe")
        c = subprocess.run([str(tool("clang")), "-O1", "-std=c11", "-Wall", "-Wextra", "-I", str(ROOT / "include"), str(HERE / (tname + ".c")), "-o", str(exe)], capture_output=True, text=True)
        r = subprocess.run([str(exe)], capture_output=True, text=True) if c.returncode == 0 else c
        print((r.stdout or r.stderr).strip())
        if r.returncode:
            failed += 1; fails.append(what)
        else:
            passed += 1

    # USB Ethernet framing (parsers fuzzed under ASan/UBSan): test source, extra sources, description
    for tname, srcs, what in (("test_ure", ["drivers/net/ure_frame.c"], "RTL8152/8153 USB framing + id table (drivers/net/ure_frame.c)"),
                                 ("test_axen", ["drivers/net/axen_frame.c"], "AX88179 USB framing + id table (drivers/net/axen_frame.c)")):
        exe = ROOT / "build" / "host" / (tname + ".exe")
        c = subprocess.run([str(tool("clang")), "-O1", "-g", "-std=c11", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-Wall", "-Wextra",
                            "-I", str(ROOT / "include"), str(HERE / (tname + ".c"))] + [str(ROOT / s) for s in srcs] + ["-o", str(exe)], capture_output=True, text=True)
        res_dir = subprocess.run([str(tool("clang")), "-print-resource-dir"], capture_output=True, text=True).stdout.strip()
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0", PATH=str(Path(res_dir) / "lib" / "windows") + os.pathsep + os.environ["PATH"])
        r = subprocess.run([str(exe)], capture_output=True, text=True, env=env) if c.returncode == 0 else c
        print((r.stdout or r.stderr).strip())
        if r.returncode:
            failed += 1; fails.append(what)
        else:
            passed += 1

    import mkfixtures
    with tempfile.TemporaryDirectory() as td:
        extra = mkfixtures.make(Path(td) / "extra")
        subprocess.run([sys.executable, str(ROOT / "tools" / "mkfont.py"), "--blob", str(Path(td) / "ui.fnt")], check=True, capture_output=True)
        r = run("apps", HERE / "testdata", extra, Path(td) / "ui.fnt")
        print(r.stdout.strip() or r.stderr.strip())
        if r.returncode:
            failed += 1; fails.append("app tests")
        else:
            passed += 1

    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        conf = fz = 0
        for name, data, exp, kind in imggen.all_cases():
            ext = "png" if name.startswith("png") else "bmp" if name.startswith("bmp") else "jpg"
            f = td / f"{name}.{ext}"; f.write_bytes(data)
            out = td / f"{name}.raw"
            r = run("decode", f, out)
            line = r.stdout.strip()
            ok = False
            if r.returncode == 0 and kind == "unsupported":
                ok = line.startswith("ERR")
            elif r.returncode == 0 and line.startswith("OK"):
                got = out.read_bytes()
                if kind == "exact":
                    ok = got == exp
                    if not ok and len(got) == len(exp):
                        i = next(i for i in range(len(got)) if got[i] != exp[i])
                        line = f"first diff at byte {i}: got {got[i]} want {exp[i]}"
                elif len(got) == len(exp):
                    mx, mean = JPEG_TOL[kind]
                    diffs = [abs(a - b) for a, b in zip(got, exp)]
                    # ignore alpha bytes (always 255 in both)
                    d = max(diffs); m = sum(diffs) / len(diffs)
                    ok = d <= mx and m <= mean
                    line = f"max {d} mean {m:.2f} (limit {mx}/{mean})"
            conf += 1
            if ok:
                passed += 1
            else:
                failed += 1; fails.append(name); print(f"FAIL {name}: {line}")
            # fuzz a representative subset (all formats/variants would be slow)
            if kind != "unsupported" and (conf % 7 == 0 or name.startswith("jpeg") or "pillow" in name):
                r = run("fuzz", f)
                fz += 1
                if r.returncode == 0:
                    passed += 1
                else:
                    failed += 1; fails.append("fuzz " + name); print(r.stdout.strip() or r.stderr.strip() or f"crash rc={r.returncode}")
        print(f"decoder conformance cases: {conf}; fuzzed inputs: {fz}")
    print(f"TOTAL: {passed} passed, {failed} failed")
    if fails:
        print("failures:", ", ".join(fails[:20]))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
