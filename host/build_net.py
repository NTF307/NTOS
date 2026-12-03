#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Build and test the portable network code (net/, tls/, http/) on Windows.

    python host/build_net.py --test [--bulk-mb N] [--fuzz N] [--only NAME]   net stack tests
    python host/build_net.py --size                                          freestanding -Os sizes
    python host/build_net.py --build                                         just build
"""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from toolchain import tool  # noqa: E402

OUT = ROOT / "build" / "net"
NET_SRC = sorted((ROOT / "net").glob("*.c"))
WARN = ["-D_CRT_SECURE_NO_WARNINGS", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-unused-function"]


def run(cmd, check=True, **kw):
    r = subprocess.run([str(c) for c in cmd], **kw)
    if check and r.returncode:
        sys.exit(f"command failed ({r.returncode}): {' '.join(map(str, cmd[:4]))} ...")
    return r.returncode


def asan_env():
    """Environment that lets an ASan-built exe find clang_rt.asan_dynamic-x86_64.dll."""
    import os
    res = subprocess.run([tool("clang"), "-print-resource-dir"], capture_output=True, text=True).stdout.strip()
    env = dict(os.environ)
    env["PATH"] = str(Path(res) / "lib" / "windows") + os.pathsep + env["PATH"]
    env.setdefault("ASAN_OPTIONS", "detect_leaks=0")
    return env


def build_tests():
    OUT.mkdir(parents=True, exist_ok=True)
    clang = tool("clang")
    exe = OUT / "net_test.exe"
    base = ["-O1", "-g", "-std=gnu11", f"-I{ROOT / 'include'}", f"-I{ROOT / 'net'}", *WARN]
    srcs = [*NET_SRC, ROOT / "net" / "test" / "test_net.c"]
    for san in (["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"], ["-fsanitize=undefined", "-fno-sanitize-recover=undefined"], []):
        if run([clang, *base, *san, *srcs, "-o", exe], check=False, stderr=subprocess.DEVNULL) == 0:
            print("net test build OK ->", exe, "(sanitizers:", ",".join(s for s in san if s.startswith("-fsanitize=")) or "none", ")")
            return exe
    run([clang, *base, *srcs, "-o", exe])
    return exe


def sizes():
    OUT.mkdir(parents=True, exist_ok=True)
    clang, size = tool("clang"), tool("llvm-size")
    flags = ["--target=x86_64-unknown-elf", "-ffreestanding", "-fno-stack-protector", "-Os", "-mno-red-zone",
             "-fno-pic", "-std=c11", "-ffunction-sections", "-fdata-sections", "-Wall", "-Wextra",
             f"-I{ROOT / 'host' / 'stub'}", f"-I{ROOT / 'include'}", f"-I{ROOT / 'net'}", "-c"]
    tot = 0
    print(f"{'module':16} {'text+rodata':>12} {'data':>6} {'bss':>6}")
    for src in NET_SRC:
        o = OUT / (src.stem + ".o")
        run([clang, *flags, src, "-o", o])
        t, d, b = map(int, subprocess.run([size, "--format=berkeley", str(o)], capture_output=True, text=True).stdout.split("\n")[1].split()[:3])
        print(f"{'net/' + src.name:16} {t:12} {d:6} {b:6}")
        tot += t + d
    print(f"{'net/ TOTAL':16} {tot:12}")


if __name__ == "__main__":
    args = sys.argv[1:]
    if "--size" in args:
        sizes()
        sys.exit(0)
    exe = build_tests()
    if "--test" in args:
        extra = [a for a in args if a != "--test"]
        sys.exit(subprocess.run([str(exe), *extra], env=asan_env()).returncode)
