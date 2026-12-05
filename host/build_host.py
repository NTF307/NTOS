#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Build the hosted (Windows) targets: demo_desktop.exe and ntos_host_test.exe, optionally
run tests, and render the desktop screenshots.

    python host/build_host.py            build everything
    python host/build_host.py --test     build + run tests
    python host/build_host.py --shots    build + write build/host/desktop_{light,dark}.png
    python host/build_host.py --size     freestanding -Os object sizes per gui module
"""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from toolchain import tool  # noqa: E402

OUT = ROOT / "build" / "host"
OS_ONLY = ("fs_ntos.c", "ntos_app.c")                 # need the NTOS user runtime
HOST_APPS = ("editor", "imgview", "files", "settings", "video", "taskmgr", "calc", "mines", "term", "paint")   # apps/guibox/<name>.c; guibox/main.c is the OS entry point
GUI = (sorted((ROOT / "gui").glob("*.c")) + sorted((ROOT / "gui" / "image").glob("*.c")) + sorted((ROOT / "gui" / "video").glob("*.c")) + [ROOT / "kernel" / "power.c", ROOT / "kernel" / "keymap.c", ROOT / "kernel" / "usb" / "hid.c", ROOT / "lib" / "netconf.c", ROOT / "lib" / "prefs.c", ROOT / "lib" / "sntp.c", ROOT / "lib" / "devnames.c", ROOT / "lib" / "pwhash.c", ROOT / "lib" / "lzma.c"] +
       sorted((ROOT / "gui" / "wm").glob("*.c")) + sorted((ROOT / "gui" / "shell").glob("*.c")) +
       [f for f in sorted((ROOT / "gui" / "app").glob("*.c")) if f.name not in OS_ONLY] +
       [ROOT / "apps" / "guibox" / (d + ".c") for d in HOST_APPS] +
       [ROOT / "addons" / "games" / "snake.c", ROOT / "addons" / "games" / "solitaire.c", ROOT / "addons" / "games" / "blocks.c"] +
       [ROOT / "apps" / "netbox" / "claude_gui.c", ROOT / "http" / "http.c", ROOT / "host" / "tls_stub.c"] +
       sorted((ROOT / "apps" / "claude" / "src").glob("*.c")))
INC = [f"-I{ROOT / 'http'}", f"-I{ROOT / 'tls'}", f"-I{ROOT / 'third_party' / 'bearssl' / 'inc'}"]
WARN = ["-D_CRT_SECURE_NO_WARNINGS", "-Wall", "-Wextra", "-Wno-unused-parameter"]


def run(cmd, **kw):
    r = subprocess.run([str(c) for c in cmd], **kw)
    if r.returncode:
        sys.exit(f"command failed ({r.returncode}): {' '.join(map(str, cmd[:3]))} ...")
    return r


def build():
    OUT.mkdir(parents=True, exist_ok=True)
    clang = tool("clang")
    common = ["-O2", "-std=c11", "-g", "-DNTOS_POWER_HOSTED", f"-I{ROOT / 'include'}", *INC, *WARN]
    run([clang, *common, *GUI, ROOT / "host" / "win_shim.c", ROOT / "host" / "demo_desktop.c",
         "-o", OUT / "demo_desktop.exe", "-luser32", "-lgdi32"])
    run([clang, *common, *GUI, ROOT / "host" / "win_shim.c", ROOT / "host" / "demo_splash.c",
         "-o", OUT / "demo_splash.exe", "-luser32", "-lgdi32"])
    run([clang, *common, *GUI, ROOT / "host" / "win_shim.c", ROOT / "host" / "wm_host.c", ROOT / "host" / "hostfs.c", ROOT / "host" / "demo_wm.c",
         "-o", OUT / "demo_wm.exe", "-luser32", "-lgdi32"])
    san = ["-fsanitize=undefined", "-fno-sanitize-recover=undefined"]
    try:
        run([clang, *common, *san, *GUI, ROOT / "host" / "win_shim.c", ROOT / "host" / "wm_host.c", ROOT / "host" / "hostfs.c", ROOT / "host" / "test_wm.c", ROOT / "host" / "test_apps.c", ROOT / "host" / "test_hid.c", ROOT / "host" / "test_main.c",
             "-o", OUT / "ntos_host_test.exe", "-luser32", "-lgdi32"], stderr=subprocess.DEVNULL)
    except SystemExit:
        run([clang, *common, *GUI, ROOT / "host" / "win_shim.c", ROOT / "host" / "wm_host.c", ROOT / "host" / "hostfs.c", ROOT / "host" / "test_wm.c", ROOT / "host" / "test_apps.c", ROOT / "host" / "test_hid.c", ROOT / "host" / "test_main.c",
             "-o", OUT / "ntos_host_test.exe", "-luser32", "-lgdi32"])
    print("host build OK ->", OUT)


def shots():
    for t in ("light", "dark"):
        for sz in ("1024x768", "1920x1080"):
            run([OUT / "demo_splash.exe", "--theme", t, "--size", sz, "--progress", "300", "--out",
                 OUT / f"splash_{t}_{sz}.png"])
    run([OUT / "demo_splash.exe", "--theme", "light", "--size", "1024x768", "--out", OUT / "splash_light.png"])
    run([OUT / "demo_splash.exe", "--theme", "dark", "--size", "1024x768", "--out", OUT / "splash_dark.png"])
    for t in ("light", "dark"):
        run([OUT / "demo_desktop.exe", "--headless", "--theme", t, "--out", OUT / f"desktop_{t}.png",
             "--data", ROOT / "host" / "testdata"])
    for t in ("light", "dark"):
        run([OUT / "demo_wm.exe", "--headless", "--theme", t, "--out", OUT / f"wm_{t}.png"])
        for app in ("editor", "imgview", "files", "settings"):
            run([OUT / "demo_wm.exe", "--headless", "--theme", t, "--app", app, "--out", OUT / f"app_{app}_{t}.png",
                 "--data", ROOT / "host" / "testdata"])
    try:
        from PIL import Image
        for t in ("light", "dark"):
            p = OUT / f"desktop_{t}.png"
            Image.open(p).save(p, optimize=True)
    except ImportError:
        pass


def sizes():
    clang = tool("clang")
    size = tool("llvm-size")
    obj = OUT / "obj"
    obj.mkdir(parents=True, exist_ok=True)
    flags = ["--target=x86_64-unknown-elf", "-ffreestanding", "-fno-stack-protector", "-Os",
             "-mno-red-zone", "-fno-pic", "-std=c11", "-ffunction-sections", "-fdata-sections",
             "-Wall", "-Wextra", f"-I{ROOT / 'host' / 'stub'}", f"-I{ROOT / 'include'}", "-c"]
    rows, tot = [], [0, 0, 0]
    for src in GUI:
        o = obj / (src.stem + ".o")
        run([clang, *flags, src, "-o", o])
        out = subprocess.run([size, "--format=berkeley", str(o)], capture_output=True, text=True).stdout.split("\n")[1].split()
        text, data, bss = int(out[0]), int(out[1]), int(out[2])
        rows.append((str(src.relative_to(ROOT)), text, data, bss))
        tot = [tot[0] + text, tot[1] + data, tot[2] + bss]
    print(f"{'module':28} {'text+rodata':>12} {'data':>8} {'bss':>6}")
    for r in rows:
        print(f"{r[0]:28} {r[1]:12} {r[2]:8} {r[3]:6}")
    print(f"{'TOTAL':28} {tot[0]:12} {tot[1]:8} {tot[2]:6}")
    wmsh = sum(r[1] + r[2] for r in rows if "/wm/" in r[0].replace("\\", "/") or "/shell/" in r[0].replace("\\", "/"))
    brand = sum(r[1] + r[2] for r in rows if Path(r[0]).stem in ("logo", "wordmark_data", "splash"))
    print(f"gui/wm + gui/shell code+rodata+data: {wmsh} bytes")
    print(f"logo + wordmark + splash code+data: {brand} bytes (budget 15360)")
    img = sum(r[1] for r in rows if "image" in r[0])
    print(f"image decoders (bmp+png+jpeg+inflate+dispatch) object code+rodata: {img} bytes")


if __name__ == "__main__":
    args = set(sys.argv[1:])
    if "--size" in args:
        OUT.mkdir(parents=True, exist_ok=True)
        sizes()
        sys.exit(0)
    build()
    if "--shots" in args:
        shots()
    if "--test" in args:
        run([sys.executable, ROOT / "host" / "run_tests.py"])
