#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Boot build/ntos.img headless in QEMU in three configurations and check the
kernel's serial line:  NTOS: kernel ok source=<bios|uefi> fb=WxH mmap=N ramdisk=BYTES

  bios-floppy  legacy BIOS (SeaBIOS), image as a 1.44 MB floppy (DL=0, CHS reads)
  bios-hdd     legacy BIOS, same image as an IDE hard disk (DL=0x80, INT 13h extensions)
  uefi         OVMF, image attached as USB mass storage (see note below)

UEFI note: OVMF has no floppy driver, so `if=floppy` is invisible to it. An
unpartitioned (superfloppy) FAT12 image attached as a USB mass-storage device
(`-device usb-ehci -device usb-storage`) or as IDE is exposed as a raw block device;
EDK2's partition driver finds no partition table, leaves it as one whole-disk volume,
the FAT driver mounts it and the boot manager runs /EFI/BOOT/BOOTX64.EFI. The USB
variant is what a real stick looks like, so that is the one tested (and `build.py run --uefi`
uses). OVMF needs a writable copy of the NVRAM vars file, made fresh for each run.

    python tools/qemutest.py [-v] [--only NAME] [--timeout SECONDS]
Exit status is non-zero if any configuration fails.
"""
import argparse
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import toolchain  # noqa: E402

IMG = toolchain.BUILD / "ntos.img"
LINE = re.compile(r"NTOS: kernel ok source=(\w+) fb=(\d+)x(\d+) mmap=(\d+) ramdisk=(\d+)")


def configs(tmp):
    base = ["-m", "256", "-display", "none", "-no-reboot", "-monitor", "none"]
    ovmf = toolchain.firmware("ovmf-code")
    vars_copy = Path(tmp) / "vars.fd"
    shutil.copyfile(Path(ovmf).with_name("edk2-i386-vars.fd"), vars_copy)
    return {
        "bios-floppy": ("bios", 30, base + ["-drive", f"if=floppy,format=raw,file={IMG},snapshot=on", "-boot", "a"]),
        "bios-hdd": ("bios", 30, base + ["-drive", f"if=ide,format=raw,file={IMG},snapshot=on", "-boot", "c"]),
        "uefi": ("uefi", 90, base + [
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={ovmf}",
            "-drive", f"if=pflash,format=raw,unit=1,file={vars_copy}",
            "-drive", f"if=none,id=stick,format=raw,file={IMG},snapshot=on",
            "-device", "usb-ehci,id=ehci", "-device", "usb-storage,bus=ehci.0,drive=stick"]),
    }


def run_one(name, source, timeout, args, tmp, verbose):
    log = Path(tmp) / f"{name}.log"
    log.write_text("")
    cmd = [toolchain.tool("qemu-system-x86_64"), *args, "-serial", f"file:{log}"]
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    deadline = time.time() + timeout
    result, text = None, ""
    try:
        while time.time() < deadline:
            text = log.read_text(errors="replace")
            m = LINE.search(text)
            if m:
                result = m
                break
            if p.poll() is not None:
                text = log.read_text(errors="replace")
                result = LINE.search(text)
                break
            time.sleep(0.25)
    finally:
        if p.poll() is None:
            p.kill()
        p.wait()
    err = p.stderr.read() if p.stderr else ""
    if verbose or result is None:
        print(f"--- {name} serial ---\n{text.strip() or '(empty)'}\n--- qemu stderr ---\n{err.strip() or '(none)'}\n---")
    if result is None:
        return False, "kernel-ok line not seen"
    src, w, h, mm, rd = result.group(1), *map(int, result.groups()[1:])
    if src != source:
        return False, f"wrong source={src} (wanted {source})"
    if (w, h) not in ((1024, 768), (800, 600)):
        return False, f"unexpected framebuffer {w}x{h}"
    if mm < 3 or rd <= 0:
        return False, f"mmap={mm} ramdisk={rd}"
    return True, result.group(0)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--only")
    ap.add_argument("--timeout", type=int, help="override per-config timeout (s)")
    a = ap.parse_args()
    if not IMG.exists():
        print(f"{IMG} missing: run `python build.py image` first", file=sys.stderr)
        return 2
    passed = failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        for name, (source, timeout, args) in configs(tmp).items():
            if a.only and a.only != name:
                continue
            ok, info = run_one(name, source, a.timeout or timeout, args, tmp, a.verbose)
            print(f"{'PASS' if ok else 'FAIL'}  {name:12} {info}")
            passed += ok
            failed += not ok
    print(f"\n{passed} passed, {failed} failed, {passed + failed} total")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
