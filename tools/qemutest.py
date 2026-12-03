#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Boot build/ntos.img headless in QEMU and check the kernel's serial markers.

Boot configurations (each run with -smp 1 and -smp 4, -m 256M):
  bios-floppy  legacy BIOS (SeaBIOS), image as a 1.44 MB floppy (DL=0, CHS reads)
  bios-hdd     legacy BIOS, same image as an IDE hard disk (DL=0x80, INT 13h extensions)
  uefi         OVMF, image attached as USB mass storage (see note below)
  bios-q35     q35 machine (PCIe: MCFG/ECAM config access), image as SATA disk (-smp 4 only)
plus a keyboard-driven shell test (QEMU monitor `sendkey` types commands into /sys/bin/sh; output is
checked on the serial console) on bios-floppy and uefi, and a panic test: image variant with CMDLINE.TXT "panictest=1" (null dereference in the
kernel) booted via BIOS floppy and UEFI, expecting the register dump and stack trace.

Markers checked on every normal run (in this order):
  NTOS: kernel ok source=<bios|uefi> fb=WxH mmap=N ramdisk=BYTES   (first NTOS line)
  NTOS: mem total=<MiB> free=<MiB>
  NTOS: acpi ok cpus=<smp> ioapics=<n>
  NTOS: cpu <n> online      (exactly smp-1 distinct lines, n = 1..smp-1)
  NTOS: smp ok cpus=<smp>
  NTOS: pci ok devices=<n>
  NTOS: sched ok
  NTOS: vfs ok files=<n>          (n = files in /sys, > 0)
  NTOS: input ok                  (PS/2 controller + keyboard found)
  NTOS: user ok                   (PID 1 made its first syscall from ring 3)
  NTOS: utest ok passed=<n> failed=0   (apps/test: files, spawn/wait, threads+futex, mmap, a deliberate
                                        user segfault that must only kill the child, TLB shootdown, ...)
and no line containing "FAIL" or "PANIC".

UEFI note: OVMF has no floppy driver, so `if=floppy` is invisible to it. An
unpartitioned (superfloppy) FAT12 image attached as a USB mass-storage device
(`-device usb-ehci -device usb-storage`) or as IDE is exposed as a raw block device;
EDK2's partition driver finds no partition table, leaves it as one whole-disk volume,
the FAT driver mounts it and the boot manager runs /EFI/BOOT/BOOTX64.EFI. The USB
variant is what a real stick looks like, so that is the one tested (and `build.py run --uefi`
uses). OVMF needs a writable copy of the NVRAM vars file, made fresh for each run.

    python tools/qemutest.py [-v] [--only NAME[,NAME]] [--smp N] [--timeout SECONDS] [--no-panic]
