#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""NTOS build driver (run from the repo root, native Windows, no make).

    python build.py image          build everything -> build/ntos.img (1,474,560 bytes)
    python build.py iso            build the image, then a bootable CD -> build/ntos.iso (BIOS: floppy emulation, UEFI: the same image)
    python build.py run            boot build/ntos.img in QEMU (legacy BIOS, floppy)
    python build.py run --uefi     same, UEFI via OVMF
    python build.py addons         the add-on packages + add-on floppy -> build/addons/
    python build.py clean
"""
import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT / "tools"))
import toolchain                      # noqa: E402
import mkfloppy                       # noqa: E402
import mkramdisk                      # noqa: E402
import ntlz                           # noqa: E402

BUILD = ROOT / "build"
OBJ = BUILD / "obj"
IMG = BUILD / "ntos.img"

COMMON_C = ["-std=c11", "-Wall", "-Wextra", "-Os", "-ffreestanding", "-fno-stack-protector",
            "-fno-pic", "-fno-pie", "-mno-red-zone", "-mgeneral-regs-only",
            "-ffunction-sections", "-fdata-sections", "-I", str(ROOT / "include"), "-I", str(ROOT / "lib" / "include")]
ELF_TARGET = ["--target=x86_64-unknown-elf"]
EFI_TARGET = ["--target=x86_64-unknown-windows", "-fshort-wchar", "-mno-stack-arg-probe"]


def run(cmd):
    cmd = [str(c) for c in cmd]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.stdout.strip():
        print(r.stdout.strip())
    if r.stderr.strip():
        print(r.stderr.strip(), file=sys.stderr)
    if r.returncode:
        raise SystemExit(f"build: command failed ({r.returncode}): {' '.join(cmd[:3])} ...")


def cc(src, out, target, extra=()):
    out.parent.mkdir(parents=True, exist_ok=True)
    run([toolchain.tool("clang"), *target, *COMMON_C, *extra, "-c", src, "-o", out])
    return out


def nasm_obj(src, out, extra=()):
    out.parent.mkdir(parents=True, exist_ok=True)
    run([toolchain.tool("nasm"), "-f", "elf64", *extra, src, "-o", out])
    return out


def build_kernel():
    kflags = ["-mcmodel=kernel", "-fno-omit-frame-pointer", "-Wno-address-of-packed-member"]
    kdir = ROOT / "kernel"
    objs = []
    for s in sorted(kdir.rglob("*.c")):
        objs.append(cc(s, OBJ / "kernel" / (s.relative_to(kdir).as_posix().replace("/", "_") + ".o"), ELF_TARGET, kflags))
    for s in sorted((ROOT / "net").glob("*.c")) + sorted((ROOT / "drivers" / "net").glob("*.c")):          # TCP/IP stack + NIC drivers
        objs.append(cc(s, OBJ / "kernel" / (s.parent.name + "_" + s.stem + ".o"), ELF_TARGET, kflags + ["-I", str(ROOT / "net")]))
    for s in sorted((ROOT / "drivers" / "display").glob("*.c")):                                            # live mode-set (Bochs, VMware SVGA, virtio-gpu)
        objs.append(cc(s, OBJ / "kernel" / ("display_" + s.stem + ".o"), ELF_TARGET, kflags))
    for s in sorted((ROOT / "drivers" / "audio").glob("*.c")):                                              # sound drivers (HDA, AC'97)
        objs.append(cc(s, OBJ / "kernel" / ("audio_" + s.stem + ".o"), ELF_TARGET, kflags))
    for s in sorted((ROOT / "fs" / "fat").glob("*.c")) + sorted((ROOT / "fs" / "iso9660").glob("*.c")) + sorted((ROOT / "drivers" / "storage").glob("*.c")):    # FAT + block drivers
        objs.append(cc(s, OBJ / "kernel" / (s.parent.name + "_" + s.stem + ".o"), ELF_TARGET, kflags))
    for g in ("draw", "font", "fontdata", "theme", "logo", "wordmark_data", "splash", "widgets", "wm/wm"):   # compositor + splash
        objs.append(cc(ROOT / "gui" / (g + ".c"), OBJ / "kernel" / ("gui_" + g.replace("/", "_") + ".o"), ELF_TARGET, kflags + ["-fno-builtin"]))
    objs.append(cc(ROOT / "lib" / "string.c", OBJ / "kernel" / "lib_string.o", ELF_TARGET, kflags + ["-fno-builtin"]))
    objs.append(cc(ROOT / "lib" / "kprintf.c", OBJ / "kernel" / "lib_kprintf.o", ELF_TARGET, kflags))
    arch = kdir / "arch" / "x86_64"
    tramp = BUILD / "ap_tramp.bin"
    run([toolchain.tool("nasm"), "-f", "bin", "-DTRAMP_BASE=0x8000", arch / "ap_tramp.asm", "-o", tramp])
    objs.append(nasm_obj(arch / "entry.asm", OBJ / "kernel" / "entry.o"))
    objs.append(nasm_obj(arch / "ap_tramp_blob.asm", OBJ / "kernel" / "ap_tramp_blob.o", ["-I", str(BUILD) + "/"]))
    out = BUILD / "NTOS.SYS"
    run([toolchain.tool("ld.lld"), "-T", ROOT / "kernel" / "kernel.ld", "-z", "max-page-size=4096",
         "--gc-sections", "-static", "-o", out, *objs])
    return out


def build_bios():
    nasm = toolchain.tool("nasm")
    s1 = BUILD / "stage1.bin"
    run([nasm, "-f", "bin", ROOT / "boot/bios/stage1.asm", "-o", s1])
    if s1.stat().st_size != 512:
        raise SystemExit("build: stage1 is not 512 bytes")
    objs = [cc(ROOT / "boot/bios/main.c", OBJ / "bios" / "main.o", ELF_TARGET, ["-mcmodel=small"]),
            cc(ROOT / "boot/common/boot.c", OBJ / "bios" / "boot.o", ELF_TARGET, ["-mcmodel=small"]),
            cc(ROOT / "lib/string.c", OBJ / "bios" / "string.o", ELF_TARGET, ["-mcmodel=small", "-fno-builtin"]),
            cc(ROOT / "lib/lzma.c", OBJ / "bios" / "lzma.o", ELF_TARGET, ["-mcmodel=small"])]
    elf = BUILD / "stage2c.elf"
    run([toolchain.tool("ld.lld"), "-T", ROOT / "boot/bios/stage2c.ld", "--gc-sections", "-static", "-o", elf, *objs])
    cbin = BUILD / "stage2c.bin"
    run([toolchain.tool("llvm-objcopy"), "-O", "binary", elf, cbin])
    s2 = BUILD / "stage2.bin"
    run([nasm, "-f", "bin", "-I", str(BUILD) + "/", ROOT / "boot/bios/stage2.asm", "-o", s2])
    return s1, s2, cbin


def build_uefi():
    objs = [cc(ROOT / "boot/uefi/main.c", OBJ / "uefi" / "main.o", EFI_TARGET),
            cc(ROOT / "boot/common/boot.c", OBJ / "uefi" / "boot.o", EFI_TARGET),
            cc(ROOT / "lib/string.c", OBJ / "uefi" / "string.o", EFI_TARGET, ["-fno-builtin"]),
            cc(ROOT / "lib/lzma.c", OBJ / "uefi" / "lzma.o", EFI_TARGET)]
    out = BUILD / "BOOTX64.EFI"
    run([toolchain.tool("lld-link"), "/subsystem:efi_application", "/entry:efi_main", "/nodefaultlib",
         "/opt:ref", "/opt:icf", "/base:0x100000", "/dynamicbase",
         "/nologo", f"/out:{out}", *objs])
    return out


USER_CFLAGS = ["-std=c11", "-Wall", "-Wextra", "-Os", "-ffreestanding", "-fno-stack-protector", "-fno-pic", "-fno-pie",
               "-mno-red-zone", "-ffunction-sections", "-fdata-sections", "-fno-builtin", "-DNTOS_FONT_NO_BUILTIN", "-I", str(ROOT / "include"),
               "-I", str(ROOT / "lib" / "u" / "include"), "-I", str(ROOT / "lib" / "include"),
               "-I", str(ROOT / "tls"), "-I", str(ROOT / "http"), "-I", str(ROOT / "third_party" / "bearssl" / "inc")]


def user_libs():
    """the user runtime (lib/u) and shared lib/ objects every program links with"""
    clang = toolchain.tool("clang")
    udir = OBJ / "user"
    udir.mkdir(parents=True, exist_ok=True)
    libobjs = []
    for src in (ROOT / "lib" / "u" / "crt0.c", ROOT / "lib" / "u" / "sys.c", ROOT / "lib" / "u" / "libc.c", ROOT / "lib" / "netconf.c",
                ROOT / "lib" / "prefs.c", ROOT / "lib" / "sntp.c", ROOT / "lib" / "devnames.c", ROOT / "lib" / "u" / "timesync.c",
                ROOT / "lib" / "string.c", ROOT / "lib" / "kprintf.c"):
        out = udir / (src.name + ".o")
        run([clang, *ELF_TARGET, *USER_CFLAGS, "-c", src, "-o", out])
        libobjs.append(out)
    return libobjs


def build_prog(d, libobjs, outdir, objdir):
    """one program from folder d: d/*.c plus the repo-relative sources listed in d/EXTRA -> outdir/<d.name>.elf.
    Returns {name: elf}: one name per line of d/ALIASES (a multi-call binary), else just d.name."""
    clang = toolchain.tool("clang")
    srcs = sorted(d.glob("*.c"))
    extra = d / "EXTRA"                          # more sources from elsewhere in the repo (repo-relative, one per line)
    if extra.exists():                           # lines may be globs (third_party/bearssl/src/**/*.c)
        for l in extra.read_text().splitlines():
            l = l.strip()
            if l:
                srcs += sorted(ROOT.glob(l)) if any(ch in l for ch in "*?[") else [ROOT / l]
    cf = d / "CFLAGS"                            # extra compiler flags for this program (@ROOT@ = the repo root), placed before the common ones
    xflags = cf.read_text().replace("@ROOT@", ROOT.as_posix()).split() if cf.exists() else []
    objs = []
    for s in srcs:
        o = objdir / d.name / (s.parent.name + "_" + s.name + ".o")
        o.parent.mkdir(parents=True, exist_ok=True)
        if "third_party" in s.parts and o.exists() and o.stat().st_mtime > max(s.stat().st_mtime, Path(__file__).stat().st_mtime):
            objs.append(o)                       # vendored code: rebuild only when the source or build.py changed
            continue
        run([clang, *ELF_TARGET, *xflags, *USER_CFLAGS, *(["-w"] if "third_party" in s.parts else []), "-I", str(ROOT / "third_party" / "bearssl" / "src"), "-c", s, "-o", o])
        objs.append(o)
    outdir.mkdir(parents=True, exist_ok=True)
    elf = outdir / (d.name + ".elf")
    run([toolchain.tool("ld.lld"), "-T", ROOT / "lib" / "u" / "user.ld", "-z", "max-page-size=4096", "--gc-sections",
         "-static", "-s", "-o", elf, *objs, *libobjs])
    aliases = d / "ALIASES"                      # multi-call binary: one name per line, all the same file
    return {name: elf for name in aliases.read_text().split()} if aliases.exists() else {d.name: elf}


