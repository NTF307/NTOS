#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Build and test the portable network code (net/, tls/, http/) on Windows.

    python host/build_net.py --test [--only NAME] [--bulk-mb N] [--fuzz N]   net stack tests (sim wire)
    python host/build_net.py --http-test                                     http + SSE tests (mock server)
    python host/build_net.py --realworld [--negative] [--ip host=A.B.C.D]    live TLS 1.2 + HTTP checks
    python host/build_net.py --all                                           everything offline: net, http, anchors check
    python host/build_net.py --size                                          freestanding -Os sizes (net, tls+BearSSL, http)
    python host/build_net.py --build                                         just build

Tests are built with AddressSanitizer + UBSan when the toolchain has them.
"""
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from toolchain import tool  # noqa: E402

OUT = ROOT / "build" / "net"
NET_SRC = sorted((ROOT / "net").glob("*.c"))
BR = ROOT / "third_party" / "bearssl"
BR_SRC = sorted((BR / "src").rglob("*.c"))
TLS_SRC = [ROOT / "tls" / "tls.c", ROOT / "tls" / "trust_anchors.c"]
HTTP_SRC = [ROOT / "http" / "http.c"]
INC = [f"-I{ROOT / 'include'}", f"-I{ROOT / 'net'}", f"-I{ROOT / 'tls'}", f"-I{ROOT / 'http'}", f"-I{BR / 'inc'}", f"-I{BR / 'src'}"]
WARN = ["-D_CRT_SECURE_NO_WARNINGS", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-unused-function"]
# -fno-sanitize=function: BearSSL calls vtable entries through compatible-but-not-identical pointer types (by design)
SAN_SETS = (["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-fno-sanitize=function"],
            ["-fsanitize=undefined", "-fno-sanitize-recover=undefined", "-fno-sanitize=function"], [])


def run(cmd, check=True, **kw):
    r = subprocess.run([str(c) for c in cmd], **kw)
    if check and r.returncode:
        sys.exit(f"command failed ({r.returncode}): {' '.join(map(str, cmd[:4]))} ...")
    return r.returncode


def asan_env():
    """Environment that lets an ASan-built exe find clang_rt.asan_dynamic-x86_64.dll."""
    res = subprocess.run([tool("clang"), "-print-resource-dir"], capture_output=True, text=True).stdout.strip()
    env = dict(os.environ)
    env["PATH"] = str(Path(res) / "lib" / "windows") + os.pathsep + env["PATH"]
    env.setdefault("ASAN_OPTIONS", "detect_leaks=0")
    return env


def pick_sanitizers():
    probe = OUT / "probe.c"
    OUT.mkdir(parents=True, exist_ok=True)
    probe.write_text("int main(void){return 0;}\n")
    for san in SAN_SETS:
        if run([tool("clang"), *san, probe, "-o", OUT / "probe.exe"], check=False, stderr=subprocess.DEVNULL) == 0:
            return san
    return []


def compile_all(srcs, flags, outdir):
    """Compile each source to an object (skipping up-to-date ones); returns the object list."""
    outdir.mkdir(parents=True, exist_ok=True)
    objs = []
    for s in srcs:
        o = outdir / (str(s.relative_to(ROOT)).replace(os.sep, "_").replace("/", "_") + ".o")
        if not o.exists() or o.stat().st_mtime < s.stat().st_mtime:
            run([tool("clang"), *flags, "-c", s, "-o", o])
        objs.append(o)
    return objs


def hosted_flags(san):
    return ["-O1", "-g", "-std=gnu11", *INC, *WARN, *san]


def build_net_test(san):
    exe = OUT / "net_test.exe"
    run([tool("clang"), *hosted_flags(san), *NET_SRC, ROOT / "net" / "test" / "test_net.c", "-o", exe])
    return exe


def bearssl_objs(san):
    # BearSSL is third-party code: build without our -Wextra noise
    flags = ["-O2", "-g", "-std=gnu11", "-DBR_MSC=0", *INC, "-w", *san, *(["-fno-sanitize=alignment"] if san else [])]   # BearSSL does unaligned loads on x86 on purpose; clang for Windows defines _MSC_VER; BearSSL then picks the MSVC intrinsics path
    return compile_all(BR_SRC, flags, OUT / "bearssl")


def build_http_test(san):
    exe = OUT / "http_test.exe"
    objs = bearssl_objs(san)
    run([tool("clang"), *hosted_flags(san), *HTTP_SRC, *TLS_SRC, ROOT / "http" / "test" / "test_http.c", *objs, "-o", exe, "-ladvapi32"])
    return exe


def build_realworld(san):
    exe = OUT / "realworld.exe"
    objs = bearssl_objs(san)
    run([tool("clang"), *hosted_flags(san), *HTTP_SRC, *TLS_SRC, ROOT / "http" / "hosted" / "winsock_platform.c",
         ROOT / "tls" / "test" / "realworld.c", *objs, "-o", exe, "-lws2_32", "-lbcrypt", "-ladvapi32"])
    return exe


def sizes():
    OUT.mkdir(parents=True, exist_ok=True)
    clang, size, ld = tool("clang"), tool("llvm-size"), tool("ld.lld")
    flags = ["--target=x86_64-unknown-elf", "-ffreestanding", "-fno-stack-protector", "-Os", "-mno-red-zone",
             "-fno-pic", "-std=c11", "-ffunction-sections", "-fdata-sections", "-Wall", "-Wextra",
             f"-I{ROOT / 'host' / 'stub'}", *INC]

    def objsize(o):
        t, d, b = map(int, subprocess.run([size, "--format=berkeley", str(o)], capture_output=True, text=True).stdout.split("\n")[1].split()[:3])
        return t + d, b

    def build(srcs, sub, extra=()):
        d = OUT / sub
        d.mkdir(parents=True, exist_ok=True)
        objs = []
        for s in srcs:
            o = d / (s.parent.name + "_" + s.stem + ".o")
            run([clang, *flags, *extra, "-c", s, "-o", o])
            objs.append(o)
        return objs

    print(f"{'component':34} {'text+rodata+data':>17} {'bss':>8}")
    nobjs = build(NET_SRC, "fs_net")
    for o in nobjs:
        t, b = objsize(o)
        print(f"  net/{o.stem.split('_', 1)[1] + '.c':28} {t:17} {b:8}")
    net_total = sum(objsize(o)[0] for o in nobjs)
    print(f"{'net/ TOTAL':34} {net_total:17}")

    brobjs = build(BR_SRC, "fs_bearssl", ["-w"])
    tobjs = build(TLS_SRC, "fs_tls")
    hobjs = build(HTTP_SRC, "fs_http")
    for o in tobjs + hobjs:
        t, b = objsize(o)
        print(f"  {o.stem.split('_', 1)[0] + '/' + o.stem.split('_', 1)[1] + '.c':30} {t:17} {b:8}")
    # link what a TLS client really pulls in (gc-sections), with a stub main
    stub = OUT / "size_main.c"
    stub.write_text('#include "tls.h"\nint main(void){ static struct tls_conn c; static struct tls_platform p; char b[8];\n'
                    ' if (tls_connect(&c,&p,"x")==0){ tls_write(&c,b,8); tls_read(&c,b,8); tls_flush(&c); tls_close(&c);}\n'
                    ' return (int)(tls_error(&c)[0]+tls_version(&c)[0]+tls_cipher_name(&c)[0]); }\n')
    sobj = OUT / "size_main.o"
    run([clang, *flags, "-c", stub, "-o", sobj])
    lib = OUT / "libbr.a"
    if lib.exists():
        lib.unlink()
    llvm_ar = str(Path(clang).parent / "llvm-ar.exe")
    run([llvm_ar, "rcs", lib, *brobjs])
    elf = OUT / "tls_link.elf"
    run([ld, "-o", elf, sobj, *tobjs, lib, "--gc-sections", "-e", "main", "--noinhibit-exec"], stderr=subprocess.DEVNULL)
    out = subprocess.run([size, "--format=berkeley", str(elf)], capture_output=True, text=True).stdout.split("\n")[1].split()
    tls_total = int(out[0]) + int(out[1])
    anchors = objsize([o for o in tobjs if o.stem.endswith("trust_anchors")][0])[0]
    print(f"{'tls/ + BearSSL subset (linked)':34} {tls_total:17} {int(out[2]):8}   (of which trust store: {anchors}, struct tls_conn is caller-owned)")
    http_total = sum(objsize(o)[0] for o in hobjs)
    print(f"{'http/ (incl. SSE parser)':34} {http_total:17}")
    print(f"{'GRAND TOTAL':34} {net_total + tls_total + http_total:17}")


if __name__ == "__main__":
    args = sys.argv[1:]
    if "--size" in args:
        sizes()
        sys.exit(0)
    san = pick_sanitizers()
    print("sanitizers:", ",".join(s for s in san if s.startswith("-fsanitize=")) or "none")
    env = asan_env()
    rc = 0
    if "--test" in args or "--all" in args or "--build" in args:
        exe = build_net_test(san)
        if "--build" not in args:
            extra = [a for i, a in enumerate(args) if a not in ("--test", "--all", "--http-test") and not a.startswith("--realworld")]
            rc |= subprocess.run([str(exe), *extra] if "--all" not in args else [str(exe)], env=env).returncode
    if "--http-test" in args or "--all" in args or "--build" in args:
        exe = build_http_test(san)
        if "--build" not in args:
            rc |= subprocess.run([str(exe)], env=env).returncode
    if "--all" in args:
        rc |= run([sys.executable, ROOT / "tls" / "gen_anchors.py", "--check"], check=False)
    if "--realworld" in args or "--build" in args:
        exe = build_realworld(san)
        if "--realworld" in args:
            extra = [a for a in args if a != "--realworld"]
            rc |= subprocess.run([str(exe), *extra], env=env).returncode
    sys.exit(rc)