Exit status is non-zero if any run fails.
"""
import argparse
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import toolchain  # noqa: E402
import mkfloppy   # noqa: E402

IMG = toolchain.BUILD / "ntos.img"
KOK = re.compile(r"NTOS: kernel ok source=(\w+) fb=(\d+)x(\d+) mmap=(\d+) ramdisk=(\d+)")


def with_cmdline(img_path, text, out_path):
    """Rebuild the image with a CMDLINE.TXT added (stage1/stage2 and files taken from the image)."""
    raw = Path(img_path).read_bytes()
    files = mkfloppy.read_fat12(raw)
    files.pop("\0free_bytes")
    b = mkfloppy.Builder()
    for name, data in files.items():
        b.add_file(name, data)
    b.add_file("CMDLINE.TXT", text.encode("ascii"))
    Path(out_path).write_bytes(b.build(raw[:512], raw[512:64 * 512]))


def machine_args(kind, img, smp, tmp, monitor_port=None):
    mon = f"tcp:127.0.0.1:{monitor_port},server,nowait" if monitor_port else "none"
    base = ["-m", "256M", "-smp", str(smp), "-display", "none", "-no-reboot", "-monitor", mon]
    if kind == "bios-floppy":
        return base + ["-drive", f"if=floppy,format=raw,file={img},snapshot=on", "-boot", "a"]
    if kind == "bios-hdd":
        return base + ["-drive", f"if=ide,format=raw,file={img},snapshot=on", "-boot", "c"]
    if kind == "bios-q35":
        return base + ["-machine", "q35", "-drive", f"if=ide,format=raw,file={img},snapshot=on", "-boot", "c"]
    if kind == "uefi":
        ovmf = toolchain.firmware("ovmf-code")
        vars_copy = Path(tmp) / f"vars-{smp}-{time.time_ns()}.fd"
        shutil.copyfile(Path(ovmf).with_name("edk2-i386-vars.fd"), vars_copy)
        return base + [
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={ovmf}",
            "-drive", f"if=pflash,format=raw,unit=1,file={vars_copy}",
            "-drive", f"if=none,id=stick,format=raw,file={img},snapshot=on",
            "-device", "usb-ehci,id=ehci", "-device", "usb-storage,bus=ehci.0,drive=stick"]
    raise ValueError(kind)


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


KEYNAMES = {" ": "spc", "-": "minus", "\n": "ret", "/": "slash", ".": "dot"}


def type_text(port, text):
    """Type text into the guest through the QEMU monitor (`sendkey`)."""
    with socket.create_connection(("127.0.0.1", port), timeout=10) as c:
        c.settimeout(2)
        try:
            c.recv(4096)
        except OSError:
            pass
        for ch in text:
            c.sendall(f"sendkey {KEYNAMES.get(ch, ch)}\n".encode())
            time.sleep(0.12)
            try:
                c.recv(4096)
            except OSError:
                pass


def boot(kind, img, smp, timeout, tmp, done_pred, verbose, label, keys=None):
    """keys = (prompt_regex, text): once the prompt appears on serial, type text; keeps waiting for done_pred."""
    log = Path(tmp) / f"{label}.log"
    log.write_text("")
    port = free_port() if keys else None
    cmd = [toolchain.tool("qemu-system-x86_64"), *machine_args(kind, img, smp, tmp, port), "-serial", f"file:{log}"]
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    deadline = time.time() + timeout
    text = ""
    typed = False
    try:
        while time.time() < deadline:
            text = log.read_text(errors="replace")
            if keys and not typed and re.search(keys[0], text):
                typed = True
                time.sleep(0.5)
                type_text(port, keys[1])
            if done_pred(text) or p.poll() is not None:
                time.sleep(0.3)                       # let trailing lines land
                text = log.read_text(errors="replace")
                break
            time.sleep(0.25)
    finally:
        if p.poll() is None:
            p.kill()
        p.wait()
    err = p.stderr.read() if p.stderr else ""
    return text, err


def check_normal(text, source, smp):
    """-> (ok, info)"""
    lines = [l.strip() for l in text.replace("\r", "").split("\n")]
    nt = [l for l in lines if l.startswith("NTOS")]
    first = next((l for l in lines if l.startswith("NTOS: ")), "")
    m = KOK.search(first)
    if not m:
        return False, "first NTOS line is not the kernel-ok line"
    src, w, h, mm, rd = m.group(1), *map(int, m.groups()[1:])
    if src != source:
        return False, f"wrong source={src} (wanted {source})"
    if (w, h) not in ((1024, 768), (800, 600)):
        return False, f"unexpected framebuffer {w}x{h}"
    if mm < 3 or rd <= 0:
        return False, f"mmap={mm} ramdisk={rd}"
    bad = [l for l in lines if "FAIL" in l or "PANIC" in l]
    if bad:
        return False, f"error line: {bad[0]}"

    def idx(rx):
        for i, l in enumerate(nt):
            if re.fullmatch(rx, l):
                return i
        return -1
    order = [
        r"NTOS: mem total=\d+ free=\d+",
        rf"NTOS: acpi ok cpus={smp} ioapics=\d+",
        rf"NTOS: smp ok cpus={smp}",
        r"NTOS: pci ok devices=\d+",
        r"NTOS: sched ok",
        r"NTOS: vfs ok files=[1-9]\d*",
        r"NTOS: input ok",
        r"NTOS: user ok",
        r"NTOS: utest ok passed=[1-9]\d* failed=0",
    ]
    last = -1
    for rx in order:
        i = idx(rx)
        if i < 0:
            return False, f"missing marker /{rx}/"
        if i < last and not rx.startswith("NTOS: sched"):
            return False, f"marker out of order: /{rx}/"
        last = max(last, i)
    online = sorted(int(x) for x in re.findall(r"^NTOS: cpu (\d+) online$", "\n".join(lines), re.M))
    if online != list(range(1, smp)):
        return False, f"cpu online lines {online}, wanted 1..{smp - 1}"
    mem = re.search(r"mem total=(\d+) free=(\d+)", text)
    ut = re.search(r"utest ok passed=(\d+)", text)
    vf = re.search(r"vfs ok files=(\d+)", text)
    return True, f"{m.group(0)[6:]} | cpus={smp} | mem={mem.group(1)}/{mem.group(2)} MiB | sys files={vf.group(1)} utest passed={ut.group(1)}"


SHELL_KEYS = "echo ntos-kbd-test\nls /sys/bin\ncat /sys/etc/version\n"


def check_shell(text):
    lines = [l.strip() for l in text.replace("\r", "").split("\n")]
    if "NTOS: utest ok" not in text:
        return False, "userspace self-test did not pass before the shell test"
    if not any(l.endswith("echo ntos-kbd-test") for l in lines):
        return False, "typed command was not echoed (keyboard input did not reach the shell)"
    if "ntos-kbd-test" not in lines:
        return False, "shell did not print the echo output"
    for name in ("init", "sh", "test"):
        if not any(l.startswith(name + " ") for l in lines):
            return False, f"ls /sys/bin output lacks '{name}'"
    if not any(l.startswith("ntos 0.") for l in lines):
        return False, "cat /sys/etc/version output missing"
    return True, "typed 3 commands via sendkey; echo, ls and cat output seen on serial"


def check_panic(text, source):
    need = ["NTOS: panictest: triggering 1", "NTOS: PANIC: page fault at 0000000000000000", "RIP=", "stack trace:",
            "system halted"]
    for n in need:
        if n not in text:
            return False, f"missing '{n}'"
    if not KOK.search(text) or f"source={source}" not in text:
        return False, "kernel-ok line missing/wrong source"
    return True, "panic path printed register dump + stack trace"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--only", help="comma-separated: bios-floppy,bios-hdd,uefi,bios-q35,shell,panic")
    ap.add_argument("--smp", type=int, help="run only this -smp value")
    ap.add_argument("--timeout", type=int, help="override per-run timeout (s)")
    ap.add_argument("--no-panic", action="store_true")
    a = ap.parse_args()
    if not IMG.exists():
        print(f"{IMG} missing: run `python build.py image` first", file=sys.stderr)
        return 2
    only = set(a.only.split(",")) if a.only else None
    want = lambda n: only is None or n in only  # noqa: E731
    passed = failed = 0

    def report(name, ok, info, text="", err=""):
        nonlocal passed, failed
        if verbose_or_fail(ok):
            print(f"--- {name} serial ---\n{text.strip() or '(empty)'}\n--- qemu stderr ---\n{err.strip() or '(none)'}\n---")
        print(f"{'PASS' if ok else 'FAIL'}  {name:22} {info}")
        passed += ok
        failed += not ok

    def verbose_or_fail(ok):
        return a.verbose or not ok

    with tempfile.TemporaryDirectory() as tmp:
        runs = []
        for kind, source in (("bios-floppy", "bios"), ("bios-hdd", "bios"), ("uefi", "uefi")):
            for smp in (1, 4):
                runs.append((kind, source, smp))
        runs.append(("bios-q35", "bios", 4))
        for kind, source, smp in runs:
            if not want(kind) or (a.smp and a.smp != smp):
                continue
            name = f"{kind} smp={smp}"
            text, err = boot(kind, IMG, smp, a.timeout or (150 if kind == "uefi" else 90), tmp,
                             lambda t: ("NTOS: utest" in t or "FAIL" in t or "PANIC" in t),
                             a.verbose, f"{kind}-{smp}")
            ok, info = check_normal(text, source, smp)
            report(name, ok, info, text, err)
        if want("shell"):
            for kind, source in (("bios-floppy", "bios"), ("uefi", "uefi")):
                if a.smp and a.smp != 4:
                    continue
                text, err = boot(kind, IMG, 4, a.timeout or (180 if kind == "uefi" else 120), tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or t.count("ntos-kbd-test") >= 2 and "ntos 0." in t,
                                 a.verbose, f"shell-{kind}", keys=(r"ntos:/> ", SHELL_KEYS))
                ok, info = check_shell(text)
                if ok and ("FAIL" in text or "PANIC" in text):
                    ok, info = False, "error line in serial output"
                report(f"shell {kind} smp=4", ok, info, text, err)
        if want("panic") and not a.no_panic:
            variant = Path(tmp) / "ntos-panic.img"
            with_cmdline(IMG, "panictest=1", variant)
            for kind, source in (("bios-floppy", "bios"), ("uefi", "uefi")):
                text, err = boot(kind, variant, 4, a.timeout or (150 if kind == "uefi" else 90), tmp,
                                 lambda t: "system halted" in t, a.verbose, f"panic-{kind}")
                ok, info = check_panic(text, source)
                report(f"panic {kind} smp=4", ok, info, text, err)
    print(f"\n{passed} passed, {failed} failed, {passed + failed} total")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