def build_apps():
    """apps/<name>/*.c -> build/apps/<name>.elf (static, linked at NTOS_USER_BASE) with lib/u. -> {name: path}"""
    libobjs = user_libs()
    apps = {}
    for d in sorted((ROOT / "apps").iterdir()) if (ROOT / "apps").is_dir() else []:
        if d.is_dir() and any(d.glob("*.c")):
            apps.update(build_prog(d, libobjs, BUILD / "apps", OBJ / "apps"))
    return apps


def build_addons():
    """addons/<name>/ (ADDON.INF manifest, program sources like apps/, optional files/ tree) -> build/addons/<NAME>.NPK,
    and build/addons/ADDONS.IMG: one 1.44 MB add-on floppy holding all of them. -> {NAME.NPK: path}"""
    import mkaddon
    libobjs = user_libs()
    out = BUILD / "addons"
    out.mkdir(parents=True, exist_ok=True)
    pkgs = {}
    for d in sorted((ROOT / "addons").iterdir()) if (ROOT / "addons").is_dir() else []:
        if not (d / "ADDON.INF").exists():
            continue
        files = {}
        if any(d.glob("*.c")):
            for name, elf in build_prog(d, libobjs, out / "bin", OBJ / "addons").items():
                files["bin/" + name] = elf.read_bytes()
        extra = d / "files"
        if extra.is_dir():
            for f in sorted(extra.rglob("*")):
                if f.is_file():
                    files[f.relative_to(extra).as_posix()] = f.read_bytes()
        npk = out / (d.name.upper()[:8] + ".NPK")
        npk.write_bytes(mkaddon.pack((d / "ADDON.INF").read_text(), files))
        print(f"  add-on {d.name}: {sum(map(len, files.values()))} bytes in {len(files)} files, {npk.stat().st_size} packed")
        pkgs[npk.name] = npk
    img = mkaddon.disk("ADDONS", {k: v.read_bytes() for k, v in pkgs.items()})
    (out / "ADDONS.IMG").write_bytes(img)
    free = mkfloppy.read_fat12(img).pop("\0free_bytes")
    print(f"add-on disk: {out / 'ADDONS.IMG'} {len(img)} bytes, free space on it: {free} bytes")
    return pkgs


def build_ramdisk(apps=None):
    root = BUILD / "ramdisk_root"
    (root / "etc").mkdir(parents=True, exist_ok=True)
    (root / "etc" / "motd.txt").write_text("Welcome to NTOS.\n")
    ver = re.search(r'#define NTOS_VERSION "([^"]+)"', (ROOT / "include" / "ntos" / "version.h").read_text()).group(1)
    (root / "etc" / "version").write_text(f"ntos {ver}\n")            # include/ntos/version.h is the one source
    (root / "fonts").mkdir(exist_ok=True)                 # shared UI font atlas: /sys/fonts/ui.fnt
    run([sys.executable, str(ROOT / "tools" / "mkfont.py"), "--blob", str(root / "fonts" / "ui.fnt")])
    demo = ROOT / "assets" / "video" / "demo.avi"          # demo clip for the video player: /sys/videos/demo.avi (tools/mkavi.py)
    if demo.exists():
        (root / "videos").mkdir(exist_ok=True)
        shutil.copy(demo, root / "videos" / "demo.avi")
    else:
        print("note: assets/video/demo.avi not found, the RAM disk has no demo clip")
    out = BUILD / "RAMDISK.IMG"
    args = ["-o", str(out), "--root", str(root)]
    for name, elf in (apps or {}).items():
        args += ["--add", f"bin/{name}={elf}"]
    mkramdisk.main(args)
    return out


def cmd_image(_a=None):
    BUILD.mkdir(exist_ok=True)
    kernel = build_kernel()
    s1, s2, cbin = build_bios()
    efi = build_uefi()
    apps = build_apps()
    rd = build_ramdisk(apps)
    # Boot files go on the floppy LZMA-compressed (NTLZ, lib/lzma.h); both loaders unpack them, so the
    # kernel sees exactly the files it always did. The uncompressed copies stay in build/ for tools.
    kpk, rpk = BUILD / "NTOS.SYS.ntlz", BUILD / "RAMDISK.IMG.ntlz"
    kpk.write_bytes(ntlz.pack(kernel.read_bytes()))
    rpk.write_bytes(ntlz.pack(rd.read_bytes()))
    b = mkfloppy.Builder()
    b.add_file("NTOS.SYS", kpk.read_bytes())
    b.add_file("RAMDISK.IMG", rpk.read_bytes())
    b.add_file("EFI/BOOT/BOOTX64.EFI", efi.read_bytes())
    img = b.build(s1.read_bytes(), s2.read_bytes())
    files = mkfloppy.read_fat12(img)
    free = files.pop("\0free_bytes")
    for name, src in (("NTOS.SYS", kpk), ("RAMDISK.IMG", rpk), ("EFI/BOOT/BOOTX64.EFI", efi)):
        assert files[name] == src.read_bytes(), f"read-back mismatch {name}"
    assert len(img) == 1474560
    IMG.write_bytes(img)
    print("\nbinary sizes (bytes):")
    for label, n in [(f"app bin/{k}", v.stat().st_size) for k, v in apps.items()] + [("stage1 (boot sector)", s1.stat().st_size), ("stage2 (asm + C blob)", s2.stat().st_size),
                     ("  of which C blob", cbin.stat().st_size), ("NTOS.SYS", kernel.stat().st_size),
                     ("  on floppy (NTLZ)", kpk.stat().st_size), ("BOOTX64.EFI", efi.stat().st_size),
                     ("RAMDISK.IMG", rd.stat().st_size), ("  on floppy (NTLZ)", rpk.stat().st_size)]:
        print(f"  {label:24}{n:>9}")
    print(f"image: {IMG} {len(img)} bytes, free space on image: {free} bytes")
    return 0


def cmd_iso(_a=None):
    """build/ntos.iso: ISO 9660 with an El Torito catalog. Entry 1 (BIOS) boots ntos.img as an emulated 1.44 MB floppy, entry 2 (UEFI, no
    emulation) is the same image, whose FAT12 volume holds EFI/BOOT/BOOTX64.EFI. The image is stored once; both entries point at it."""
    rc = cmd_image()
    if rc:
        return rc
    import mkiso
    img = IMG.read_bytes()
    readme = (b"NTOS boot CD\r\n\r\nBoots on BIOS (as a 1.44 MB floppy) and on UEFI. NTOS runs from RAM; this disc is read-only,\r\n"
              b"so settings are not saved (use the floppy or a USB stick for that).\r\n")
    mbr = BUILD / "isombr.bin"
    run([toolchain.tool("nasm"), "-f", "bin", ROOT / "tools/isombr.asm", "-o", mbr])
    iso = mkiso.make({"boot/ntos.img": img, "readme.txt": readme}, label="NTOS", joliet=True, rock=False, hybrid={"file": "boot/ntos.img", "mbr": mbr.read_bytes()},
                     boot=[{"file": "boot/ntos.img", "platform": 0, "media": 2, "sectors": 1},
                           {"file": "boot/ntos.img", "platform": 0xEF, "media": 0, "sectors": 2880}])
    out = BUILD / "ntos.iso"
    out.write_bytes(iso)
    print(f"iso: {out} {len(iso)} bytes")
    return 0


def qemu_args(uefi, display=("-display", "gtk")):
    q = [toolchain.tool("qemu-system-x86_64"), "-m", "256", *display, "-serial", "stdio"]
    if uefi:
        vars_copy = BUILD / "ovmf_vars.fd"
        shutil.copyfile(Path(toolchain.firmware("ovmf-code")).with_name("edk2-i386-vars.fd"), vars_copy)
        q += ["-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={toolchain.firmware('ovmf-code')}",
              "-drive", f"if=pflash,format=raw,unit=1,file={vars_copy}",
              "-drive", f"file={IMG},if=none,id=ntos,format=raw", "-device", "usb-ehci", "-device", "usb-storage,drive=ntos"]
    else:
        q += ["-drive", f"if=floppy,format=raw,file={IMG}", "-boot", "a"]
    return q


def cmd_run(a):
    if not IMG.exists():
        cmd_image()
    return subprocess.call([str(x) for x in qemu_args(a.uefi)])


def cmd_clean(_a=None):
    shutil.rmtree(BUILD, ignore_errors=True)
    print("build: cleaned")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("image").set_defaults(fn=cmd_image)
    sub.add_parser("iso", help="the image as a bootable CD (build/ntos.iso)").set_defaults(fn=cmd_iso)
    r = sub.add_parser("run")
    r.add_argument("--uefi", action="store_true")
    r.set_defaults(fn=cmd_run)
    sub.add_parser("clean").set_defaults(fn=cmd_clean)
    sub.add_parser("addons", help="build the add-on packages and the add-on floppy").set_defaults(fn=lambda _a: (build_addons(), 0)[1])
    a = ap.parse_args()
    return a.fn(a)


if __name__ == "__main__":
    sys.exit(main())
