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
  NTOS: net ok ip=10.0.2.15 gw=10.0.2.2 dns=10.0.2.3   (DHCP over the NIC; every run has -netdev user + a NIC)
  NTOS: desktop ok windows=<n>    (the desktop shell is up: n >= 2, wallpaper + taskbar)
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
import json
import os
import hashlib
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import toolchain  # noqa: E402
import mkfloppy   # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
IMG = toolchain.BUILD / "ntos.img"
KOK = re.compile(r"NTOS: kernel ok source=(\w+) fb=(\d+)x(\d+) mmap=(\d+) ramdisk=(\d+)")


def with_cmdline(img_path, text, out_path, extra_files=None):
    """Rebuild the image with a CMDLINE.TXT added (stage1/stage2 and files taken from the image).
    extra_files: {"CONFIG/network.conf": bytes, ...} are added too."""
    raw = Path(img_path).read_bytes()
    files = mkfloppy.read_fat12(raw)
    files.pop("\0free_bytes")
    b = mkfloppy.Builder()
    for name, data in files.items():
        b.add_file(name, data)
    b.add_file("CMDLINE.TXT", text.encode("ascii"))
    for name, data in (extra_files or {}).items():
        b.add_file(name, data)
    Path(out_path).write_bytes(b.build(raw[:512], raw[512:64 * 512]))


SNAPSHOT = "on"                                                  # "off" only for tests that read the disk image back


VGA = "VGA,edid=off"                                             # no EDID: the loaders keep 1024x768 (GUI tests click at fixed spots)


def machine_args(kind, img, smp, tmp, monitor_port=None, cpu=None, nic="e1000", hostfwd=None, extra=None):
    mon = f"tcp:127.0.0.1:{monitor_port},server,nowait" if monitor_port else "none"
    base = ["-m", "256M", "-smp", str(smp), "-display", "none", "-no-reboot", "-monitor", mon, "-vga", "none", "-device", VGA]
    if cpu:
        base += ["-cpu", cpu]
    if nic:                                                      # user-mode networking: gateway 10.0.2.2, DNS 10.0.2.3
        base += ["-netdev", "user,id=n0", "-device", f"{nic},netdev=n0"]
    if extra:                                                    # e.g. audio: -audiodev wav + the sound card
        base += list(extra)
    if kind == "bios-floppy":
        return base + ["-drive", f"if=floppy,format=raw,file={img},snapshot={SNAPSHOT}", "-boot", "a"]
    if kind == "bios-hdd":
        return base + ["-drive", f"if=ide,format=raw,file={img},snapshot={SNAPSHOT}", "-boot", "c"]
    if kind == "bios-cd":                                        # booting from the NTOS CD (build.py iso): El Torito floppy emulation
        return base + ["-cdrom", str(img), "-boot", "d"]
    if kind == "uefi-cd":                                        # OVMF booting the CD's UEFI entry
        ovmf = toolchain.firmware("ovmf-code")
        vars_copy = Path(tmp) / f"vars-{smp}-{time.time_ns()}.fd"
        shutil.copyfile(Path(ovmf).with_name("edk2-i386-vars.fd"), vars_copy)
        return base + [
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={ovmf}",
            "-drive", f"if=pflash,format=raw,unit=1,file={vars_copy}",
            "-cdrom", str(img), "-boot", "d"]
    if kind == "bios-q35":
        return base + ["-machine", "q35", "-drive", f"if=ide,format=raw,file={img},snapshot={SNAPSHOT}", "-boot", "c"]
    if kind == "uefi":
        ovmf = toolchain.firmware("ovmf-code")
        vars_copy = Path(tmp) / f"vars-{smp}-{time.time_ns()}.fd"
        shutil.copyfile(Path(ovmf).with_name("edk2-i386-vars.fd"), vars_copy)
        return base + [
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={ovmf}",
            "-drive", f"if=pflash,format=raw,unit=1,file={vars_copy}",
            "-drive", f"if=none,id=stick,format=raw,file={img},snapshot=on",
            "-device", "usb-ehci,id=ehci", "-device", "usb-storage,bus=ehci.0,drive=stick"]
    if kind == "uefi-sata":                                      # UEFI firmware, the image as an AHCI (SATA) disk
        ovmf = toolchain.firmware("ovmf-code")
        vars_copy = Path(tmp) / f"vars-{smp}-{time.time_ns()}.fd"
        shutil.copyfile(Path(ovmf).with_name("edk2-i386-vars.fd"), vars_copy)
        return base + [
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={ovmf}",
            "-drive", f"if=pflash,format=raw,unit=1,file={vars_copy}",
            "-device", "ich9-ahci,id=ahci",
            "-drive", f"if=none,id=hd,format=raw,file={img},snapshot={SNAPSHOT}",
            "-device", "ide-hd,drive=hd,bus=ahci.0"]
    if kind == "bios-usb":                                       # SeaBIOS booting from a USB stick on qemu-xhci
        return base + ["-device", "qemu-xhci,id=xhci",
                       "-drive", f"if=none,id=stick,format=raw,file={img},snapshot={SNAPSHOT}",
                       "-device", "usb-storage,bus=xhci.0,drive=stick,bootindex=0,id=bootstick"]
    if kind == "uefi-usb":                                       # OVMF booting from a USB stick on qemu-xhci
        ovmf = toolchain.firmware("ovmf-code")
        vars_copy = Path(tmp) / f"vars-{smp}-{time.time_ns()}.fd"
        shutil.copyfile(Path(ovmf).with_name("edk2-i386-vars.fd"), vars_copy)
        return base + [
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={ovmf}",
            "-drive", f"if=pflash,format=raw,unit=1,file={vars_copy}",
            "-device", "qemu-xhci,id=xhci",
            "-drive", f"if=none,id=stick,format=raw,file={img},snapshot={SNAPSHOT}",
            "-device", "usb-storage,bus=xhci.0,drive=stick,bootindex=0,id=bootstick"]
    if kind == "bios-nvme":                                      # SeaBIOS booting from an NVMe SSD
        return base + ["-drive", f"if=none,id=nv,format=raw,file={img},snapshot={SNAPSHOT}",
                       "-device", "nvme,serial=ntos0,drive=nv,bootindex=0"]
    if kind == "uefi-nvme":                                      # OVMF booting from an NVMe SSD
        ovmf = toolchain.firmware("ovmf-code")
        vars_copy = Path(tmp) / f"vars-{smp}-{time.time_ns()}.fd"
        shutil.copyfile(Path(ovmf).with_name("edk2-i386-vars.fd"), vars_copy)
        return base + [
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={ovmf}",
            "-drive", f"if=pflash,format=raw,unit=1,file={vars_copy}",
            "-drive", f"if=none,id=nv,format=raw,file={img},snapshot={SNAPSHOT}",
            "-device", "nvme,serial=ntos0,drive=nv,bootindex=0"]
    if kind in ("bios-virtio", "bios-virtio-legacy"):             # SeaBIOS booting from virtio-blk (modern, or legacy I/O-port only)
        return base + ["-drive", f"if=none,id=vd,format=raw,file={img},snapshot={SNAPSHOT}",
                       "-device", "virtio-blk-pci,drive=vd,bootindex=0" + (",disable-modern=on" if kind.endswith("legacy") else "")]
    if kind == "uefi-virtio":
        ovmf = toolchain.firmware("ovmf-code")
        vars_copy = Path(tmp) / f"vars-{smp}-{time.time_ns()}.fd"
        shutil.copyfile(Path(ovmf).with_name("edk2-i386-vars.fd"), vars_copy)
        return base + [
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={ovmf}",
            "-drive", f"if=pflash,format=raw,unit=1,file={vars_copy}",
            "-drive", f"if=none,id=vd,format=raw,file={img},snapshot={SNAPSHOT}",
            "-device", "virtio-blk-pci,drive=vd,bootindex=0"]
    raise ValueError(kind)


DISK_KINDS = ("bios-hdd", "bios-q35", "uefi-sata", "bios-usb", "uefi-usb", "bios-nvme", "uefi-nvme",
              "bios-virtio", "bios-virtio-legacy", "uefi-virtio")   # ATA PIO, AHCI, USB stick on xHCI, NVMe, virtio-blk (modern, legacy): BIOS and UEFI
LAST_REASON = ""                                                 # why the last boot() stopped: done / exited / stalled / timeout


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


KEYNAMES = {" ": "spc", "-": "minus", "\n": "ret", "/": "slash", ".": "dot", ":": "shift-semicolon", ">": "shift-dot"}


class Monitor:
    """QEMU human monitor over TCP: keys, mouse and screendumps."""

    def __init__(self, port, qmp_port=None):
        self.c = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.c.settimeout(1)
        self.drain()
        self.qmp_port, self.q = qmp_port, None

    def qmp(self, execute, arguments=None):
        """One QMP command (HMP cannot send absolute pointer events)."""
        if self.q is None:
            self.q = socket.create_connection(("127.0.0.1", self.qmp_port), timeout=10)
            self.q.settimeout(2)
            self.q.recv(4096)                                    # greeting
            self.q.sendall(b'{"execute":"qmp_capabilities"}\n')
            self.q.recv(4096)
        msg = {"execute": execute}
        if arguments:
            msg["arguments"] = arguments
        self.q.sendall((json.dumps(msg) + "\n").encode())
        time.sleep(0.05)
        try:
            self.q.recv(65536)
        except OSError:
            pass

    def move_abs(self, x, y, w=1024, h=768):
        """Absolute pointer position in screen pixels (vmmouse / usb-tablet); QEMU's abs axis is 0..0x7FFF."""
        self.qmp("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": x * 0x7FFF // (w - 1)}},
            {"type": "abs", "data": {"axis": "y", "value": y * 0x7FFF // (h - 1)}}]})

    def drain(self):
        try:
            self.c.recv(4096)
        except OSError:
            pass

    def cmd(self, text, wait=0.05):
        self.c.sendall((text + chr(10)).encode())
        time.sleep(wait)
        self.drain()

    def type(self, text):
        for ch in text:
            self.cmd("sendkey " + KEYNAMES.get(ch, ch), 0.12)

    def move(self, dx, dy):
        """Relative pointer motion, in chunks the PS/2 protocol can carry (run with mouseaccel=0 for 1 count = 1 px)."""
        while dx or dy:
            sx, sy = max(-100, min(100, dx)), max(-100, min(100, dy))
            self.cmd(f"mouse_move {sx} {sy}")
            dx -= sx
            dy -= sy

    def click(self):
        self.cmd("mouse_button 1", 0.2)
        self.cmd("mouse_button 0", 0.3)

    def screendump(self, path):
        Path(path).parent.mkdir(parents=True, exist_ok=True)
        self.cmd(f"screendump {path}", 1.0)

    def close(self):
        self.c.close()
        if self.q:
            self.q.close()


LAST_EXIT = None


def boot(kind, img, smp, timeout, tmp, done_pred, verbose, label, script=None, cpu=None, nic="e1000", extra=None, stall=None):
    """script = (ready_regex, fn(Monitor)): once ready_regex shows up on serial, fn drives the guest through the
    monitor (keys, mouse, screendump); boot() keeps waiting for done_pred."""
    log = Path(tmp) / f"{label}.log"
    log.write_text("")
    port = free_port() if script else None
    qport = free_port() if script else None
    cmd = [toolchain.tool("qemu-system-x86_64"), *machine_args(kind, img, smp, tmp, port, cpu, nic, None, extra), "-serial", f"file:{log}"]
    if qport:
        cmd += ["-qmp", f"tcp:127.0.0.1:{qport},server,nowait"]
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    deadline = time.time() + timeout
    text = ""
    ran = False
    global LAST_REASON
    LAST_REASON = "timeout"
    last_len, last_progress = -1, time.time()
    try:
        while time.time() < deadline:
            text = log.read_text(encoding="utf-8", errors="replace")
            if len(text) != last_len:                  # serial output is still coming: the guest is alive
                last_len, last_progress = len(text), time.time()
                if stall:                              # `timeout` then only caps the total, `stall` is the real limit
                    pass
            elif stall and time.time() - last_progress > stall:
                LAST_REASON = "stalled (no serial output for %d s)" % stall
                break
            if script and not ran and re.search(script[0], text):
                ran = True
                time.sleep(0.5)
                mon = Monitor(port, qport)
                try:
                    script[1](mon)
                finally:
                    mon.close()
            if done_pred(text) or p.poll() is not None:
                LAST_REASON = "done" if done_pred(text) else "QEMU exited by itself (status %s)" % p.poll()
                time.sleep(0.3)                       # let trailing lines land
                text = log.read_text(encoding="utf-8", errors="replace")
                break
            time.sleep(0.25)
    finally:
        global LAST_EXIT
        LAST_EXIT = p.poll()                          # None: QEMU was still running (we kill it); 0: it exited by itself
        if p.poll() is None:
            p.kill()
        p.wait()
    err = p.stderr.read() if p.stderr else ""
    return text, err


def check_normal(text, source, smp, gui=True, hardening=False, net=True):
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
    if gui:
        d = re.search(r"^NTOS: desktop ok windows=(\d+)$", "\n".join(lines), re.M)
        if not d or int(d.group(1)) < 2:
            return False, "missing 'NTOS: desktop ok windows=<n>' (n >= 2: wallpaper + taskbar)"
    if net and not re.search(r"^NTOS: net ok ip=10\.0\.2\.15 gw=10\.0\.2\.2 dns=10\.0\.2\.3$", "\n".join(lines), re.M):
        return False, "missing 'NTOS: net ok ip=10.0.2.15 gw=10.0.2.2 dns=10.0.2.3' (DHCP through the NIC failed)"
    if hardening and not re.search(r"NTOS: hardening: SMEP=1 SMAP=1", text):
        return False, "SMEP/SMAP not enabled on a -cpu max run"
    online = sorted(int(x) for x in re.findall(r"^NTOS: cpu (\d+) online$", "\n".join(lines), re.M))
    if online != list(range(1, smp)):
        return False, f"cpu online lines {online}, wanted 1..{smp - 1}"
    mem = re.search(r"mem total=(\d+) free=(\d+)", text)
    ut = re.search(r"utest ok passed=(\d+)", text)
    vf = re.search(r"vfs ok files=(\d+)", text)
    hd = re.search(r"NTOS: hardening: (.*)", text)
    nd = re.search(r"NTOS: net: eth0 mac=\S+ link=(\w+)", text)
    return True, f"{m.group(0)[6:]} | cpus={smp} | {hd.group(1).strip() if hd else ''} | net={"ok" if net else "-"} | mem={mem.group(1)}/{mem.group(2)} MiB | sys files={vf.group(1)} utest passed={ut.group(1)}"


def read_ppm(path):
    raw = Path(path).read_bytes()
    parts = raw.split(None, 4)
    assert parts[0] == b"P6", "not a P6 ppm"
    w, h = int(parts[1]), int(parts[2])
    return w, h, raw[len(raw) - w * h * 3:]


def write_png(ppm, png):
    w, h, px = read_ppm(ppm)
    rows = b"".join(b"\0" + px[y * w * 3:(y + 1) * w * 3] for y in range(h))

    def chunk(t, d):
        return len(d).to_bytes(4, "big") + t + d + (zlib.crc32(t + d) & 0xFFFFFFFF).to_bytes(4, "big")
    Path(png).parent.mkdir(parents=True, exist_ok=True)
    Path(png).write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", w.to_bytes(4, "big") + h.to_bytes(4, "big") + bytes([8, 2, 0, 0, 0]))
                          + chunk(b"IDAT", zlib.compress(rows, 6)) + chunk(b"IEND", b""))


def pix(img, x, y):
    w, _, px = img
    o = (y * w + x) * 3
    return px[o], px[o + 1], px[o + 2]


def near(c, want, tol):
    return all(abs(a - b) <= tol for a, b in zip(c, want))


def check_desktop_pixels(ppm, dark):
    """Known pixels of the idle desktop: taskbar colour and the brand tile on the start button."""
    img = read_ppm(ppm)
    w, h, _ = img
    bar = pix(img, w // 2, h - 20)
    want_bar = (0x0F, 0x0F, 0x10) if dark else (0xF2, 0xEF, 0xEA)
    if not near(bar, want_bar, 16):
        return False, f"taskbar pixel {bar} not near {want_bar}"
    tile = pix(img, 20, h - 26)                                  # left of the fox, inside the deep-red tile
    if not (tile[0] > 0x50 and tile[1] < 0x40 and tile[2] < 0x40):
        return False, f"start tile pixel {tile} is not brand red"
    wall = pix(img, w // 2, 10)
    if dark and sum(wall) > 3 * 0x60:
        return False, f"dark wallpaper pixel {wall} too bright"
    if not dark and sum(wall) < 3 * 0xB0:
        return False, f"light wallpaper pixel {wall} too dark"
    return True, f"taskbar {bar} tile {tile} wallpaper {wall}"


def gui_script(outdir, absolute=False):
    """Start button -> menu -> "About NTOS". absolute=True drives the VMware absolute pointer (vmmouse):
    positions are sent as QMP absolute events (HMP mouse_move only produces relative motion)."""
    shots = {}

    def goto(m, x, y, rel):
        if absolute:
            m.move_abs(x, y)
        else:
            m.move(*rel)

    def run(m):
        time.sleep(1.5)
        m.screendump(Path(outdir) / "gui-desktop.ppm")
        if not absolute:
            m.move(-1100, -800)                                  # pointer to the top-left corner (mouseaccel=0)
        goto(m, 34, 742, (34, 742))                              # onto the start button
        time.sleep(0.3)
        m.click()
        time.sleep(1.0)
        m.screendump(Path(outdir) / "gui-menu.ppm")
        goto(m, 94, 640, (60, -102))                             # "About NTOS": second to last (Shut Down... is last)
        m.click()
        time.sleep(2.0)
        m.screendump(Path(outdir) / "gui-about.ppm")
    return run, shots


def check_gui(text, outdir):
    if not re.search(r'NTOS: window created: id=\d+ title="About NTOS"', text):
        return False, "serial log has no 'window created ... About NTOS' line (start menu click did not open the window)"
    ok, info = check_desktop_pixels(Path(outdir) / "gui-desktop.ppm", False)
    if not ok:
        return False, info
    menu = read_ppm(Path(outdir) / "gui-menu.ppm")
    about = read_ppm(Path(outdir) / "gui-about.ppm")
    desk = read_ppm(Path(outdir) / "gui-desktop.ppm")
    if menu[2] == desk[2]:
        return False, "start menu screenshot is identical to the idle desktop"
    if about[2] == menu[2]:
        return False, "About window screenshot is identical to the menu screenshot"
    mpx = pix(menu, 150, 540)                                    # inside the open start menu panel (first item row, right of its label)
    if not near(mpx, (0xF7, 0xF5, 0xF2), 10):
        return False, f"start menu panel pixel {mpx}"
    for n in ("desktop", "menu", "about"):
        write_png(Path(outdir) / f"gui-{n}.ppm", Path(outdir) / f"gui-{n}.png")
    return True, "start menu opened, About NTOS created and drawn; " + info


class HttpHost:
    """Local HTTP server on 0.0.0.0 serving /file (300000 deterministic bytes); NTOS reaches it as 10.0.2.2:<port>."""

    def __init__(self, tmp):
        import http.server
        import socketserver
        import threading
        self.data = bytes((i * 7 + 3) & 0xFF for i in range(300000))
        www = Path(tmp) / "www"
        www.mkdir(exist_ok=True)
        (www / "file").write_bytes(self.data)

        class Handler(http.server.SimpleHTTPRequestHandler):
            def __init__(h, *a, **k):
                super().__init__(*a, directory=str(www), **k)

            def log_message(h, *a):
                pass
        self.srv = socketserver.ThreadingTCPServer(("0.0.0.0", 0), Handler)
        self.srv.daemon_threads = True
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


class MockClaude:
    """Mock Anthropic Messages API on 0.0.0.0 (plain HTTP). Round 1 streams thinking + text + a read_file tool_use whose
    input_json_delta is split into many chunks; round 2 must carry the tool_result and gets the final text. Every request
    is checked (headers, body shape); problems are collected in self.errors."""
    KEY = "mock-key-not-a-real-key"

    def __init__(self):
        import http.server
        import socketserver
        import threading
        self.errors, self.requests = [], []
        mock = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(h, *a):
                pass

            def do_POST(h):
                body = h.rfile.read(int(h.headers.get("Content-Length", "0")))
                mock.handle(h, body)
        self.srv = socketserver.ThreadingTCPServer(("0.0.0.0", 0), Handler)
        self.srv.daemon_threads = True
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()

    def bad(self, msg):
        self.errors.append(msg)

    def check_request(self, h, req):
        if h.path != "/v1/messages":
            self.bad("path " + h.path)
        if h.headers.get("x-api-key") != self.KEY:
            self.bad("x-api-key header missing or wrong")
        if h.headers.get("anthropic-version") != "2026-10-21":
            self.bad("anthropic-version is %r" % h.headers.get("anthropic-version"))
        if h.headers.get("content-type") != "application/json":
            self.bad("content-type is %r" % h.headers.get("content-type"))
        if req.get("model") != "claude-opus-5-5":
            self.bad("model %r" % req.get("model"))
        if req.get("stream") is not True:
            self.bad("stream is not true")
        if req.get("max_tokens") != 16000:
            self.bad("max_tokens %r" % req.get("max_tokens"))
        for k in ("temperature", "top_p", "top_k", "tool_choice", "thinking"):
            if k in req:
                self.bad("request must not contain " + k)
        if req.get("output_config") != {"effort": "medium"}:
            self.bad("output_config %r" % req.get("output_config"))
        tools = req.get("tools") or []
        if sorted(t.get("name") for t in tools) != ["list_dir", "read_file", "run_command", "write_file"]:
            self.bad("tools %r" % [t.get("name") for t in tools])
        if not all(t.get("eager_input_streaming") is True for t in tools):
            self.bad("a tool lacks eager_input_streaming")
        sysb = req.get("system")
        if not (isinstance(sysb, list) and sysb and sysb[0].get("cache_control") == {"type": "ephemeral"}):
            self.bad("system block lacks cache_control ephemeral")
        msgs = req.get("messages") or []
        if not msgs or msgs[0].get("role") != "user":
            self.bad("first message is not a user message")
        for m in msgs[:-1]:
            if m.get("role") == "assistant" and isinstance(m.get("content"), list) and m["content"] and m["content"][-1].get("type") == "text" and False:
                pass

    def handle(self, h, raw):
        import json
        try:
            req = json.loads(raw)
        except ValueError:
            self.bad("body is not JSON")
            req = {}
        self.check_request(h, req)
        msgs = req.get("messages") or []
        self.requests.append(len(msgs))
        round2 = len(msgs) >= 3
        if round2:
            last = msgs[-1]
            blocks = last.get("content") if isinstance(last.get("content"), list) else []
            tr = [b for b in blocks if b.get("type") == "tool_result"]
            if last.get("role") != "user" or len(tr) != 1 or tr[0].get("tool_use_id") != "toolu_01MOCK" or "ntos 0." not in str(tr[0].get("content")):
                self.bad("round 2 lacks the read_file tool_result with the version text: %r" % (blocks,))
            asst = msgs[-2]
            types = [b.get("type") for b in asst.get("content", [])] if isinstance(asst.get("content"), list) else []
            if types != ["thinking", "text", "tool_use"]:
                self.bad("assistant turn not kept as received: %r" % types)
            elif not asst["content"][0].get("signature", "").startswith("EqQB"):
                self.bad("thinking signature lost")
            elif asst["content"][2].get("input") != {"path": "/sys/etc/version"}:
                self.bad("tool_use input %r" % asst["content"][2].get("input"))
        h.send_response(200)
        h.send_header("Content-Type", "text/event-stream")
        h.send_header("Transfer-Encoding", "chunked")
        h.end_headers()

        def ev(name, obj):
            return ("event: %s\ndata: %s\n\n" % (name, json.dumps(obj, separators=(",", ":")))).encode()

        def chunk(b):
            h.wfile.write(b"%x\r\n" % len(b) + b + b"\r\n")
            h.wfile.flush()
            time.sleep(0.02)
        usage = {"input_tokens": 25, "cache_creation_input_tokens": 0, "cache_read_input_tokens": 1200, "output_tokens": 1}
        chunk(ev("message_start", {"type": "message_start", "message": {"id": "msg_m", "type": "message", "role": "assistant", "content": [],
                                                                   "model": "claude-opus-5-5", "stop_reason": None, "usage": usage}}))
        if not round2:
            chunk(ev("content_block_start", {"type": "content_block_start", "index": 0, "content_block": {"type": "thinking", "thinking": "", "signature": ""}}))
            chunk(ev("content_block_delta", {"type": "content_block_delta", "index": 0, "delta": {"type": "thinking_delta", "thinking": "Read the file."}}))
            chunk(ev("content_block_delta", {"type": "content_block_delta", "index": 0, "delta": {"type": "signature_delta", "signature": "EqQBCgIYAhIMmocksignature"}}))
            chunk(ev("content_block_stop", {"type": "content_block_stop", "index": 0}))
            chunk(ev("content_block_start", {"type": "content_block_start", "index": 1, "content_block": {"type": "text", "text": ""}}))
            for t in ("Let me ", "look at ", "the file."):
                chunk(ev("content_block_delta", {"type": "content_block_delta", "index": 1, "delta": {"type": "text_delta", "text": t}}))
            chunk(ev("content_block_stop", {"type": "content_block_stop", "index": 1}))
            chunk(ev("content_block_start", {"type": "content_block_start", "index": 2, "content_block": {"type": "tool_use", "id": "toolu_01MOCK", "name": "read_file", "input": {}}}))
            for piece in ("", '{"pa', 'th": "/s', "ys/e", "tc/ver", 'sion"', "}"):
                chunk(ev("content_block_delta", {"type": "content_block_delta", "index": 2, "delta": {"type": "input_json_delta", "partial_json": piece}}))
            chunk(ev("content_block_stop", {"type": "content_block_stop", "index": 2}))
            reason = "tool_use"
        else:
            chunk(ev("content_block_start", {"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}}))
            for t in ("The file says ", "mock-round-two-ok."):
                chunk(ev("content_block_delta", {"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": t}}))
            chunk(ev("content_block_stop", {"type": "content_block_stop", "index": 0}))
            reason = "end_turn"
        chunk(ev("message_delta", {"type": "message_delta", "delta": {"stop_reason": reason, "stop_sequence": None}, "usage": {"output_tokens": 20}}))
        chunk(ev("message_stop", {"type": "message_stop"}))
        h.wfile.write(b"0\r\n\r\n")
        h.wfile.flush()


def check_claude(text, mock):
    if mock.errors:
        return False, "mock server saw: " + "; ".join(mock.errors[:3])
    if mock.requests != [1, 3]:
        return False, "expected 2 requests with 1 then 3 messages, got %r" % (mock.requests,)
    m = re.search(r"^NTOS: claude turn stop=end_turn in=25 out=20 cache_read=1200 cache_create=0$", text, re.M)
    if not m:
        return False, "no final usage line with stop=end_turn cache_read=1200"
    if "NTOS: claude ok" not in text:
        return False, "no 'NTOS: claude ok'"
    if "mock-round-two-ok." not in text or "[tool: read_file]" not in text:
        return False, "console output lacks the streamed text / tool notice"
    if MockClaude.KEY in text:
        return False, "the API key appeared in the serial output"
    return True, "2 requests (tool_use then end_turn), headers+body validated, cache_read=1200, key not printed"


def check_claude_gui(text, mock):
    if mock.errors:
        return False, "mock server saw: " + "; ".join(mock.errors[:3])
    if mock.requests != [1, 3]:
        return False, "expected 2 requests with 1 then 3 messages, got %r" % (mock.requests,)
    if not re.search(r"^NTOS: claude-gui turn stop=end_turn in=25 out=20$", text, re.M):
        return False, "no final usage line with stop=end_turn"
    if "NTOS: claude-gui ok" not in text:
        return False, "no 'NTOS: claude-gui ok'"
    if MockClaude.KEY in text:
        return False, "the API key appeared in the serial output"
    return True, "window typed into with sendkey: 2 requests (tool_use then end_turn), key not logged"


class MockWeb:
    """Tiny web site on 0.0.0.0 for the browser test: a text page with one link, an image page (PNG + link), and a CSS-heavy
    page served gzip-compressed. NTOS reaches it as 10.0.2.2:<port>. self.hits records the paths asked for."""
    MAGENTA = (255, 0, 255)

    @staticmethod
    def png(w, h, rgb):
        def chunk(t, d):
            return len(d).to_bytes(4, "big") + t + d + (zlib.crc32(t + d) & 0xFFFFFFFF).to_bytes(4, "big")
        raw = b"".join(b"\0" + bytes(rgb) * w for _ in range(h))
        return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", w.to_bytes(4, "big") + h.to_bytes(4, "big") + b"\x08\x02\0\0\0") + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")

    @staticmethod
    def anim_gif(colors, delay_cs):
        """A 2x2 animated GIF (endless): one solid colour per frame, delay in 1/100 s. Palette of 4, LZW with a clear code every two pixels."""
        import struct
        pal = bytes([0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255])
        g = bytearray(b"GIF89a" + struct.pack("<HH", 2, 2) + bytes([0x81, 0, 0]) + pal + bytes([0x21, 0xFF, 11]) + b"NETSCAPE2.0" + bytes([3, 1, 0, 0, 0]))
        for c in colors:
            codes, acc, na, out = [4, c, c, 4, c, c, 5], 0, 0, bytearray()
            for code in codes:
                acc |= code << na
                na += 3
                while na >= 8:
                    out.append(acc & 255); acc >>= 8; na -= 8
            if na: out.append(acc & 255)
            g += bytes([0x21, 0xF9, 4, 0]) + struct.pack("<H", delay_cs) + bytes([0, 0, 0x2C]) + struct.pack("<HHHH", 0, 0, 2, 2) + bytes([0, 2, len(out)]) + out + b"\x00"
        return bytes(g) + b";"

    def __init__(self):
        import gzip
        import http.server
        import socketserver
        import threading
        self.hits = []
        self.ranges = []                                # (path, Range header, If-Range header) of requests that had a Range
        self.cookies = []                               # (path, Cookie header) of every request
        self.posts = []                                 # (path, body, Cookie header) of every POST
        pages = {
            "/index.html": ("text/html", b"<!doctype html><html><head><title>Text page</title></head><body>"
                            b"<h1>NTOS browser test</h1><p>The quick brown fox jumps over the lazy dog. This paragraph is long enough to wrap "
                            b"onto a second line inside the window, and it has <b>bold</b> and <i>italic</i> words.</p>"
                            b"<ul><li>first item</li><li>second item</li></ul><p><a href=\"/img.html\">Go to the image page</a></p><p><a href=\"file:///sys/etc/version\">Local file (blocked from web pages)</a></p></body></html>", None),
            "/img.html": ("text/html", b"<html><head><title>Image page</title></head><body><h2>Images</h2><p>A 96x64 magenta PNG:</p>"
                          b"<img src=\"/pic.png\" width=96 height=64><p>End of page.</p></body></html>", None),
            "/pic.png": ("image/png", self.png(96, 64, self.MAGENTA), None),
            "/anim.html": ("text/html", b"<html><body style=\"margin:0\"><img src=\"/anim.gif\" width=200 height=200 style=\"display:block\"><div style=\"height:3000px\"></div></body></html>", None),
            "/anim.gif": ("image/gif", self.anim_gif((1, 2), 25), None),
            "/ic.svg": ("image/svg+xml", b'<?xml version="1.0"?><svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 20 10"><rect width="20" height="10" fill="rgb(255,0,0)"/></svg>', None),
            "/css/bgx.css": ("text/css", b".c{width:60px;height:20px;background:url(img/bg2.svg) no-repeat}", None),
            "/css/img/bg2.svg": ("image/svg+xml", b'<svg width="60" height="20"><rect width="60" height="20" fill="rgb(255,0,255)"/></svg>', None),
            "/bg.svg": ("image/svg+xml", b'<svg width="30" height="20"><rect width="30" height="20" fill="rgb(0,0,255)"/></svg>', None),
            "/style.css": ("text/css", b".box{width:120px;height:60px;float:left;margin:8px}#a{background:#ff8800}#b{background:#00aa44}"
                           b"#c{background:#2255dd;border:4px solid #222}.row{display:flex;gap:10px;padding:10px;background:#eeeeaa}"
                           b".row div{flex:1;height:40px;background:#aa0088;color:#fff}table{border-collapse:collapse}td{background:#ccddff;padding:6px;border:1px solid #003}"
                           b"@media (min-width: 960px){.row div{background:#00aaaa}}", None),
            "/css.html": ("text/html", b"<html><head><title>CSS page</title><link rel=stylesheet href=/style.css></head><body style=\"background:#fdf6e3\">"
                          b"<h1 style=\"color:#aa2200\">Styled</h1><div class=box id=a></div><div class=box id=b></div><div class=box id=c></div>"
                          b"<div style=\"clear:both\"></div><div class=row><div>one</div><div>two</div><div>three</div></div>"
                          b"<table><tr><td>cell 1</td><td>cell 2</td></tr><tr><td colspan=2>wide cell</td></tr></table></body></html>", "gzip"),
        }
        mock = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(h, *a):
                pass

            def reply(h, body, extra=()):
                h.send_response(200)
                h.send_header("Content-Type", "text/html")
                h.send_header("Content-Length", str(len(body)))
                for k, v in extra:
                    h.send_header(k, v)
                h.end_headers()
                h.wfile.write(body)

            def do_POST(h):
                n = int(h.headers.get("Content-Length", "0"))
                body = h.rfile.read(n).decode("latin-1")
                mock.hits.append(h.path)
                mock.posts.append((h.path, body, h.headers.get("Cookie", ""), h.headers.get("Content-Type", "")))
                if h.path == "/api/echo":                       # the script's XMLHttpRequest POST
                    h.reply(b"echo:" + body.encode("latin-1"))
                elif h.path == "/upload":                       # the file-input test: answer with the size we got
                    h.reply(b"<html><head><title>Uploaded</title></head><body><h1>Uploaded %d bytes</h1></body></html>" % len(body))
                elif h.path == "/login" and "user=alice" in body and "pass=s3cret7" in body:
                    h.reply(b"<html><head><title>Welcome</title></head><body><h1>Logged in as alice</h1></body></html>",
                            [("Set-Cookie", "login=tok123; Path=/")])
                else:
                    h.reply(b"<html><body><h1>Login failed</h1></body></html>")

            def do_GET(h):
                mock.hits.append(h.path)
                mock.cookies.append((h.path, h.headers.get("Cookie", "")))
                if h.path.startswith("/html/"):                 # search form like html.duckduckgo.com/html/
                    q = h.path.partition("?")[2]
                    h.reply(b"<html><head><title>Search</title></head><body><h1>Search</h1><form action=\"/html/\" method=get>"
                            b"<input type=text name=q placeholder=\"Search\"><input type=submit value=Go></form>"
                            + (b"<h2>Results for " + q.encode() + b"</h2>" if q else b"") + b"</body></html>")
                    return
                if h.path == "/upload.html":                    # a multipart form with one file input
                    h.reply(b"<html><head><title>Upload</title></head><body><form method=post action=/upload enctype=multipart/form-data>"
                            b"<input type=file name=doc id=f accept=\".dat,text/plain\"><input type=submit value=Send></form></body></html>")
                    return
                if h.path == "/scrollbox.html":                 # an overflow:auto box (red band, then a tall blue one) on a long page
                    h.reply(b"<html><head><title>Scroll box</title></head><body style=\"margin:0\"><div style=\"width:300px;height:160px;overflow:auto\">"
                            b"<div style=\"height:60px;background:rgb(255,0,0)\"></div><div style=\"height:400px;background:rgb(0,0,255)\"></div></div>"
                            b"<div style=\"height:3000px\"></div></body></html>")
                    return
                if h.path == "/details.html":                   # closed <details>: red summary, blue body, green block after it
                    h.reply(b"<html><head><title>Details</title></head><body style=\"margin:0\"><details><summary style=\"background:rgb(255,0,0)\">Sum</summary>"
                            b"<div style=\"height:60px;background:rgb(0,0,255)\"></div></details><div style=\"height:30px;background:rgb(0,255,0)\"></div></body></html>")
                    return
                if h.path == "/select.html":                    # 12-option select (more than the 8 visible rows), submit, then a closed <details>
                    names = [b"Alpha", b"Bravo", b"Charlie", b"Delta", b"Echo", b"Foxtrot", b"Golf", b"Hotel", b"India", b"Juliet", b"Kilo", b"Lima"]
                    opts = b"".join(b"<option value=%s>%s</option>" % (n.lower(), n) for n in names)
                    h.reply(b"<html><head><title>Select</title></head><body style=\"margin:0\"><form action=/pick method=get><select name=c>" + opts +
                            b"</select><input type=submit value=Go></form><details><summary>More</summary>"
                            b"<div style=\"height:60px;background:rgb(0,0,255)\"></div></details></body></html>")
                    return
                if h.path == "/slow.bin":                       # 400 KB trickling out over ~5 s: download progress, Cancel and resume (Range / If-Range / ETag)
                    start, rng = 0, h.headers.get("Range")
                    if rng:
                        mock.ranges.append((h.path, rng, h.headers.get("If-Range")))
                        m = re.match(r"bytes=(\d+)-$", rng)
                        if m and h.headers.get("If-Range") in (None, '"slow1"'): start = int(m.group(1))
                    if start >= 400000:
                        h.send_response(416); h.send_header("Content-Range", "bytes */400000"); h.send_header("Content-Length", "0"); h.end_headers()
                        return
                    h.send_response(206 if start else 200)
                    h.send_header("Content-Type", "application/octet-stream")
                    h.send_header("ETag", '"slow1"')
                    h.send_header("Content-Length", str(400000 - start))
                    if start: h.send_header("Content-Range", "bytes %d-399999/400000" % start)
                    h.end_headers()
                    try:
                        left = 400000 - start
                        while left > 0:
                            n = min(50000, left)
                            h.wfile.write(bytes((start + i) & 255 for i in range(n)))
                            h.wfile.flush()
                            start += n; left -= n
                            time.sleep(0.6)
                    except OSError:
                        pass
                    return
                if h.path == "/js.html":                        # scripts: a timer recolours the red box, a click shows the blue one, a link's click is prevented
                    h.reply(b"<html><head><title>JS</title></head><body style=\"margin:0\"><div id=box style=\"width:300px;height:60px;background:rgb(255,0,0)\">box</div>"
                            b"<div id=later style=\"width:300px;height:60px;background:rgb(0,0,255);display:none\"></div>"
                            b"<a id=lnk href=\"/jsnav.html\" style=\"display:block;width:300px;height:60px;background:rgb(255,255,0)\">link</a>"
                            b"<script>var b=document.getElementById('box');"
                            b"b.addEventListener('click',function(){document.getElementById('later').style.display='block';});"
                            b"document.getElementById('lnk').addEventListener('click',function(e){e.preventDefault();console.log('prevented');});"
                            b"setTimeout(function(){b.style.backgroundColor='rgb(0,255,0)';console.log('timer ran');},700);"
                            b"console.log('script ran');</script></body></html>")
                    return
                if h.path == "/api/hello":
                    h.reply(b"hello")
                    return
                if h.path == "/jsfetch.html":                   # M3: fetch (red->green), XHR POST (red->cyan), a cross-origin fetch is refused (red->magenta)
                    h.reply(b"<html><body style=\"margin:0\"><div id=a style=\"width:300px;height:40px;background:rgb(255,0,0)\">a</div>"
                            b"<div id=b style=\"width:300px;height:40px;background:rgb(255,0,0)\">b</div><div id=c style=\"width:300px;height:40px;background:rgb(255,0,0)\">c</div>"
                            b"<script>fetch('/api/hello').then(function(r){return r.text();}).then(function(t){console.log('fetch '+t);"
                            b"if(t==='hello')document.getElementById('a').style.backgroundColor='rgb(0,255,0)';});"
                            b"var x=new XMLHttpRequest();x.open('POST','/api/echo');x.setRequestHeader('Content-Type','text/plain');"
                            b"x.onload=function(){console.log('xhr '+x.responseText);if(x.responseText==='echo:ping')document.getElementById('b').style.backgroundColor='rgb(0,255,255)';};x.send('ping');"
                            b"fetch('http://example.invalid/x').catch(function(e){console.log('blocked '+e.name);document.getElementById('c').style.backgroundColor='rgb(255,0,255)';});"
                            b"fetch('/api/echo',{method:'POST',headers:{'Content-Type':'text/plain\\r\\nX-Evil: 1'},body:'x'}).catch(function(e){console.log('badct '+e.name+' '+e.message);});"
                            b"</script></body></html>")
                    return
                if h.path == "/jsform.html":                    # M3: input event (red -> green when "hi" is typed), keydown, submit prevented (-> cyan, field set to "sent")
                    h.reply(b"<html><body style=\"margin:0\"><div id=echo style=\"width:300px;height:40px;background:rgb(255,0,0)\">e</div>"
                            b"<form id=f action=\"/go\" method=get><input id=q name=q type=text><input type=submit value=Go></form>"
                            b"<script>var q=document.getElementById('q'),e=document.getElementById('echo');"
                            b"q.addEventListener('input',function(ev){console.log('input '+q.value);if(q.value==='hi')e.style.backgroundColor='rgb(0,255,0)';});"
                            b"document.addEventListener('keydown',function(ev){console.log('key '+ev.key);});"
                            b"document.getElementById('f').addEventListener('submit',function(ev){if(q.value!=='hi'){console.log('submit allowed');return;}ev.preventDefault();console.log('submit prevented');q.value='sent';e.style.backgroundColor='rgb(0,255,255)';});"
                            b"</script></body></html>")
                    return
                if h.path == "/jsm5.html":                      # M5: a script's form.submit() to another site is blocked, hashchange, a 5000-byte value, a radio group, a relative form action after pushState
                    h.reply(b"<html><body style=\"margin:0\"><div style=\"width:300px;height:40px;background:rgb(255,0,0)\">a</div>"
                            b"<form id=x action=\"http://example.invalid/steal\" method=post><input name=s value=1></form>"
                            b"<form id=g action=b5 method=post><input id=t name=t type=text><input id=r1 type=radio name=r value=1 checked><input id=r2 type=radio name=r value=2></form>"
                            b"<script>window.addEventListener('hashchange',function(e){console.log('hashchange '+e.newURL.split('#')[1]+' '+location.hash);});"
                            b"setTimeout(function(){document.getElementById('x').submit();console.log('after blocked');},300);"
                            b"setTimeout(function(){location.hash='sec';},700);"
                            b"setTimeout(function(){document.getElementById('t').value='x'.repeat(5000);document.getElementById('r2').checked=true;history.pushState(null,'','/dir/x/p');document.getElementById('g').submit();},1400);"
                            b"</script></body></html>")
                    return
                if h.path == "/jskeys.html":                    # M6: a keydown handler cancels x, a beforeinput handler cancels z: typing a x b z c leaves "abc" in the field
                    h.reply(b"<html><body style=\"margin:0\"><div id=echo style=\"width:300px;height:40px;background:rgb(255,0,0)\">e</div>"
                            b"<form action=\"/go\" method=get><input id=q name=q type=text></form>"
                            b"<script>var q=document.getElementById('q');"
                            b"q.addEventListener('keydown',function(e){if(e.key==='x')e.preventDefault();});"
                            b"q.addEventListener('keypress',function(e){console.log('press '+e.key+' '+e.charCode);});"
                            b"q.addEventListener('beforeinput',function(e){if(e.data==='z')e.preventDefault();});"
                            b"q.addEventListener('input',function(e){console.log('input '+q.value);});"
                            b"</script></body></html>")
                    return
                if h.path == "/jsm6.html":                      # M6: layout reads (first read stale, later exact), document.cookie (HttpOnly hidden and untouchable), an image added after pushState
                    h.reply(b"<html><body style=\"margin:0\"><div id=box style=\"width:300px;height:40px;background:rgb(255,0,0)\">a</div>"
                            b"<div id=ck style=\"width:300px;height:40px;background:rgb(255,0,0)\">b</div>"
                            b"<script>var box=document.getElementById('box'),ck=document.getElementById('ck');"
                            b"console.log('first '+box.offsetWidth+' '+box.offsetHeight+' '+(window.innerWidth>300));"
                            b"setTimeout(function(){var r=box.getBoundingClientRect();console.log('box '+box.offsetWidth+'x'+box.offsetHeight+' '+r.width+' '+r.top+' '+(window.innerWidth>300)+' '+(document.documentElement.clientWidth>300));"
                            b"if(box.offsetWidth===300&&box.offsetHeight===40)box.style.backgroundColor='rgb(0,255,0)';},900);"
                            b"console.log('cookie '+document.cookie);document.cookie='w=7; Path=/';console.log('cookie2 '+document.cookie);"
                            b"if(document.cookie==='pub=1; w=7')ck.style.backgroundColor='rgb(0,255,255)';document.cookie='sid=evil; Path=/';"
                            b"setTimeout(function(){fetch('/api/cookie').then(function(){console.log('cookie fetched');});"
                            b"history.pushState(null,'','/sub/dir/p');var i=document.createElement('img');i.src='pic.png';document.body.appendChild(i);},1500);"
                            b"setTimeout(function(){console.log('m6 done');},2600);"
                            b"</script></body></html>",
                            [("Set-Cookie", "pub=1; Path=/"), ("Set-Cookie", "sid=abc; Path=/; HttpOnly")])
                    return
                if h.path == "/css1.html":                      # CSS grid (tracks, span, areas, alignment), floats with clear, @media range syntax and height queries
                    h.reply(b"<html><head><style>body{margin:0}"
                            b".g{display:grid;width:600px;grid-template-columns:100px 200px 300px;grid-template-rows:40px 40px}"
                            b".a{display:grid;width:600px;grid-template-columns:150px 1fr;grid-template-areas:'h h' 's m';grid-template-rows:30px 30px}"
                            b".f{width:100px;height:100px;float:left;background:rgb(255,0,0)}.c{overflow:hidden;background:rgb(0,255,255);height:60px}"
                            b"#m{width:300px;height:20px;background:rgb(255,0,0)}"
                            b"@media (width >= 300px) and (height >= 200px){#m{background:rgb(0,255,0)}}"
                            b"@media (width < 300px) or (height < 100px){#m{background:rgb(0,0,255)}}"
                            b"</style></head><body>"
                            b"<div class=g><div style=\"background:rgb(255,0,0)\"></div><div style=\"background:rgb(0,255,0)\"></div><div style=\"background:rgb(0,0,255)\"></div>"
                            b"<div style=\"grid-column:2 / 4;background:rgb(255,0,255)\"></div></div>"
                            b"<div class=a><div style=\"grid-area:h;background:rgb(255,255,0)\"></div><div style=\"grid-area:s;background:rgb(0,128,255)\"></div><div style=\"grid-area:m;background:rgb(255,128,0)\"></div></div>"
                            b"<div style=\"overflow:hidden\"><div class=f></div><div class=c></div><div style=\"clear:both;height:20px;background:rgb(0,160,0)\"></div></div>"
                            b"<div id=m></div></body></html>")
                    return
                if h.path in ("/tabs1.html", "/tabs2.html"):    # one red page, one blue page (tabs)
                    col = b"255,0,0" if h.path == "/tabs1.html" else b"0,0,255"
                    h.reply(b"<html><head><title>" + h.path[1:5].encode() + h.path[5:6].encode() + b"</title></head><body style=\"margin:0\"><div style=\"width:120px;height:60px;background:rgb(" + col + b")\"></div></body></html>")
                    return
                if h.path == "/icon.html":                      # a page with a favicon (the magenta png)
                    h.reply(b"<html><head><title>Icon</title><link rel=\"icon\" href=\"/pic.png\"></head><body>no icon in here</body></html>")
                    return
                if h.path == "/monkey.html":                    # hub for the monkey test: links (same tab, new tab, 404, local), a form, a tall block
                    links = b"".join(b"<a href=\"/monkey.html?n=%d\"%s>link%d</a> " % (i, b" target=_blank" if i % 5 == 0 else b"", i) for i in range(12))
                    h.reply(b"<html><head><title>Monkey</title></head><body>" + links + b"<a href=\"/nothere.html\">dead</a> <a href=\"#end\">down</a> <a href=\"/ctx.html\">ctx</a>"
                            b"<form action=\"/monkey_end.html\"><input name=q value=x> <input type=checkbox name=c> <select name=s><option>a<option>b</select> <textarea name=t>t</textarea> <button>go</button></form>"
                            b"<div style=\"height:3000px;background:rgb(200,220,200)\">tall</div><p id=end>end</p></body></html>")
                    return
                if h.path.startswith(("/monkey_end.html", "/monkeyend.html")):
                    h.reply(b"<html><head><title>MonkeyEnd</title></head><body>the monkey is done</body></html>")
                    return
                if h.path == "/pdf.html":                       # Print to PDF: a title that tries to leave the folder, a red box, an image, enough text for two pages
                    h.reply(b"<html><head><title>../x/Report Q1</title></head><body><div style=\"height:40px;background:rgb(200,0,0)\"></div><img src=\"/pic.png\">"
                            + b"".join(b"<p>Line %d of the report, with enough words in it to look like a paragraph.</p>" % i for i in range(60)) + b"</body></html>")
                    return
                if h.path == "/stack.html":                     # z-order across contexts (a dropdown in a plain relative wrapper over a later z-index:1 sibling) and a sticky bar
                    h.reply(b"<html><body style=\"margin:0\"><div style=\"position:sticky;top:0;height:30px;background:rgb(0,200,0)\">sticky</div>"
                            b"<div style=\"position:relative;height:30px;background:rgb(240,240,240)\">menu<div style=\"position:absolute;z-index:100;top:30px;left:0;width:200px;height:80px;background:rgb(255,0,0)\"></div></div>"
                            b"<div style=\"position:relative;z-index:1;height:120px;background:rgb(0,0,255)\"></div><div style=\"height:3000px\"></div></body></html>")
                    return
                if h.path == "/ctx.html":                       # one link for the right-click menu
                    h.reply(b"<html><head><title>Ctx</title></head><body><p><a href=\"/tabs2.html\">LINKTEXT</a></p><p><a href=\"/tabs1.html\" target=\"_blank\">BLANKLINK</a></p></body></html>")
                    return
                if h.path == "/sel.html":                       # one word that is an address: double-click, copy, paste it into the address bar
                    h.reply(b"<html><body><p>http://10.0.2.2:" + str(mock.port).encode() + b"/tabs2.html</p></body></html>")
                    return
                if h.path == "/zoom.html":                      # a 100x30 red box and a 60x20 blue box: zoom scales both
                    h.reply(b"<html><body style=\"margin:0\"><div style=\"width:100px;height:30px;background:rgb(255,0,0)\"></div>"
                            b"<div style=\"width:60px;height:20px;background:rgb(0,0,255);overflow:hidden;white-space:nowrap\"><a href=\"/zoomed.html\" style=\"color:rgb(0,0,255)\">WWWWWWWWWWWW</a></div></body></html>")
                    return
                if h.path == "/svgimg.html":                    # SVG files as <img> and CSS background, SVG gradient fills
                    h.reply(b"<html><head><style>body{margin:0}.b{width:200px;height:30px;background:url(/bg.svg) no-repeat}</style><link rel=stylesheet href=\"/css/bgx.css\"></head><body>"
                            b"<img src=\"/ic.svg\" width=160 height=80 style=\"display:block\">"
                            b"<div class=b></div><div class=c></div>"
                            b"<svg width=\"120\" height=\"20\"><defs><linearGradient id=\"g\"><stop offset=\"0\" stop-color=\"rgb(0,255,0)\"/><stop offset=\"0.5\" stop-color=\"rgb(0,255,0)\"/>"
                            b"<stop offset=\"0.5\" stop-color=\"rgb(255,255,0)\"/><stop offset=\"1\" stop-color=\"rgb(255,255,0)\"/></linearGradient></defs><rect width=\"120\" height=\"20\" fill=\"url(#g)\"/></svg>"
                            b"<svg width=\"60\" height=\"30\"><defs><clipPath id=\"cp\"><circle cx=\"15\" cy=\"15\" r=\"15\"/></clipPath></defs><rect width=\"60\" height=\"30\" fill=\"rgb(255,128,0)\" clip-path=\"url(#cp)\"/></svg>"
                            b"</body></html>")
                    return
                if h.path == "/css2.html":                      # gradients (hard stops = exact colours), inline SVG, aspect-ratio
                    h.reply(b"<html><head><style>body{margin:0}.r{width:300px;height:30px}</style></head><body>"
                            b"<div class=r style=\"background:linear-gradient(to right,rgb(255,0,0) 50%,rgb(0,0,255) 50%)\"></div>"
                            b"<div class=r style=\"background:linear-gradient(90deg,rgb(255,255,0),rgb(0,255,0));height:30px\"></div>"
                            b"<div style=\"width:100px;height:100px;background:radial-gradient(circle,rgb(0,255,255) 40%,rgb(255,0,255) 40%)\"></div>"
                            b"<svg width=\"120\" height=\"60\" viewBox=\"0 0 60 30\"><rect x=\"0\" y=\"0\" width=\"30\" height=\"30\" fill=\"rgb(255,128,0)\"/><circle cx=\"45\" cy=\"15\" r=\"12\" fill=\"rgb(0,160,0)\"/></svg>"
                            b"<div id=ar style=\"width:200px;aspect-ratio:2/1;background:rgb(0,128,255)\"></div>"
                            b"<div style=\"width:200px;height:10px;background:rgb(128,0,255)\"></div></body></html>")
                    return
                if h.path == "/jsnav.html":                     # M4: pushState + history.back() = popstate without a reload (green), then form.submit() leaves for /jsnav2.html
                    h.reply(b"<html><body style=\"margin:0\"><div id=a style=\"width:300px;height:40px;background:rgb(255,0,0)\">a</div>"
                            b"<form id=f action=\"/jsnav2.html\" method=get><input name=q value=hi><input type=checkbox name=c checked><select name=s><option value=x><option value=y selected></select></form>"
                            b"<script>var a=document.getElementById('a'),f=document.getElementById('f');"
                            b"var fd=new FormData(f);console.log('fd '+new URLSearchParams(fd).toString()+' '+f.elements.length);"
                            b"fetch('/api/echo',{method:'POST',body:new URLSearchParams({a:'1 2'})}).then(function(r){return r.text();}).then(function(t){console.log('echo '+t);});"
                            b"window.addEventListener('popstate',function(e){console.log('popstate '+JSON.stringify(e.state)+' '+location.pathname+location.search);a.style.backgroundColor='rgb(0,255,0)';setTimeout(function(){f.submit();},300);});"
                            b"document.addEventListener('keydown',function(e){console.log('key '+e.key+' ctrl='+e.ctrlKey+' shift='+e.shiftKey);});"
                            b"setTimeout(function(){history.pushState({n:1},'','/jsnav.html?pushed=1');console.log('pushed '+location.pathname+location.search+' '+history.length);},300);"
                            b"setTimeout(function(){history.back();},900);"
                            b"</script></body></html>")
                    return
                if h.path.startswith("/jsnav2.html"):          # reached by form.submit(): the query shows what the form sent; replaces itself with /jsnav3.html
                    h.reply(b"<html><body style=\"margin:0\"><div style=\"width:300px;height:40px;background:rgb(0,255,255)\">2</div>"
                            b"<script>console.log('page2 '+location.search);setTimeout(function(){location.replace('/jsnav3.html');},300);</script></body></html>")
                    return
                if h.path == "/jsnav3.html":
                    h.reply(b"<html><body style=\"margin:0\"><div style=\"width:300px;height:40px;background:rgb(255,0,255)\">3</div>"
                            b"<script>console.log('page3 '+location.pathname);location.href='http://example.invalid/x';</script></body></html>")
                    return
                if h.path == "/jsloop.html":                    # a script that never returns is interrupted; later scripts and DOMContentLoaded still run; an external script is fetched
                    h.reply(b"<html><body style=\"margin:0\"><div id=box style=\"width:300px;height:60px;background:rgb(255,0,0)\">box</div><div id=ext style=\"width:300px;height:60px;background:rgb(0,0,255)\">e</div>"
                            b"<script>document.addEventListener('DOMContentLoaded',function(){document.getElementById('box').style.backgroundColor='rgb(0,255,0)';});</script>"
                            b"<script>while(true){}</script><script src=\"/ext.js\"></script></body></html>")
                    return
                if h.path == "/jsdom.html":                     # DOM mutation: createElement+insertBefore (green), innerHTML (blue, later cyan), remove (yellow gone), noscript (magenta hidden)
                    h.reply(b"<html><body style=\"margin:0\"><div id=box style=\"width:300px;height:40px;background:rgb(255,0,0)\">box</div><div id=host style=\"width:300px\"></div>"
                            b"<div id=gone style=\"width:300px;height:40px;background:rgb(255,255,0)\">gone</div>"
                            b"<noscript><div style=\"width:300px;height:40px;background:rgb(255,0,255)\">ns</div></noscript>"
                            b"<script>var g=document.createElement('div');g.style.cssText='width:300px;height:40px;background:rgb(0,255,0)';g.appendChild(document.createTextNode('made'));"
                            b"document.body.insertBefore(g,document.getElementById('host'));"
                            b"document.getElementById('host').innerHTML='<div id=inner style=\"height:40px;background:rgb(0,0,255)\">h</div>';"
                            b"document.getElementById('gone').remove();document.getElementById('box').firstChild.data='new';"
                            b"setTimeout(function(){var i=document.getElementById('inner');console.log('inner '+(i?i.localName:'none'));if(i)i.style.backgroundColor='rgb(0,255,255)';},600);"
                            b"</script></body></html>")
                    return
                if h.path == "/ext.js":
                    h.send_response(200)
                    h.send_header("Content-Type", "application/javascript")
                    body = b"document.getElementById('ext').style.display='none';console.log('ext ran');"
                    h.send_header("Content-Length", str(len(body)))
                    h.end_headers()
                    h.wfile.write(body)
                    return
                if h.path == "/login.html" or h.path == "/login":
                    h.reply(b"<html><head><title>Login</title></head><body><h1>Log in</h1><form action=/login method=post>"
                            b"<input name=user><input type=password name=pass><input type=submit value=Login></form></body></html>")
                    return
                if h.path == "/blob.bin":                       # not displayable: the error page offers Save to /disk
                    body = b"NTOSBLOB" * 375
                    h.send_response(200)
                    h.send_header("Content-Type", "application/octet-stream")
                    h.send_header("Content-Length", str(len(body)))
                    h.end_headers()
                    h.wfile.write(body)
                    return
                if h.path == "/note.txt":                       # a text file served as octet-stream: saved, then opened from the Downloads panel (editor)
                    body = b"hello from the downloads panel" + bytes([10])
                    h.send_response(200)
                    h.send_header("Content-Type", "application/octet-stream")
                    h.send_header("Content-Length", str(len(body)))
                    h.end_headers()
                    h.wfile.write(body)
                    return
                if h.path == "/secret":
                    ok = "login=tok123" in h.headers.get("Cookie", "")
                    h.reply(b"<html><body><h1>" + (b"Secret page for alice" if ok else b"Not logged in") + b"</h1></body></html>")
                    return
                if h.path not in pages:
                    h.send_response(404)
                    h.send_header("Content-Length", "0")
                    h.end_headers()
                    return
                ctype, body, enc = pages[h.path]
                if enc == "gzip":
                    body = gzip.compress(body)
                h.send_response(200)
                h.send_header("Content-Type", ctype)
                h.send_header("Content-Length", str(len(body)))
                if h.path == "/index.html":
                    h.send_header("Set-Cookie", "sid=abc123; Path=/; HttpOnly")
                    h.send_header("Set-Cookie", "gone=1; Path=/; Max-Age=0")
                    h.send_header("Set-Cookie", "sec=1; Path=/; Secure")      # ignored: set over plain http
                if enc:
                    h.send_header("Content-Encoding", enc)
                h.end_headers()
                h.wfile.write(body)
        self.srv = socketserver.ThreadingTCPServer(("0.0.0.0", 0), Handler)
        self.srv.daemon_threads = True
        self.srv.handle_error = lambda *a: None                  # QEMU drops keep-alive connections when it exits
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


def count_color(img, want, tol=6, box=None):
    """Number of pixels near `want` (inside box = (x0, y0, x1, y1) when given). The taskbar is excluded by the caller's box."""
    w, h, px = img
    x0, y0, x1, y1 = box or (0, 0, w, h)
    n = 0
    for y in range(y0, y1):
        o = (y * w + x0) * 3
        for x in range(x0, x1):
            if abs(px[o] - want[0]) <= tol and abs(px[o + 1] - want[1]) <= tol and abs(px[o + 2] - want[2]) <= tol:
                n += 1
            o += 3
    return n


def find_color(img, want, tol=24, min_run=8, below=-1):
    """First (x, y) of a horizontal run of >= min_run pixels near `want` (an underline), scanning above the taskbar and below row `below`."""
    w, h, px = img
    for y in range(below + 1, h - 60):
        run = 0
        for x in range(w):
            o = (y * w + x) * 3
            if abs(px[o] - want[0]) <= tol and abs(px[o + 1] - want[1]) <= tol and abs(px[o + 2] - want[2]) <= tol:
                run += 1
                if run >= min_run:
                    return x - run // 2, y
            else:
                run = 0
    return None


def check_browserforms(text, mock, shots):
    if "/html/?q=ntos+kernel" not in mock.hits:
        return False, "search form did not send GET /html/?q=ntos+kernel; server saw %r" % [h for h in mock.hits if h.startswith("/html")]
    if len(mock.posts) != 1:
        return False, "expected exactly 1 POST (going back must not resend it), got %d" % len(mock.posts)
    path, body, cookie, ctype = mock.posts[0]
    if path != "/login" or sorted(body.split("&")) != ["pass=s3cret7", "user=alice"]:
        return False, "POST /login wrong: path=%s body=%r" % (path, body)
    if not ctype.startswith("application/x-www-form-urlencoded"):
        return False, "POST content type %r" % ctype
    sec = [c for p, c in mock.cookies if p == "/secret"]
    if sec != ["login=tok123"]:
        return False, "/secret got cookies %r, expected the login cookie" % sec
    if "s3cret" in text:
        return False, "the password appeared in the serial output"
    errs = re.findall(r"^NTOS: browser error (.*)$", text, re.M)
    if len(errs) != 1 or "cannot display" not in errs[0]:
        return False, "expected exactly one browser error (the octet-stream), got %r" % errs
    saved = text.count("NTOS: browser download saved")
    nodisk = text.count("NTOS: browser download Not saved: no /disk")          # a machine without /disk: the browser refuses (never writes /config)
    if saved + nodisk != 1:
        return False, "download of /blob.bin: saved %d, refused for lack of /disk %d" % (saved, nodisk)
    if mock.hits.count("/blob.bin") != 1 + saved:
        return False, "/blob.bin should be requested %d time(s) (view attempt, then Save when /disk exists), got %d" % (1 + saved, mock.hits.count("/blob.bin"))
    if text.count("NTOS: browser form post") != 1 or text.count("NTOS: browser form get") != 1:
        return False, "expected one form get and one form post log line"
    t = read_ppm(shots["typed"])
    if count_color(t, (0, 0, 0), 60, (0, 0, t[0], t[1] - 60)) < 100:
        return False, "typed page: no dark text on screen"
    if text.count("NTOS: browser bookmark added") != 2 or text.count("NTOS: browser bookmark removed") != 1:
        return False, "Ctrl+D x3 should add, remove, add: got %d added, %d removed" % (text.count("NTOS: browser bookmark added"), text.count("NTOS: browser bookmark removed"))
    return True, "bookmarks add/remove; search field typed + Enter -> GET /html/?q=ntos+kernel; login POST (urlencoded) set a cookie used by /secret; back did not resend; password not in serial"


def check_browser(text, mock, shots):
    nready = len(re.findall(r"^NTOS: browser page ready$", text, re.M))
    if nready != 6:
        return False, "expected 6 'NTOS: browser page ready' lines (text, image, back, css, resize, file), got %d" % nready
    if len(re.findall(r"^NTOS: browser navigate$", text, re.M)) != 5:
        return False, "expected 5 navigations (the blocked file link must not navigate)"
    if text.count("NTOS: browser blocked file link") != 1:
        return False, "the web page's file: link was not blocked"
    ck = dict()
    for path, c in mock.cookies:
        ck.setdefault(path, []).append(c)
    if ck.get("/index.html", [""])[0] != "":
        return False, "first request already carried a cookie"
    if ck.get("/img.html", [None])[0] != "sid=abc123" or ck.get("/pic.png", [None])[0] != "sid=abc123" or ck.get("/css.html", [None])[0] != "sid=abc123":
        return False, "cookie not sent back as exactly 'sid=abc123': %r" % ck
    if "NTOS: browser error" in text:
        return False, "browser reported an error: " + re.search(r"^NTOS: browser error.*$", text, re.M).group(0)
    for path in ("/index.html", "/img.html", "/pic.png", "/css.html", "/style.css"):
        if path not in mock.hits:
            return False, "server never saw a request for " + path
    info = []
    t = read_ppm(shots["text"])
    link = find_color(t, (0, 0, 238))
    if not link:
        return False, "text page: no blue link underline on screen"
    dark = count_color(t, (0, 0, 0), 40, (0, 0, t[0], t[1] - 60))
    if dark < 300:
        return False, "text page: only %d dark text pixels" % dark
    info.append(f"text {dark}px")
    im = read_ppm(shots["images"])
    mg = count_color(im, MockWeb.MAGENTA, 6, (0, 0, im[0], im[1] - 60))
    if mg < 96 * 64 * 0.95:
        return False, "image page: %d magenta pixels, expected about %d" % (mg, 96 * 64)
    info.append(f"image {mg}px")
    c = read_ppm(shots["css"])
    purple_before = count_color(c, (170, 0, 136), 3, (0, 0, c[0], c[1] - 60))
    rs = read_ppm(shots["resized"])
    purple_after = count_color(rs, (170, 0, 136), 3, (0, 0, rs[0], rs[1] - 60))
    teal_after = count_color(rs, (0, 170, 170), 3, (0, 0, rs[0], rs[1] - 60))
    if purple_before < 30000 or purple_after > 500 or teal_after < 30000:
        return False, "maximizing must restyle the page (@media min-width:960px): purple %d -> %d px, teal after %d px" % (purple_before, purple_after, teal_after)
    fl = read_ppm(shots["file"])
    if count_color(fl, (0, 0, 0), 60, (0, 0, fl[0], fl[1] - 60)) < 50:
        return False, "file:// page shows no text"
    box = (0, 0, c[0], c[1] - 60)
    for name, col, lo in (("orange box", (255, 136, 0), 120 * 60 * 0.9), ("green box", (0, 170, 68), 120 * 60 * 0.9), ("blue box", (34, 85, 221), 112 * 52 * 0.9),
                          ("flex items (below the floats)", (170, 0, 136), 30000), ("body bg", (253, 246, 227), 20000), ("table cells", (204, 221, 255), 400)):
        n = count_color(c, col, 3, box)
        if n < lo:
            return False, "css page: %s has %d pixels, expected >= %d" % (name, n, lo)
    info.append("css boxes/flex/table/bg ok")
    return True, "click, back, address bar, gzip, png, cookie round trip, file:// (web->file blocked), maximize restyle+relayout (@media): " + ", ".join(info)


def check_video(text, wav):
    m = re.search(r"^NTOS: video ok frames=(\d+) dropped=(\d+) bad=(\d+) audio=(\w+)$", text, re.M)
    if not m:
        return False, "no 'NTOS: video ok' line (the player did not run to the end)"
    frames, dropped, bad, audio = int(m.group(1)), int(m.group(2)), int(m.group(3)), m.group(4)
    if frames != 45 or bad:
        return False, "frames=%d bad=%d, expected 45 frames and none bad" % (frames, bad)
    if audio != "yes":
        return False, "audio=" + audio
    if dropped > 12:
        return False, "%d of 45 frames dropped" % dropped
    left, rate, why = load_wav(wav)
    if left is None:
        return False, why
    loud = [k for k, v in enumerate(left) if abs(v) > 1500]
    if not loud:
        return False, "the capture is silent (%d frames)" % len(left)
    dur = (loud[-1] - loud[0]) / rate
    if dur < 3.0:
        return False, "sound lasted %.2f s, expected about 4.5 s" % dur
    return True, "45 frames, %d dropped, %.1f s of sound captured from the mixer" % (dropped, dur)


def power_script(restart):
    """Start button -> Shut Down... -> the sheet: Enter = Shut down, Tab then Enter = Restart (vmmouse absolute pointer)."""
    def run(m):
        time.sleep(1.5)
        m.move_abs(34, 742)                                      # start button
        time.sleep(0.3)
        m.click()
        time.sleep(1.0)
        m.move_abs(94, 684)                                      # "Shut Down...": the last start-menu item
        m.click()
        time.sleep(1.5)
        if restart:
            m.cmd("sendkey tab", 0.3)
        m.cmd("sendkey ret", 0.3)
    return run


def check_power_off(text, exited):
    if exited != 0:
        return False, "QEMU did not exit by itself (exit status %r): the machine was not powered off" % (exited,)
    for want in ("NTOS: power: off requested", "NTOS: desktop: powering off", "NTOS: power: S5 SLP_TYP"):
        if want not in text:
            return False, "serial log has no '%s'" % want
    if "did not power" in text or "FAIL" in text or "PANIC" in text:
        return False, "error line in serial output"
    return True, "QEMU exited by itself after the ACPI S5 write"


def check_restart(text):
    if len(re.findall(r"NTOS: kernel ok ", text)) < 2:
        return False, "no second 'NTOS: kernel ok': the machine did not restart (boot() stopped: %s)" % LAST_REASON
    for want in ("NTOS: power: restart requested", "NTOS: desktop: restarting"):
        if want not in text:
            return False, "serial log has no '%s'" % want
    if len(re.findall(r"NTOS: desktop ok", text)) < 2:
        return False, "the desktop did not come up after the restart"
    if "FAIL" in text or "PANIC" in text:
        return False, "error line in serial output"
    how = re.search(r"NTOS: power: reset via ([^\r\n]+)", text)
    return True, "booted twice (reset via %s)" % (how.group(1) if how else "the FADT/hardware reset")


AUDIO_CARDS = {
    "intel-hda": ["-device", "intel-hda", "-device", "hda-output,audiodev=snd0"],
    "hda-duplex": ["-device", "intel-hda", "-device", "hda-duplex,audiodev=snd0"],
    "ac97": ["-device", "AC97,audiodev=snd0"],
    "usb-audio": ["-device", "qemu-xhci,id=xhci", "-device", "usb-audio,bus=xhci.0,audiodev=snd0"],
    "virtio-sound": ["-device", "virtio-sound-pci,audiodev=snd0"],
}


def audio_args(card, wav):
    return ["-audiodev", f"wav,id=snd0,path={wav},out.frequency=48000"] + AUDIO_CARDS[card]


def load_wav(path):
    import struct
    raw = Path(path).read_bytes()
    if len(raw) < 44 or raw[:4] != b"RIFF":
        return None, 0, "no WAV was captured (%d bytes)" % len(raw)
    ch, rate, bits = struct.unpack_from("<HIxxxxxxH", raw, 22)
    i = raw.find(b"data", 12)
    if i < 0 or bits != 16 or ch != 2:
        return None, 0, "unexpected capture format %d ch %d bit" % (ch, bits)
    pcm = raw[i + 8:]
    n = len(pcm) // 4
    return struct.unpack("<%dh" % (2 * n), pcm[:n * 4])[0::2], rate, ""


def tone_amp(x, rate, hz):
    """Goertzel: amplitude of the hz component of x."""
    import math
    w = 2 * math.cos(2 * math.pi * hz / rate)
    s1 = s2 = 0.0
    for v in x:
        s1, s2 = v + w * s1 - s2, s1
    p = s1 * s1 + s2 * s2 - w * s1 * s2
    return 2 * math.sqrt(max(p, 0)) / len(x)


def analyze_wav(path, want_hz):
    """Single tone: non-silent, frequency by zero crossings, no 10 ms dropout. -> (ok, info)"""
    left, rate, why = load_wav(path)
    if left is None:
        return False, why
    idx = [k for k, v in enumerate(left) if abs(v) > 3000]
    if not idx:
        return False, "the capture is silent (%d frames)" % len(left)
    a, b = idx[0], idx[-1]
    dur = (b - a) / rate
    if dur < 1.2:
        return False, "tone lasted %.2f s, expected about 1.5 s" % dur
    a += rate // 10                                          # skip the edges
    b -= rate // 10
    zc = sum(1 for k in range(a + 1, b) if (left[k - 1] < 0) != (left[k] < 0))
    hz = zc / 2 / ((b - a) / rate)
    if abs(hz - want_hz) > want_hz * 0.05:
        return False, "frequency %.1f Hz, wanted %d Hz" % (hz, want_hz)
    win = rate // 100
    for k in range(a, b - win, win):
        if max(abs(v) for v in left[k:k + win]) < 1000:
            return False, "dropout at %.3f s" % (k / rate)
    return True, "%d Hz measured (%.1f), %.2f s of tone, peak %d, no dropouts" % (want_hz, hz, dur, max(abs(v) for v in left[a:b]))


def analyze_mix(path):
    """Three streams: 440 Hz @100% stereo 48k, 1000 Hz @50% stereo 48k, 2000 Hz @25% mono 11.025k (resampled).
    Each component must come out at its own amplitude (16000 / 8000 / 4000 +-20%)."""
    left, rate, why = load_wav(path)
    if left is None:
        return False, why
    win = rate // 100
    loud = [k for k in range(0, len(left) - win, win) if max(abs(v) for v in left[k:k + win]) > 20000]    # all three playing
    if not loud or (loud[-1] - loud[0]) < rate * 7 // 10:
        return False, "the three streams never played together for 0.7 s"
    mid = (loud[0] + loud[-1]) // 2
    seg = left[mid - rate * 3 // 10: mid + rate * 3 // 10]
    got = [(hz, tone_amp(seg, rate, hz), want) for hz, want in ((440, 16000), (1000, 8000), (2000, 4000))]
    for hz, amp, want in got:
        if abs(amp - want) > want * 0.2:
            return False, "%d Hz component %.0f, wanted about %d" % (hz, amp, want)
    return True, "mixed streams: " + ", ".join("%d Hz %.0f" % (h, m) for h, m, _ in got) + " (wanted 16000/8000/4000, resampler included)"


def analyze_sat(path):
    left, rate, why = load_wav(path)
    if left is None:
        return False, why
    pk = max(left)
    if pk != 32767 or min(left) < 0:
        return False, "two 30000 streams gave max %d min %d (wanted a clip at 32767, no wrap)" % (pk, min(left))
    return True, "two streams of 30000 saturate at 32767 without wrapping"


def check_fetch(text, want_status=None, want_bytes=None, want_crc=None):
    m = re.search(r"^NTOS: fetch ok status=(\d+) bytes=(\d+) crc32=([0-9a-f]{8})$", text, re.M)
    if not m:
        f = re.search(r"^NTOS: fetch FAIL.*$", text, re.M)
        return False, f.group(0) if f else "no 'NTOS: fetch ok' line"
    st, nb, crc = int(m.group(1)), int(m.group(2)), m.group(3)
    if want_status is not None and st != want_status:
        return False, f"HTTP status {st}, wanted {want_status}"
    if want_bytes is not None and nb != want_bytes:
        return False, f"{nb} bytes, wanted {want_bytes}"
    if want_crc is not None and crc != "%08x" % want_crc:
        return False, f"crc32 {crc}, wanted {want_crc:08x}"
    return True, f"status={st} bytes={nb} crc32={crc}"


def internet_up():
    try:
        socket.create_connection(("api.anthropic.com", 443), 4).close()
        return True
    except OSError:
        return False


NET_KEYS = "ping -c 2 10.0.2.2\nifconfig\n"


def check_shellnet(text):
    if not re.search(r"^NTOS: ping 10\.0\.2\.2 sent=2 received=2$", text, re.M):
        return False, "ping 10.0.2.2: expected 2 of 2 replies"
    if not re.search(r"^\s+ip\s+10\.0\.2\.15$", text, re.M) or not re.search(r"configured \(DHCP\)", text):
        return False, "ifconfig output lacks the DHCP address 10.0.2.15"
    return True, "ping 10.0.2.2 2/2 replies; ifconfig shows 10.0.2.15 via DHCP"


NETCFG_KEYS1 = "ifconfig static 10.0.2.50/24 10.0.2.2 10.0.2.3\nifconfig\nping -c 2 10.0.2.2\nifconfig bogus\nifconfig dhcp\n"
NETCFG_KEYS2 = "ifconfig\n"


def netcfg_script(m):
    time.sleep(3.0)                      # let the boot-time DHCP lease land first
    m.type(NETCFG_KEYS1)
    time.sleep(6.0)                      # ping, then DHCP from scratch
    m.type(NETCFG_KEYS2)


def check_netcfg(text):
    """Static address set live from the shell, used (ping), then back to DHCP (SYS_NET_CONFIG)."""
    i = text.find("ifconfig: static address set")
    if i < 0:
        return False, "ifconfig static was not accepted"
    t = text[i:]
    if not re.search(r"configured \(static\)", t) or not re.search(r"^\s+ip\s+10\.0\.2\.50$", t, re.M):
        return False, "ifconfig does not show the static address 10.0.2.50"
    if not re.search(r"^NTOS: ping 10\.0\.2\.2 sent=2 received=2$", t, re.M):
        return False, "ping from the static address: expected 2 of 2 replies"
    if "usage: ifconfig" not in t:
        return False, "a bad ifconfig argument was not rejected"
    j = t.find("ifconfig: DHCP started")
    if j < 0 or not re.search(r"configured \(DHCP\)", t[j:]) or not re.search(r"^\s+ip\s+10\.0\.2\.15$", t[j:], re.M):
        return False, "after ifconfig dhcp the DHCP address 10.0.2.15 did not come back"
    return True, "static 10.0.2.50 set live, ping 2/2 from it, back to DHCP 10.0.2.15"


SHELL_KEYS = "echo ntos-kbd-test\nls /sys/bin\nps\nkill 1\ncat /sys/etc/version\n"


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
    ps = [l.split() for l in lines if re.match(r"^\d+ +\d+ +\d+ +\d+\.\d +\d+ +\S", l)]
    names = {p[5] for p in ps if len(p) > 5}
    if not {"idle", "init", "sh"} <= names:
        return False, f"ps lacks idle/init/sh (saw {sorted(names)})"
    if not any(p[5] == "sh" and int(p[4]) > 0 for p in ps if len(p) > 5):
        return False, "ps shows no memory for sh"
    if "kill 1: not allowed" not in lines:
        return False, "kill 1 (init) was not refused"
    return True, "typed 5 commands via sendkey; echo, ls, ps (idle/init/sh with memory), kill 1 refused, cat seen on serial"


# Keyboard layouts: layout=<id> keylog=1 on the command line; the kernel logs every character it makes ("NTOS: keylog U+00FC key=2F").
# HMP sendkey names are physical keys (US positions), so the expected text shows what the layout does to them.
KBD_CASES = {
    "de": ("y z bracket_left semicolon apostrophe minus alt_r-q shift-bracket_left alt_r-7 alt_r-e equal e shift-equal a less shift-less "
           "caps_lock bracket_left caps_lock",
           [0x7A, 0x79, 0xFC, 0xF6, 0xE4, 0xDF, 0x40, 0xDC, 0x7B, 0x20AC, 0xE9, 0xE0, 0x3C, 0x3E, 0xDC]),
    "fr": ("q a w z semicolon comma 1 shift-1 alt_r-0 2 alt_r-2 caps_lock 2 caps_lock",
           [0x61, 0x71, 0x7A, 0x77, 0x6D, 0x3B, 0x26, 0x31, 0x40, 0xE9, 0x7E, 0xE9]),
    "uk": ("shift-2 shift-3 shift-apostrophe alt_r-e", [0x22, 0xA3, 0x40, 0xE9]),
    "us": ("y z shift-2 alt_r-q", [0x79, 0x7A, 0x40])      # no AltGr on US: right Alt stays Alt, no character,
}


def kbd_script(keys):
    def run(m):
        for k in keys.split():
            m.cmd("sendkey " + k, 0.15)
    return run


def check_kbd(text, layout):
    want = KBD_CASES[layout][1]
    got = [int(x, 16) for x in re.findall(r"NTOS: keylog U\+([0-9A-F]+)", text)]
    if got != want:
        return False, "typed %s, expected %s" % (" ".join("%04X" % c for c in got), " ".join("%04X" % c for c in want))
    if "NTOS: utest ok" not in text:
        return False, "userspace self-test did not pass"
    return True, "%d keys typed through sendkey, characters match (%s)" % (len(want), " ".join("%04X" % c for c in want))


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
    ap.add_argument("--timeout", type=int, help="override per-run timeout (s)")
    ap.add_argument("--only", help="comma-separated: bios-floppy,bios-hdd,uefi,bios-q35,bios-max,disk,persist,churn,config,configq,logdisk,panicdump,sdcard,cdrom,cdboot,pwrbtn,raidmode,fatsweep,uas,dmesg,failwrite,fsck,usbfail,cdstick,cdstore,hybrid,cdchange,cdeject,ahcihot,blkbench,floppy,homesave,nic,rtl8139,e1000e,virtio-net-pci,igb,vmxnet3,shell,kbdlayout,kbdsettings,kbdtty,shellnet,netcfg,netboot,sysconf,theme,lock,addons,homeui,micui,paint,display,mediakeys,fetch,claude,claudekey,claudegui,browser,browserforms,audio,tls,gui,shots,panic,browserscroll,browserdetails,browserselect,browserdl,browserstart,browserstartconf,browsersidebtn,browserdlpanel,browserdlfull,browserdlurl,browserdlclean,browserbmfile,browserupload,browserjs,browserjsloop,browserjsoff,browserjsdom,browserjsconf,browserjskill,browserjsfetch,browsercss,browsercss2,browsersvgimg,browserzoom,browsertabs,browserhist,browsersel,browserctx,browserhistclear,browserzoomsite,browserfavicon,browsertabpost,browsertls,browsermonkey,browsertabreopen,browsersession,browserpdf,browserstack,browseranim,browseranimhide,browserjsnav,browserjsm5,browserjsm6,browserjskeys,browserjsform")
    ap.add_argument("--smp", type=int, help="run only this -smp value")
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
                runs.append((kind, source, smp, None))
        runs.append(("bios-q35", "bios", 4, None))
        runs.append(("bios-floppy", "bios", 4, "max"))            # -cpu max: RDRAND/RDSEED, SMEP/SMAP/UMIP
        for kind, source, smp, cpu in runs:
            tag = "bios-max" if cpu else kind
            if not (want(tag) or (not cpu and want(kind))) or (a.smp and a.smp != smp):
                continue
            name = f"{tag} smp={smp}"
            text, err = boot(kind, IMG, smp, a.timeout or (150 if kind == "uefi" else 90), tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or ("NTOS: utest" in t and "NTOS: net ok" in t),
                             a.verbose, f"{tag}-{smp}", cpu=cpu)
            ok, info = check_normal(text, source, smp, gui=True, hardening=bool(cpu))
            report(name, ok, info, text, err)
        for nic in ("rtl8139", "e1000e", "virtio-net-pci", "igb", "vmxnet3"):       # e1000 is the default NIC of every run above
            if not (want("nic") or want(nic)) or (a.smp and a.smp != 2):
                continue
            for kind, source in (("bios-floppy", "bios"), ("bios-q35", "bios")):
                text, err = boot(kind, IMG, 2, a.timeout or 90, tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or ("NTOS: utest" in t and "NTOS: net ok" in t),
                                 a.verbose, f"{nic}-{kind}", cpu="max", nic=nic)
                ok, info = check_normal(text, source, 2, gui=True, hardening=True)
                report(f"nic {nic} {kind} smp=2", ok, info, text, err)
        qdir = ROOT / "build" / "qemu"
        qdir.mkdir(parents=True, exist_ok=True)
        if want("kbdlayout"):
            for lay in ("de", "fr", "uk", "us"):
                kimg = Path(tmp) / f"ntos-kbd-{lay}.img"
                with_cmdline(IMG, f"console=1 layout={lay} keylog=1", kimg)
                for kind in (("bios-floppy", "uefi") if lay == "de" else ("bios-floppy",)):
                    n = len(KBD_CASES[lay][1])
                    text, err = boot(kind, kimg, 2, a.timeout or (150 if kind == "uefi" else 100), tmp,
                                     lambda t, n=n: "FAIL" in t or "PANIC" in t or len(re.findall("NTOS: keylog", t)) >= n,
                                     a.verbose, f"kbd-{lay}-{kind}", script=(r"ntos:/> ", kbd_script(KBD_CASES[lay][0])))
                    ok, info = check_kbd(text, lay)
                    report(f"keyboard {lay} {kind}", ok, info, text, err)
        if want("kbdtty"):                       # Latin-1 typed on the console: stored and echoed as UTF-8, Backspace removes the whole character
            tty_img = Path(tmp) / "ntos-kbdtty.img"
            with_cmdline(IMG, "console=1 layout=de", tty_img)
            keys = ("e c h o spc bracket_left semicolon apostrophe minus ret "
                    "e c h o spc bracket_left semicolon backspace x ret")

            def tty_drive(m):
                for k in keys.split():
                    m.cmd("sendkey " + k, 0.15)
            text, err = boot("bios-floppy", tty_img, 2, a.timeout or 100, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or t.count(chr(0xFC) + "x") >= 2,
                             a.verbose, "kbdtty", script=(r"ntos:/> ", tty_drive))
            lines = [l.strip() for l in text.replace(chr(13), "").split(chr(10))]
            want1, want2 = chr(0xFC) + chr(0xF6) + chr(0xE4) + chr(0xDF), chr(0xFC) + "x"
            if not any(l.endswith("echo " + want1) for l in lines):
                ok, info = False, "typed umlauts were not echoed on the console"
            elif want1 not in lines:
                ok, info = False, "the shell did not print the umlauts back (UTF-8 line did not arrive)"
            elif want2 not in lines:
                ok, info = False, "Backspace did not remove a whole UTF-8 character"
            else:
                ok, info = True, "typed 4 Latin-1 characters on the German layout: echoed and read by the shell as UTF-8, Backspace removes one character"
            report("console latin-1 de", ok, info, text, err)
        if want("disk"):                         # the boot volume read back through the kernel's FAT driver (/disk)
            import zlib
            disk_img = Path(tmp) / "ntos-disktest.img"
            with_cmdline(IMG, "disktest=1", disk_img)
            exp = {"/disk/NTOS.SYS": ROOT / "build" / "NTOS.SYS.ntlz", "/disk/ramdisk.img": ROOT / "build" / "RAMDISK.IMG.ntlz",
                   "/disk/EFI/BOOT/BOOTX64.EFI": ROOT / "build" / "BOOTX64.EFI"}
            for kind in DISK_KINDS + ("bios-floppy",):
                text, err = boot(kind, disk_img, 2, a.timeout or (180 if kind.startswith("uefi") else 100), tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or "NTOS: disktest ok" in t,
                                 a.verbose, f"disk-{kind}")
                ok, info = True, "boot volume mounted at /disk; 3 files read back with the right size and CRC32"
                if "NTOS: disktest ok" not in text:
                    ok, info = False, "no 'NTOS: disktest ok' (no /disk mount or a read failed)"
                for path, src in exp.items():
                    data = src.read_bytes()
                    want_line = f"disktest file {path} size={len(data)} crc={zlib.crc32(data):08x}"
                    if ok and want_line not in text:
                        ok, info = False, "missing/different: " + want_line
                report(f"disk {kind}", ok, info, text, err)
        if want("homesave"):                     # /home saved to /disk/HOME (opt-in), restored by the next boot; and a full disk / cap
            import fatcheck
            def home_case(kind, mode, extra_cmd, name, info_ok, conf=False):
                global SNAPSHOT
                himg = Path(tmp) / f"ntos-home-{mode}-{kind}.img"
                if conf:                                                                   # saving switched on by /config/storage.conf, as Settings does
                    with_cmdline(IMG, f"disktest={mode}", himg, extra_files={"CONFIG/storage.conf": b"home=1" + bytes([10]) + b"cap=2048" + bytes([10])})
                else:
                    with_cmdline(IMG, f"disktest={mode} homesave{extra_cmd}", himg)
                slow = kind == "bios-floppy"
                tmo = a.timeout or (900 if slow else 180 if kind.startswith("uefi") else 120)
                SNAPSHOT = "off"
                try:
                    t1, e1 = boot(kind, himg, 2, tmo, tmp, lambda t: "home write" in t or "PANIC" in t, a.verbose, f"home1-{mode}", stall=300 if slow else None)
                    errs, tree, _ = fatcheck.check(himg.read_bytes(), strict=False)           # the image as the power cut left it
                    t2, e2 = boot(kind, himg, 2, tmo, tmp, lambda t: "home verify" in t or "PANIC" in t, a.verbose, f"home2-{mode}", stall=300 if slow else None)
                finally:
                    SNAPSHOT = "on"
                left = [k for k in tree if k.upper().endswith(".NEW")]
                ok = "NTOS: home write ok" in t1 and "NTOS: home verify ok" in t2 and "NTOS: persist: home restored" in t2 and not errs and not left
                info = info_ok if ok else ("write: " + ([l for l in t1.splitlines() if "home" in l] or ["no result"])[-1] + " | verify: " + ([l for l in t2.splitlines() if "home" in l] or ["no result"])[-1] + f" | fatcheck {errs[:2]} | leftovers {left[:2]}")
                report(name, ok, info, t1 + t2, e1 + e2)
            for kind in ("bios-floppy", "bios-q35", "bios-usb"):
                home_case(kind, "home", "", f"home save {kind}", "boot 1 filled /home (dirs, 120 KB file, rename, delete, truncate) and waited for pending=0, power cut; boot 2 restored every file byte for byte; fatcheck clean")
            home_case("bios-hdd", "home", "", "home save via storage.conf bios-hdd", "home=1 / cap=2048 in /config/storage.conf (no command-line flag) switched /home saving on; boot 2 restored every file; fatcheck clean", conf=True)
            home_case("bios-hdd", "homedel", " homerestoredelay=500", "home restore skips names deleted meanwhile bios-hdd", "a name deleted while the (slowed) restore was running did not come back, its saved copy was removed, the other files were restored; fatcheck clean")
            home_case("bios-hdd", "homedisk", "", "home save disk space runs out bios-hdd", "4 x 250 KiB into ~840 KB free (no cap): the 128 KiB /config reserve held, the files that did not fit were refused (state FULL), a /config save still landed; boot 2 restored what was saved; fatcheck clean")
            home_case("bios-hdd", "homefull", " homecap=300", "home save full disk bios-hdd", "300 KiB cap: two 100 KiB files saved, the 200 KiB one refused (state FULL), a /config save still landed; boot 2 restored exactly those; fatcheck clean")
        if want("persist"):                      # data written by one boot is there after the next one (disk image NOT in snapshot mode)
            global SNAPSHOT
            for kind in DISK_KINDS + ("bios-floppy",):
                for variant, mode in (("synced", "persist"), ("unsynced", "persist-nosync")):
                    if kind == "bios-floppy" and variant == "unsynced":
                        continue                                           # writes take minutes on the floppy; one variant is enough there
                    pimg = Path(tmp) / f"ntos-persist-{variant}.img"
                    with_cmdline(IMG, "disktest=" + mode, pimg)
                    SNAPSHOT = "off"
                    try:
                        t1, e1 = boot(kind, pimg, 2, a.timeout or (900 if kind == "bios-floppy" else 180 if kind.startswith("uefi") else 100), tmp, lambda t: "persist write" in t or "PANIC" in t, a.verbose, f"persist1-{variant}", stall=300 if kind == "bios-floppy" else None)
                        t2, e2 = boot(kind, pimg, 2, a.timeout or (900 if kind == "bios-floppy" else 180 if kind.startswith("uefi") else 100), tmp, lambda t: "persist verify" in t or "PANIC" in t, a.verbose, f"persist2-{variant}", stall=300 if kind == "bios-floppy" else None)
                    finally:
                        SNAPSHOT = "on"
                    ok = "NTOS: persist write ok" in t1 and "NTOS: persist verify ok" in t2
                    info = f"boot 1 wrote 2 dirs + 7 files (create, 70 KB + 300 KB data, rename, delete, truncate), power cut{'' if variant == 'synced' else ' without sync'}; boot 2 read them all back"
                    if not ok:
                        info = "write: " + ([l for l in t1.splitlines() if "persist" in l] or ["no result"])[-1] + " | verify: " + ([l for l in t2.splitlines() if "persist" in l] or ["no result"])[-1]
                    report(f"persist {kind} {variant}", ok, info, t1 + t2, e1 + e2)
        if want("churn"):                        # power cut at random moments while the kernel creates/renames/deletes files
            import fatcheck
            for kind in DISK_KINDS:
                cut_points = (1, 2, 4, 7, 11, 16, 23, 31)
                bad = []
                for k in cut_points:
                    cimg = Path(tmp) / f"ntos-churn-{k}.img"
                    with_cmdline(IMG, "disktest=churn", cimg)
                    SNAPSHOT = "off"
                    try:
                        text, err = boot(kind, cimg, 2, a.timeout or (180 if kind.startswith("uefi") else 100), tmp, lambda t, k=k: f"NTOS: churn {k}\n" in t or "PANIC" in t, a.verbose, f"churn-{k}")
                    finally:
                        SNAPSHOT = "on"
                    errs, tree, info = fatcheck.check(cimg.read_bytes(), strict=False)
                    if f"NTOS: churn {k}" not in text:
                        bad.append(f"cut {k}: churn never reached")
                    elif errs:
                        bad.append(f"cut {k}: {errs[:2]}")
                    elif not tree.get("NTOS.SYS") or not tree.get("RAMDISK.IMG") or not tree.get("EFI/BOOT/BOOTX64.EFI"):
                        bad.append(f"cut {k}: boot files missing")
                    elif k == cut_points[-1]:
                        SNAPSHOT = "off"
                        try:
                            t2, e2 = boot(kind, cimg, 2, a.timeout or (180 if kind.startswith("uefi") else 100), tmp, lambda t: "NTOS: disk: /disk" in t or "boot volume not found" in t or "PANIC" in t, a.verbose, "churn-reboot")
                        finally:
                            SNAPSHOT = "on"
                        if "NTOS: disk: /disk = " not in t2:
                            bad.append("the volume after the last power cut does not mount")
                report(f"churn power cuts {kind}", not bad, f"{len(cut_points)} power cuts at different moments: no cross-links, chains valid, boot files intact, volume mounts again" if not bad else "; ".join(bad), "", "")
        if want("floppy"):                       # non-boot floppies: a data floppy in drive B at /floppy; the boot floppy swapped for one
            sys.path.insert(0, str(ROOT / "tools"))
            import mkfat
            addon = Path(tmp) / "addon.img"
            addon.write_bytes(mkfat.make({"HELLO.TXT": b"hello-from-addon"}, fat=12, sectors=2880, spc=1, label="ADDON"))
            fimg = Path(tmp) / "ntos-floppytest.img"
            with_cmdline(IMG, "console=1 disktest=floppy", fimg)
            text, err = boot("bios-hdd", fimg, 2, a.timeout or 100, tmp, lambda t: "floppytest readonly" in t or "PANIC" in t, a.verbose, "floppy-b",
                             extra=["-drive", f"if=floppy,index=1,format=raw,file={addon},snapshot=on"])
            ok = "NTOS: floppytest ok 1 'hello-from-addon'" in text and "NTOS: disk: /disk = " in text and "floppytest readonly=1" in text
            report("floppy B: at /floppy bios-hdd", ok, "data floppy in drive B mounted at /floppy (read-only: a write is refused), HELLO.TXT readable" if ok else "no floppytest ok / no /floppy mount", text, err)
            addon_rw = Path(tmp) / "addon-rw.img"
            addon_rw.write_bytes(addon.read_bytes())
            rimg = Path(tmp) / "ntos-floppyrw.img"
            with_cmdline(IMG, "console=1 disktest=floppy floppyrw=1", rimg)
            import fatcheck
            SNAPSHOT = "off"
            try:
                text, err = boot("bios-hdd", rimg, 2, a.timeout or 150, tmp, lambda t: "floppytest wrote" in t or "PANIC" in t, a.verbose, "floppy-rw",
                                 extra=["-drive", f"if=floppy,index=1,format=raw,file={addon_rw},snapshot=off"], stall=120)
                time.sleep(0.5)
            finally:
                SNAPSHOT = "on"
            errs, tree, _ = fatcheck.check(addon_rw.read_bytes(), strict=False)
            wrote = next((v for k, v in tree.items() if k.upper() == "WROTE.TXT"), b"")
            hello = next((v for k, v in tree.items() if k.upper() == "HELLO.TXT"), b"")
            ok = "floppytest wrote 0" in text and wrote == b"written-by-ntos" and hello == b"hello-from-addon" and not errs
            report("floppy B: writable bios-hdd", ok, "floppyrw=1: a file written to /floppy and synced is on the add-on disk, fatcheck clean, old file intact" if ok else
                   f"wrote={wrote!r} hello={hello!r} fatcheck={errs[:2]} | {[l for l in text.splitlines() if 'floppytest' in l]}", text, err)
            bootcopy = Path(tmp) / "ntos-floppyswap.img"
            with_cmdline(IMG, "console=1 disktest=floppy floppyburst homesave", bootcopy)
            keep = Path(tmp) / "ntos-floppyswap-keep.img"
            keep.write_bytes(bootcopy.read_bytes())

            def swap_script(m):
                time.sleep(3.0)
                m.cmd(f"change floppy0 {addon} raw", 1.0)                 # take the NTOS floppy out, put the add-on floppy in
                time.sleep(14.0)
                m.cmd(f"change floppy0 {keep} raw", 1.0)                  # and the NTOS floppy back
                time.sleep(2.0)

            text, err = boot("bios-floppy", bootcopy, 2, a.timeout or 600, tmp, lambda t: "floppytest restored" in t or "floppytest FAIL" in t or "PANIC" in t, a.verbose,
                             "floppy-swap", script=(r"NTOS: persist: /config", swap_script), stall=300)
            need = [("NTOS: disk: the boot disk was taken out", "swap seen"), ("NTOS: floppytest ok 1 'hello-from-addon'", "/floppy/HELLO.TXT readable after the swap"),
                    ("floppytest away pending=", "a save was queued while away"), ("addon-clean=1", "nothing written to the add-on disk"),
                    ("NTOS: disk: the boot disk is back", "boot floppy recognised"), ("floppytest burst=8", "all 8 queued saves (one of them in flight at the swap) reached /disk"), ("floppytest hburst=4", "the 4 /home files queued with them reached /disk/HOME"), ("floppytest restored pending=0", "queued /config save reached /disk")]
            missing = [w for s, w in need if s not in text]
            m_pend = re.search(r"floppytest away pending=(\d+)", text)
            if m_pend and int(m_pend.group(1)) == 0: missing.append("pending count was 0 while away")
            if text.count("(the NTOS disk)") < 2: missing.append("the NTOS disk listed in the media table at start and again when it came back")
            report("floppy swap bios-floppy", not missing and "PANIC" not in text, "boot floppy swapped for an add-on floppy and back: /floppy mounted, saves queued and then written to /disk" if not missing else "missing: " + ", ".join(missing), text, err)
        if want("cdrom"):                        # ATAPI CD-ROM (QEMU ide-cd) with an ISO 9660 image, read-only at /cdrom
            import zlib
            sys.path.insert(0, str(ROOT / "tools"))
            import mkiso
            files = {"readme.txt": b"hello from the cd\n" * 50, "data/Long File Name.bin": bytes(range(256)) * 37,
                     "data/deep/er/big.bin": bytes((i * 7 + i // 251) & 255 for i in range(300000)),
                     "data/scattered.bin": bytes((i * 13 + i // 97) & 255 for i in range(40000)),          # stored as 5 extents in reverse order
                     "data/Jöliet naïve ☃ name.txt": b"joliet name\n" * 20}          # long Unicode name: only the Joliet tree has it (no Rock Ridge)
            iso = Path(tmp) / "test.iso"
            iso.write_bytes(mkiso.make(dict(files, **{"boot/boot.img": bytes(2048)}), joliet=True, rock=False, multi={"scattered.bin": (8192, True)}, boot=[{"file": "boot/boot.img", "platform": 0, "sectors": 4}]))
            cimg = Path(tmp) / "ntos-cdrom.img"
            with_cmdline(IMG, "disktest=cdrom", cimg)
            for kind in ("bios-hdd", "bios-q35"):         # legacy IDE (PIIX) and AHCI (ICH9): both ATAPI paths
                text, err = boot(kind, cimg, 2, a.timeout or 100, tmp, lambda t: "NTOS: cdtest" in t or "PANIC" in t, a.verbose, f"cdrom-{kind}",
                                 extra=["-drive", f"if=none,id=cd0,format=raw,media=cdrom,readonly=on,file={iso}", "-device", "ide-cd,drive=cd0,bus=ide.1"])
                ok, info = "NTOS: cdtest ok" in text and "NTOS: disk: /cdrom = cd0" in text and "NTOS: disk: /cdrom is bootable (El Torito): BIOS, no emulation, image at block" in text, "ISO 9660 CD with a Joliet tree mounted at /cdrom; 5 files (long names, a Unicode name, nested dir, 300 kB, one stored as 5 scattered extents) read back with the right size and CRC32; the El Torito boot catalog is reported"
                for path, data in files.items():
                    want_line = f"cdtest file /cdrom/{path} size={len(data)} crc={zlib.crc32(data):08x}"
                    if ok and want_line not in text:
                        ok, info = False, "missing/different: " + want_line
                if not ok and "NTOS: cdtest ok" not in text:
                    info = "no 'NTOS: cdtest ok' / no /cdrom mount"
                report(f"cdrom {kind}", ok, info, text, err)
        if want("cdstick"):                      # booted from the CD: `usestick /usb` makes a plain stick the settings store; RAM changes are kept in /config/ram-backup
            sys.path.insert(0, str(ROOT / "tools"))
            import mkiso
            simg = Path(tmp) / "ntos-cdstick.img"
            with_cmdline(IMG, "console=1 disktest=cdstick", simg)
            iso = Path(tmp) / "ntos-cdstick.iso"
            iso.write_bytes(mkiso.make({"boot/ntos.img": simg.read_bytes()}, label="NTOS", joliet=True, rock=False,
                                       boot=[{"file": "boot/ntos.img", "platform": 0, "media": 2, "sectors": 1}, {"file": "boot/ntos.img", "platform": 0xEF, "media": 0, "sectors": 2880}]))
            raw = IMG.read_bytes()
            b = mkfloppy.Builder()
            b.add_file("CONFIG/ptest.txt", b"from the stick")
            stick = Path(tmp) / "plain-stick.img"
            stick.write_bytes(b.build(raw[:512], raw[512:64 * 512]))
            logp = Path(tmp) / "cdstick.log"

            def drive(m):
                t_end = time.time() + 60
                while time.time() < t_end and "ntos:/> " not in logp.read_text(encoding="utf-8", errors="replace"):
                    time.sleep(0.3)
                m.type("usestick /usb\n")

            text, err = boot("bios-cd", iso, 2, a.timeout or 120, tmp, lambda t: "NTOS: cdstick done" in t or "PANIC" in t, a.verbose, "cdstick",
                             script=(r"NTOS: cdstick early written", drive),
                             extra=["-device", "qemu-xhci,id=sx", "-drive", f"if=none,id=stk,format=raw,file={stick}", "-device", "usb-storage,bus=sx.0,drive=stk"])
            need = [("usestick /usb: done", "the shell command worked"), ("(NTOSCFG.TXT: the settings store", "the stick became /disk"),
                    ("changes made before it was plugged in were kept in /config/ram-backup", "RAM changes were kept"), ("NTOS: cdstick backup ok", "the backup has the RAM file"),
                    ("NTOS: cdstick done pending=0 dev=usb0", "everything was saved to the stick")]
            missing = [w for s, w in need if s not in text]
            files = {}
            try:
                files = {k.lower(): v for k, v in mkfloppy.read_fat12(stick.read_bytes()).items()}
            except AssertionError as e:
                missing.append(f"stick image unreadable: {e}")
            for name, want_data in (("ntoscfg.txt", None), ("config/ptest.txt", b"from the stick"), ("config/early.txt", b"changed before the stick"), ("config/ram-ba~1/early.txt", b"changed before the stick")):  # ram-backup is an LFN: the reader sees the 8.3 alias
                if name not in files or (want_data is not None and files[name] != want_data):
                    missing.append(f"{name} on the stick")
            report("cdstick bios-cd", not missing and "PANIC" not in text, "`usestick /usb` on a CD boot: NTOSCFG.TXT written, the stick is /disk, its settings loaded, the RAM change kept in /config/ram-backup and saved to the stick" if not missing else "missing: " + ", ".join(missing), text, err)
        if want("cdstore"):                      # booted from the CD: a USB stick with NTOSCFG.TXT becomes the settings store (/disk)
            sys.path.insert(0, str(ROOT / "tools"))
            import mkiso
            simg = Path(tmp) / "ntos-cdstore.img"
            with_cmdline(IMG, "disktest=cdstore", simg)
            mbr = Path(tmp) / "isombr2.bin"
            subprocess.run([toolchain.tool("nasm"), "-f", "bin", str(ROOT / "tools" / "isombr.asm"), "-o", str(mbr)], check=True)
            iso = Path(tmp) / "ntos-cdstore.iso"
            iso.write_bytes(mkiso.make({"boot/ntos.img": simg.read_bytes()}, label="NTOS", joliet=True, rock=False,
                                       boot=[{"file": "boot/ntos.img", "platform": 0, "media": 2, "sectors": 1}, {"file": "boot/ntos.img", "platform": 0xEF, "media": 0, "sectors": 2880}]))
            raw = IMG.read_bytes()
            for kind, src, hot in (("bios-cd", "bios", 0), ("uefi-cd", "uefi", 0), ("bios-cd", "bios", 1)):          # hot: the stick is plugged in after the desktop is up
                b = mkfloppy.Builder()
                b.add_file("NTOSCFG.TXT", b"settings store\r\n")
                b.add_file("CONFIG/ptest.txt", b"from the stick")
                stick = Path(tmp) / f"settings-{src}{hot}.img"
                stick.write_bytes(b.build(raw[:512], raw[512:64 * 512]))
                text, err = boot(kind, iso, 2, a.timeout or 120, tmp, lambda t: "NTOS: cdstore ok" in t or "NTOS: cdstore FAIL" in t or "PANIC" in t, a.verbose, f"cdstore-{src}{hot}",
                                 script=(r"NTOS: desktop ok", lambda m: m.qmp("device_add", {"driver": "usb-storage", "bus": "sx.0", "drive": "stk"})) if hot else None,
                                 extra=["-device", "qemu-xhci,id=sx", "-drive", f"if=none,id=stk,format=raw,file={stick}"] + ([] if hot else ["-device", "usb-storage,bus=sx.0,drive=stk"]))
                need = [("NTOS: disk: /disk = cdb0 FAT12", "booted from the CD image"), ("(NTOSCFG.TXT: the settings store", "the stick took over as /disk"),
                        ("NTOS: cdstore restored from the stick", "the stick's /CONFIG was loaded"), ("NTOS: cdstore ok pending=0 dev=usb0", "a new setting was saved to the stick")]
                missing = [w for s, w in need if s not in text]
                files = {}
                try:
                    files = {k.lower(): v for k, v in mkfloppy.read_fat12(stick.read_bytes()).items()}
                except AssertionError as e:
                    missing.append(f"stick image unreadable: {e}")
                if files.get("config/saved.txt") != b"saved from the CD session":
                    missing.append("CONFIG/saved.txt not on the stick")
                report(f"cdstore {kind}{' hot-plugged' if hot else ''}", not missing and "PANIC" not in text, "NTOS booted from the CD: a stick with NTOSCFG.TXT became /disk, its settings were loaded and a new one was written to it" if not missing else "missing: " + ", ".join(missing), text, err)
        if want("pwrbtn"):                       # the ACPI fixed power button (QMP system_powerdown): desktop = key event, text shell = clean shutdown
            for mode, kind in (("shell", "bios-hdd"), ("shell", "uefi"), ("desktop", "bios-hdd")):
                pimg = Path(tmp) / f"ntos-pwrbtn-{mode}.img"
                with_cmdline(IMG, "console=1" if mode == "shell" else "pwrbtn=1", pimg)
                gone = mode == "shell"
                ready = r"NTOS: power: ACPI power" if mode == "shell" else r"NTOS: desktop ok"
                text, err = boot(kind, pimg, 2, a.timeout or 120, tmp,
                                 (lambda t: "PANIC" in t or "S5 SLP_TYP" in t) if gone else (lambda t: "PANIC" in t or "power button pressed" in t),
                                 a.verbose, f"pwrbtn-{mode}-{kind}", script=(ready, lambda m: m.qmp("system_powerdown")))
                need = [("NTOS: power: ACPI power", "the button was enabled"), ("NTOS: power: power button pressed", "the press was seen")]
                if gone:
                    need += [("NTOS: power: no desktop, shutting down", "text shell: shutdown by the kernel"), ("S5 SLP_TYP", "ACPI S5 sequence")]
                missing = [w for s, w in need if s not in text]
                if gone and LAST_EXIT != 0:
                    missing.append("QEMU did not exit by itself (status %s)" % LAST_EXIT)
                if not gone and "shutting down" in text:
                    missing.append("a desktop was running but the kernel shut down by itself")
                report(f"power button {mode} {kind}", not missing and "PANIC" not in text,
                       ("system_powerdown: " + ("clean shutdown, QEMU exited" if gone else "NTOS_KEY_POWER sent to the desktop, system kept running")) if not missing else "missing: " + ", ".join(missing), text, err)
        if want("raidmode"):                     # a RAID-class storage controller (megasas, class 01:04) hides its disks: the log says so
            text, err = boot("bios-hdd", IMG, 1, a.timeout or 90, tmp, lambda t: "NTOS: desktop ok" in t or "PANIC" in t, a.verbose, "raidmode",
                             extra=["-device", "megasas"])
            want_line = "is a storage controller in RAID mode"
            ok = want_line in text and "PANIC" not in text
            report("raid mode controller", ok, "megasas (class 01:04) is reported as a RAID-mode controller with the AHCI hint" if ok else "no RAID-mode line in the log", text, err)
        if want("fatsweep"):                     # lost clusters in a FAT12 volume (as an interrupted remove leaves them) are freed at mount; FAT copy 2 is made equal to copy 1
            raw = bytearray(Path(IMG).read_bytes())
            rsv, fsz = int.from_bytes(raw[14:16], "little"), int.from_bytes(raw[22:24], "little")
            def ent(fatno, c):
                o = (rsv + fatno * fsz) * 512 + c + c // 2
                return o
            lost = [c for c in range(2500, 2600) if c % 2 == 0 and not (raw[ent(0, c)] | (raw[ent(0, c) + 1] & 0x0F) << 8)][:3]
            for c in lost:                                          # a one-cluster chain nobody owns, in both FAT copies
                for fno in (0, 1):
                    raw[ent(fno, c)] = 0xFF; raw[ent(fno, c) + 1] = (raw[ent(fno, c) + 1] & 0xF0) | 0x0F
            c2 = [c for c in range(2790, 2840) if c % 2 == 0 and not (raw[ent(0, c)] | (raw[ent(0, c) + 1] & 0x0F) << 8)][0]   # a FAT-2-only difference in another FAT sector (a free cluster marked used in copy 2 only): copy 2 is rewritten
            raw[ent(1, c2)] = 0xFF; raw[ent(1, c2) + 1] = (raw[ent(1, c2) + 1] & 0xF0) | 0x0F
            simg = Path(tmp) / "ntos-fatsweep.img"
            simg.write_bytes(bytes(raw))
            text, err = boot("bios-hdd", simg, 1, a.timeout or 90, tmp, lambda t: "NTOS: desktop ok" in t or "PANIC" in t, a.verbose, "fatsweep")
            ok = f"freed {len(lost)} lost cluster(s)" in text and "second FAT copy differed in" in text and "PANIC" not in text
            report("fat lost-cluster sweep", ok, f"{len(lost)} lost clusters freed at mount, FAT copy 2 resynced" if ok else "log lacks the sweep lines", text, err)
        if want("hybrid"):                       # the ISO written to a USB stick / disk (dd): BIOS (MBR code) and UEFI (ESP in the MBR)
            sys.path.insert(0, str(ROOT / "tools"))
            import mkiso
            mbr = Path(tmp) / "isombr.bin"
            subprocess.run([toolchain.tool("nasm"), "-f", "bin", str(ROOT / "tools" / "isombr.asm"), "-o", str(mbr)], check=True)
            iso = Path(tmp) / "ntos-hybrid.iso"
            iso.write_bytes(mkiso.make({"boot/ntos.img": IMG.read_bytes(), "readme.txt": b"NTOS hybrid ISO"}, label="NTOS", joliet=True, rock=False,
                                       boot=[{"file": "boot/ntos.img", "platform": 0, "media": 2, "sectors": 1}, {"file": "boot/ntos.img", "platform": 0xEF, "media": 0, "sectors": 2880}],
                                       hybrid={"file": "boot/ntos.img", "mbr": mbr.read_bytes()}))
            for kind, src, what in (("bios-hdd", "bios", "IDE hard disk"), ("bios-usb", "bios", "USB stick"), ("uefi-sata", "uefi", "SATA hard disk"), ("uefi", "uefi", "USB stick")):
                text, err = boot(kind, iso, 2, a.timeout or 120, tmp, lambda t: "NTOS: desktop ok" in t or "PANIC" in t, a.verbose, f"hybrid-{kind}")
                need = [(f"NTOS: kernel ok source={src}", f"booted by {src.upper()}"), ("FAT12 label='NTOS'", "/disk is the FAT12 volume inside the ISO"),
                        ("is saved to the boot medium", "/config is saved to it"), ("NTOS: desktop ok", "desktop reached")]
                missing = [w for s, w in need if s not in text]
                report(f"hybrid {kind}", not missing and "PANIC" not in text, f"ntos.iso as a {what} boots on {src.upper()}: the FAT12 image in the ISO is /disk, writable" if not missing else "missing: " + ", ".join(missing), text, err)
        if want("cdboot"):                       # the NTOS boot CD (build.py iso): BIOS (floppy emulation) and UEFI; read-only boot medium
            sys.path.insert(0, str(ROOT / "tools"))
            import mkiso
            iso = Path(tmp) / "ntos-boot.iso"
            iso.write_bytes(mkiso.make({"boot/ntos.img": IMG.read_bytes(), "readme.txt": b"NTOS boot CD\r\n"}, label="NTOS", joliet=True, rock=False,
                                       boot=[{"file": "boot/ntos.img", "platform": 0, "media": 2, "sectors": 1},
                                             {"file": "boot/ntos.img", "platform": 0xEF, "media": 0, "sectors": 2880}]))
            for kind, src in (("bios-cd", "bios"), ("uefi-cd", "uefi")):
                text, err = boot(kind, iso, 2, a.timeout or 120, tmp, lambda t: "NTOS: desktop ok" in t or "PANIC" in t, a.verbose, f"cdboot-{kind}")
                need = [(f"NTOS: kernel ok source={src}", f"booted from the CD by {src.upper()}"), ("NTOS: disk: /disk = cdb0 FAT12", "/disk is the El Torito image (cdb0)"),
                        ("NTOS: disk: /cdrom = cd0 ISO9660", "the disc is /cdrom"), ("boot medium is read-only (cdb0)", "/config is RAM only, said once"), ("NTOS: desktop ok", "desktop reached")]
                missing = [w for s, w in need if s not in text]
                report(f"cdboot {kind}", not missing and "PANIC" not in text, "NTOS boots from its CD (" + src.upper() + "): the image is /disk (read-only), the disc is /cdrom, settings stay in RAM" if not missing else "missing: " + ", ".join(missing), text, err)
        if want("cdchange"):                     # CD media change: a disc put into / taken out of an empty drive while the system runs
            sys.path.insert(0, str(ROOT / "tools"))
            import mkiso
            discs = {}
            for tag in ("A", "B"):
                p = Path(tmp) / f"disc{tag}.iso"
                p.write_bytes(mkiso.make({"id.txt": f"DISC-{tag}\n".encode(), "readme.txt": f"disc {tag}\n".encode() * 100}, joliet=True, rock=False))
                discs[tag] = p
            chimg = Path(tmp) / "ntos-cdchange.img"
            with_cmdline(IMG, "disktest=cdchange", chimg)
            variants = [("bios-hdd", "ide", "cdd", ["-device", "ide-cd,bus=ide.1,id=cdd"], "cd0"),
                        ("bios-q35", "ahci", "cdd", ["-device", "ide-cd,bus=ide.1,id=cdd"], "cd0"),
                        ("bios-hdd", "usb", "ucd", ["-device", "qemu-xhci,id=cxhci", "-drive", "if=none,id=ucdrv,media=cdrom,readonly=on",
                                                    "-device", "usb-bot,bus=cxhci.0,id=bot", "-device", "scsi-cd,bus=bot.0,drive=ucdrv,id=ucd"], "usb0")]
            for kind, what, qid, extra, dev in variants:
                label = f"cdchange-{what}"
                logp = Path(tmp) / f"{label}.log"

                def waitfor(rx, n=30):
                    t_end = time.time() + n
                    while time.time() < t_end:
                        if re.search(rx, logp.read_text(encoding="utf-8", errors="replace"), re.S):
                            return True
                        time.sleep(0.2)
                    return False

                def drive(m, qid=qid):
                    ok = waitfor(r"NTOS: cdchange start")                 # the drive starts empty
                    m.qmp("blockdev-change-medium", {"id": qid, "filename": str(discs["A"]), "format": "raw"})
                    ok = ok and waitfor(r"cdchange disc DISC-A")
                    m.qmp("blockdev-open-tray", {"id": qid})                      # the drive's eject button: the tray is locked, so the guest gets an event and ejects
                    ok = ok and waitfor(r"disc DISC-A.*cdchange gone")
                    m.qmp("blockdev-change-medium", {"id": qid, "filename": str(discs["B"]), "format": "raw"})
                    ok = ok and waitfor(r"cdchange gone.*disc DISC-B")
                    m.qmp("blockdev-change-medium", {"id": qid, "filename": str(discs["A"]), "format": "raw", "force": True})      # swapped without ejecting first (the tray is locked: forced)
                    ok = ok and waitfor(r"disc DISC-B.*disc DISC-A")
                    m.qmp("eject", {"id": qid, "force": True})
                    waitfor(r"disc DISC-B.*disc DISC-A.*cdchange gone")

                seq = r"disc DISC-A.*cdchange gone.*disc DISC-B.*disc DISC-A.*cdchange gone"
                text, err = boot(kind, chimg, 2, a.timeout or 120, tmp, lambda t: (re.search(seq, t, re.S) is not None and len(re.findall(rf"NTOS: media: {dev} (removed|ejected), unmounted", t)) >= 3) or "PANIC" in t, a.verbose, label,
                                 script=(r"NTOS: cdchange start", drive), extra=extra)
                ins = text.count(f"NTOS: media: {dev} inserted, mounted at /cdrom")
                rem = len(re.findall(rf"NTOS: media: {dev} (removed|ejected), unmounted", text))
                ok = re.search(seq, text, re.S) is not None and f"NTOS: media: {dev} eject button: ejected" in text and ins >= 3 and rem >= 3 and "PANIC" not in text
                report(f"cdchange {what}", ok, f"empty {what} CD drive: disc A inserted, ejected, B inserted, swapped for A, ejected: mounted at /cdrom each time ({ins}), unmounted ({rem})" if ok
                       else f"sequence not seen (inserted={ins} removed={rem})", text, err)
        if want("cdeject"):                      # Eject from NTOS: the shell's `eject /cdrom` unmounts the disc and opens the tray; closing it mounts it again
            sys.path.insert(0, str(ROOT / "tools"))
            import mkiso
            disc = Path(tmp) / "discE.iso"
            disc.write_bytes(mkiso.make({"id.txt": b"DISC-E\n"}, joliet=True, rock=False))
            ejimg = Path(tmp) / "ntos-cdeject.img"
            with_cmdline(IMG, "console=1", ejimg)
            logp = Path(tmp) / "cdeject.log"

            def waitfor(rx, n=30):
                t_end = time.time() + n
                while time.time() < t_end:
                    if re.search(rx, logp.read_text(encoding="utf-8", errors="replace"), re.S):
                        return True
                    time.sleep(0.2)
                return False

            stayed_out = []

            def drive(m):
                if not waitfor(r"NTOS: media: cd0 inserted, mounted at /cdrom"):
                    return
                m.type("eject /cdrom\n")
                if waitfor(r"NTOS: media: cd0 ejected, unmounted"):
                    time.sleep(5)                                           # the poller looks every second: an open tray means no disc
                    t = logp.read_text(encoding="utf-8", errors="replace")
                    stayed_out.append(t.count("cd0 inserted, mounted at /cdrom") == 1)
                    m.qmp("blockdev-close-tray", {"id": "cde"})            # push the tray back in: the same disc is seen again

            seq = r"cd0 inserted, mounted at /cdrom.*cd0 ejected, unmounted.*eject /cdrom: done.*cd0 inserted, mounted at /cdrom"
            text, err = boot("bios-hdd", ejimg, 2, a.timeout or 120, tmp, lambda t: re.search(seq, t, re.S) is not None or "PANIC" in t, a.verbose, "cdeject",
                             script=(r"ntos:/> ", drive),
                             extra=["-drive", f"if=none,id=cdrv,media=cdrom,readonly=on,format=raw,file={disc}", "-device", "ide-cd,drive=cdrv,bus=ide.1,id=cde"])
            ok = re.search(seq, text, re.S) is not None and stayed_out == [True] and "PANIC" not in text
            report("cdeject ide", ok, "shell `eject /cdrom`: unmounted, tray opened (no disc for 5 s); tray closed: mounted again" if ok
                   else f"sequence not seen (mounted / ejected / eject done / mounted again; tray stayed open: {stayed_out})", text, err)
        if want("ahcihot"):                      # AHCI hot plug: a second SATA disk "unplugged"/"plugged in" through the driver's port-change path
            hot = Path(tmp) / "ntos-ahcihot.img"
            with_cmdline(IMG, "disktest=ahcihot", hot)
            scratch = Path(tmp) / "ahci-scratch.img"
            scratch.write_bytes(bytes(8 << 20))
            text, err = boot("bios-q35", hot, 2, a.timeout or 100, tmp, lambda t: "NTOS: ahcihot ok" in t or "NTOS: ahcihot FAIL" in t or "PANIC" in t, a.verbose, "ahcihot",
                             extra=["-drive", f"if=none,id=sc,format=raw,file={scratch}", "-device", "ide-hd,drive=sc,bus=ide.1"])
            need = [("NTOS: blk: sata1", "second SATA disk found at start"), ("NTOS: ahci: sata1 unplugged", "unplug seen"), ("NTOS: ahci: sata1 plugged in", "plug seen"),
                    ("NTOS: media: sata1 inserted", "listed in the media table like a USB stick"), ("NTOS: ahcihot unplug 1: removed=1 media=1 gone=1", "unplugged disk shows as GONE"),
                    ("NTOS: ahcihot ok", "self-test passed")]
            missing = [w for s, w in need if s not in text]
            report("ahcihot bios-q35", not missing and "PANIC" not in text, "SATA disk unplug/plug twice: removed from the block registry, back as a removable medium (media table INSERTED/GONE), readable again" if not missing else "missing: " + ", ".join(missing), text, err)
        if want("blkbench"):                     # virtio-blk / NVMe on a scratch disk: completion by interrupt vs polling: data integrity, throughput, CPU use
            scratch = Path(tmp) / "bench-scratch.img"
            with scratch.open("wb") as fh:
                fh.truncate(512 << 20)
            for dev, devarg in (("virtio-blk", "virtio-blk-pci,drive=sc"), ("nvme", "nvme,drive=sc,serial=bench"),
                                ("nvme-4k", "nvme,drive=sc,serial=bench,logical_block_size=4096,physical_block_size=4096"),
                                ("virtio-blk-4k", "virtio-blk-pci,drive=sc,logical_block_size=4096,physical_block_size=4096"),
                                ("virtio-blk-legacy", "virtio-blk-pci,drive=sc,disable-modern=on,disable-legacy=off"),                  # I/O-port device, MSI-X
                                ("virtio-blk-legacy-intx", "virtio-blk-pci,drive=sc,disable-modern=on,disable-legacy=off,vectors=0")):  # I/O-port device, INTx
                for mode in (("irq",) if dev.endswith("4k") or dev.endswith("intx") else ("irq", "poll")):
                    bimg = Path(tmp) / f"ntos-blkbench-{dev}-{mode}.img"
                    with_cmdline(IMG, "disktest=blkbench benchmb=" + os.environ.get("BENCHMB", "256") + (" blkpoll" if mode == "poll" else ""), bimg)
                    text, err = boot("bios-hdd", bimg, 1, a.timeout or 120, tmp, lambda t: "NTOS: blkbench ok" in t or "NTOS: blkbench FAIL" in t or "PANIC" in t, a.verbose, f"blkbench-{dev}-{mode}",
                                     extra=["-drive", f"if=none,id=sc,format=raw,file={scratch}", "-device", devarg])
                    m = re.search(r"NTOS: blkbench \S+ read (\d+) MiB in (\d+) ms = (\d+) MiB/s, cpus idle (\d+)%, busiest cpu (\d+)% busy", text)
                    want_mode = "polling" if mode == "poll" else "interrupt"
                    missing = [w for s, w in ((f"completes by {want_mode}", f"{dev} completes by {want_mode}"), *((("4096-byte logical blocks", "4096-byte logical blocks seen"),) if dev.endswith("4k") else ()), ("verify ok", "write/read-back verify"), ("NTOS: blkbench ok", "bench finished")) if s not in text]
                    if not m: missing.append("no throughput line")
                    report(f"blkbench {dev} {mode}", not missing and "PANIC" not in text, (f"{m.group(1)} MiB in {m.group(2)} ms = {m.group(3)} MiB/s, cpu idle {m.group(4)}%, busiest cpu {m.group(5)}% busy" if m else "") + (" missing: " + ", ".join(missing) if missing else ""), text, err)
        if want("uas"):                          # USB Attached SCSI (bulk streams on xHCI): a FAT stick on UAS mounts and reads, raw write+verify, a BOT-vs-UAS speed number
            import mkfat
            fimg = Path(tmp) / "uas-fat.img"
            fimg.write_bytes(mkfat.make({"HELLO.TXT": b"hello-from-stick"}, fat=16, sectors=16384, label="UASSTICK"))
            mimg = Path(tmp) / "ntos-uasmedia.img"
            with_cmdline(IMG, "console=1 disktest=usbmedia", mimg)
            text, err = boot("bios-hdd", mimg, 2, a.timeout or 120, tmp, lambda t: "usbmedia ok 1" in t or "PANIC" in t or "usbmedia FAIL" in t, a.verbose, "uas-media",
                             extra=["-device", "qemu-xhci,id=sx", "-drive", f"if=none,id=sc,format=raw,file={fimg},snapshot=on",
                                    "-device", "usb-uas,bus=sx.0,id=ub", "-device", "scsi-hd,bus=ub.0,scsi-id=0,lun=0,drive=sc"])
            need = [("on UAS (bulk streams)", "the disk runs on UAS"), ("usbmedia ok 1 'hello-from-stick'", "FAT16 volume mounted at /usb, HELLO.TXT read over UAS")]
            missing = [w for s, w in need if s not in text]
            report("uas mount + read", not missing and "PANIC" not in text, "FAT16 stick on UAS (bulk streams): mounted at /usb, HELLO.TXT read" if not missing else "missing: " + ", ".join(missing), text, err)
            import fatcheck
            wimg = Path(tmp) / "uas-fat-rw.img"
            wimg.write_bytes(fimg.read_bytes())
            uimg = Path(tmp) / "ntos-uasfs.img"
            with_cmdline(IMG, "console=1 disktest=usbmedia usbfs", uimg)
            text, err = boot("bios-hdd", uimg, 2, a.timeout or 120, tmp, lambda t: "usbfs done" in t or "usbfs FAIL" in t or "PANIC" in t, a.verbose, "uas-fs",
                             extra=["-device", "qemu-xhci,id=sx", "-drive", f"if=none,id=sc,format=raw,file={wimg},snapshot=off",
                                    "-device", "usb-uas,bus=sx.0,id=ub", "-device", "scsi-hd,bus=ub.0,scsi-id=0,lun=0,drive=sc"])
            time.sleep(0.5)
            errs, tree, _ = fatcheck.check(wimg.read_bytes(), strict=True)
            def tget(name): return next((v for k, v in tree.items() if k.upper().replace("\\", "/").strip("/") == name), None)
            pat = bytes(ord("A") + (i * 7 + i // 251) % 26 for i in range(6000))
            a_ok, m_ok = tget("SUB/A.TXT") == pat[:5000], tget("SUB/MOVED.TXT") == pat[:100] + pat * 5
            gone = tget("GONE.TXT") is None and tget("B.TXT") is None
            ok = "usbfs done" in text and "on UAS (bulk streams)" in text and a_ok and m_ok and gone and tget("HELLO.TXT") == b"hello-from-stick" and not errs
            report("uas fat write + fatcheck", ok, "mkdir, create, a file grown to 30100 bytes over several appends, rename, delete through the UAS stick; fatcheck strict clean, contents byte for byte" if ok else
                   f"A={a_ok} moved={m_ok} gone={gone} fatcheck={errs[:3]} tree={sorted(tree)[:8]} | {[l for l in text.splitlines() if 'usbfs' in l]}", text, err)
            scratch = Path(tmp) / "uas-bench.img"
            with scratch.open("wb") as fh:
                fh.truncate(256 << 20)
            speeds = {}
            for tag, devs in (("bot", ["-device", "usb-storage,bus=sx.0,drive=sc"]),
                              ("uas", ["-device", "usb-uas,bus=sx.0,id=ub", "-device", "scsi-hd,bus=ub.0,scsi-id=0,lun=0,drive=sc"])):
                bimg = Path(tmp) / f"ntos-uasbench-{tag}.img"
                with_cmdline(IMG, "disktest=blkbench benchdev=usb0 benchmb=" + os.environ.get("BENCHMB", "64"), bimg)
                text, err = boot("bios-hdd", bimg, 2, a.timeout or 180, tmp, lambda t: "NTOS: blkbench ok" in t or "NTOS: blkbench FAIL" in t or "PANIC" in t, a.verbose, f"uasbench-{tag}",
                                 extra=["-device", "qemu-xhci,id=sx", "-drive", f"if=none,id=sc,format=raw,file={scratch},snapshot=on"] + devs)
                m = re.search(r"NTOS: blkbench \S+ read (\d+) MiB in (\d+) ms = (\d+) MiB/s", text)
                is_uas = "on UAS (bulk streams)" in text
                miss = [w for s, w in (("verify ok", "write/read-back verify"), ("NTOS: blkbench ok", "bench finished")) if s not in text]
                if is_uas != (tag == "uas"): miss.append("UAS in use" if tag == "uas" else "bulk-only in use")
                if not m: miss.append("no throughput line")
                else: speeds[tag] = int(m.group(3))
                report(f"uas bench {tag}", not miss and "PANIC" not in text, (f"{m.group(1)} MiB in {m.group(2)} ms = {m.group(3)} MiB/s" if m else "") + (" missing: " + ", ".join(miss) if miss else ""), text, err)
            if len(speeds) == 2:
                print(f"      UAS vs BOT read speed: BOT {speeds['bot']} MiB/s, UAS {speeds['uas']} MiB/s")
        if want("sdcard"):                       # SD host controller (QEMU sdhci-pci + sd-card): init, write and verify a scratch card
            scratch = Path(tmp) / "sd.img"
            scratch.write_bytes(bytes(16 * 1024 * 1024))
            cimg = Path(tmp) / "ntos-sdio.img"
            with_cmdline(IMG, "disktest=mmcio", cimg)
            for kind in ("bios-hdd", "uefi"):
                text, err = boot(kind, cimg, 2, a.timeout or (180 if kind == "uefi" else 100), tmp,
                                 lambda t: "NTOS: mmcio" in t or "PANIC" in t, a.verbose, f"sdcard-{kind}",
                                 extra=["-drive", f"if=none,id=sd0,format=raw,file={scratch},snapshot=on", "-device", "sdhci-pci", "-device", "sd-card,drive=sd0"])
                ok = "NTOS: mmcio ok mmc0 2048 sectors written and verified (32768 sectors on the device)" in text
                report(f"sdcard {kind}", ok, "SD card initialised (SDHC, 16 MiB), 2048 sectors written and read back identical" if ok else "no 'mmcio ok' (card init or I/O failed)", text, err)
        if want("logdisk"):                      # log=disk: the boot log is written to /disk/LOG.TXT as it happens; the previous one is kept as LOG.OLD
            import fatcheck
            for kind in ("bios-hdd", "uefi-usb", "bios-floppy"):
                limg = Path(tmp) / f"ntos-log-{kind}.img"
                with_cmdline(IMG, "log=disk", limg)
                SNAPSHOT = "off"
                try:
                    t1, e1 = boot(kind, limg, 2, a.timeout or (900 if kind == "bios-floppy" else 150), tmp, lambda t: "NTOS: desktop ok" in t or "PANIC" in t, a.verbose, "log1", stall=300 if kind == "bios-floppy" else None)
                    time.sleep(0.5)
                    errs1, tree1, _ = fatcheck.check(limg.read_bytes(), strict=False)
                    t2, e2 = boot(kind, limg, 2, a.timeout or (900 if kind == "bios-floppy" else 150), tmp, lambda t: "NTOS: desktop ok" in t or "PANIC" in t, a.verbose, "log2", stall=300 if kind == "bios-floppy" else None)
                    time.sleep(0.5)
                    errs2, tree2, _ = fatcheck.check(limg.read_bytes(), strict=False)
                finally:
                    SNAPSHOT = "on"

                def get(tree, name):
                    return next((v for k, v in tree.items() if k.upper() == name), b"").decode("utf-8", "replace")
                log1, log2, old2 = get(tree1, "LOG.TXT"), get(tree2, "LOG.TXT"), get(tree2, "LOG.OLD")
                need = ["NTOS: kernel ok", "NTOS: disk: /disk = ", "log=disk: writing the log", "NTOS: irq ok"]
                miss1 = [n for n in need if n not in log1]
                ok = not errs1 and not errs2 and not miss1 and "NTOS: kernel ok" in log2 and "NTOS: kernel ok" in old2 and old2.count("NTOS: kernel ok") == 1 and log2.count("NTOS: kernel ok") == 1
                info = (f"boot 1 wrote {len(log1)} bytes of log to /disk/LOG.TXT (fatcheck clean); boot 2 kept it as LOG.OLD ({len(old2)} bytes) "
                        f"and wrote a fresh LOG.TXT ({len(log2)} bytes)") if ok else \
                       f"missing in LOG.TXT: {miss1} | LOG.TXT {len(log1)} B, after boot 2: LOG.TXT {len(log2)} B LOG.OLD {len(old2)} B | fatcheck {errs1[:1]} {errs2[:1]}"
                report(f"log=disk {kind}", ok, info, t1 + t2, e1 + e2)
        if want("panicdump"):                    # log=disk + a kernel panic: the panic handler writes the log tail into /disk/PANIC.LOG
            import fatcheck
            for kind in ("bios-hdd", "bios-q35", "bios-nvme", "bios-floppy", "bios-usb", "uefi-usb"):    # the floppy and USB sticks too (polled FDC / xHCI writes)
                pimg = Path(tmp) / f"ntos-pdump-{kind}.img"
                with_cmdline(IMG, "console=1 log=disk latepanic=1", pimg)
                SNAPSHOT = "off"
                try:
                    text, err = boot(kind, pimg, 2, a.timeout or (900 if kind == "bios-floppy" else 180), tmp, lambda t: "system halted" in t and "panic log saved" in t or "panic dump write failed" in t,
                                     a.verbose, f"pdump-{kind}", stall=300 if kind == "bios-floppy" else None)
                    time.sleep(0.5)
                    errs, tree, _ = fatcheck.check(pimg.read_bytes(), strict=False)
                finally:
                    SNAPSHOT = "on"
                pl = next((v for k, v in tree.items() if k.upper() == "PANIC.LOG"), b"").decode("utf-8", "replace")
                lt = next((v for k, v in tree.items() if k.upper() == "LOG.TXT"), b"").decode("utf-8", "replace")
                need = ["NTOS: PANIC: page fault", "stack trace:", "system halted", "--- screen ---"]
                miss = [n for n in need if n not in pl]
                if "log saved to disk (PANIC.LOG)" not in text: miss.append("panic screen line 'log saved to disk'")
                ok = not errs and not miss
                ok = bool(ok) and "armed" in text
                info = (f"panic at boot: PANIC.LOG holds the last {len(pl.rstrip(chr(0)))} bytes of log incl. the register dump and 'system halted' (LOG.TXT has {len(lt)}); fatcheck clean") if ok else                        f"PANIC.LOG missing {miss} | armed={'armed' in text} | fatcheck {errs[:2]} | tail: {pl.rstrip(chr(0))[-120:]!r}"
                report(f"panic dump {kind}", ok, info, text, err)
        if want("configq"):                      # /config saves still queued in the write-behind thread when the power goes
            import fatcheck
            for kind, extra_cmd in (("bios-floppy", ""), ("bios-hdd", ""), ("bios-q35", ""), ("bios-nvme", "")):
                cimg = Path(tmp) / f"ntos-configq-{kind}.img"
                with_cmdline(IMG, "disktest=configq" + extra_cmd, cimg)
                SNAPSHOT = "off"
                try:
                    t1, e1 = boot(kind, cimg, 2, a.timeout or 100, tmp, lambda t: "configq write" in t or "PANIC" in t, a.verbose, "configq1")
                    errs, tree, finfo = fatcheck.check(cimg.read_bytes(), strict=False)          # the image as the power cut left it
                    t2, e2 = boot(kind, cimg, 2, a.timeout or 150, tmp, lambda t: "configq verify" in t or "PANIC" in t, a.verbose, "configq2", stall=60)
                finally:
                    SNAPSHOT = "on"
                m = re.search(r"configq write ok pending=(\d+)", t1)
                v = re.search(r"configq verify ok restored=(\d+)", t2)
                ok = bool(m) and bool(v) and not errs and (kind != "bios-floppy" or int(m.group(1)) > 0)
                info = (f"12 /config files queued ({m.group(1) if m else '?'} still pending when the power was cut), image fatcheck clean; "
                        f"boot 2 restored {v.group(1) if v else '?'} of them, each complete") if ok else                        f"write: {m.group(0) if m else 'no result'} | verify: {v.group(0) if v else 'no result'} | fatcheck: {errs[:2]}"
                report(f"config queue power cut {kind}", ok, info, t1 + t2, e1 + e2)
        if want("config"):                       # /config written through to the boot medium and restored by the next boot
            import fatcheck
            for kind in DISK_KINDS + ("bios-floppy",):                      # the floppy: FDC driver, one revolution per sector write
                cimg = Path(tmp) / f"ntos-config-{kind}.img"
                with_cmdline(IMG, "disktest=config", cimg)
                SNAPSHOT = "off"
                try:
                    t1, e1 = boot(kind, cimg, 2, a.timeout or (180 if kind.startswith("uefi") else 100), tmp, lambda t: "config write" in t or "PANIC" in t, a.verbose, "config1")
                    errs, tree, finfo = fatcheck.check(cimg.read_bytes(), strict=True)          # the image as boot 1 left it
                    t2, e2 = boot(kind, cimg, 2, a.timeout or (180 if kind.startswith("uefi") else 100), tmp, lambda t: "config verify" in t or "PANIC" in t, a.verbose, "config2")
                finally:
                    SNAPSHOT = "on"
                disk_ok = (not errs and tree.get("CONFIG/keyboard.conf") == b"fr\n" and tree.get("CONFIG/sub/x.txt") == b"x"
                           and tree.get("CONFIG/new.txt") == b"renamed" and "CONFIG/old.txt" not in tree and "CONFIG/tmp.txt" not in tree
                           and tree.get("CONFIG/claude.conf") == b"key=SECRET\n" and not any(p.endswith(".NEW") for p in tree))
                ok = "NTOS: config write ok" in t1 and "NTOS: config verify ok" in t2 and disk_ok
                info = ("boot 1 saved /config (rewrite, subdir, rename, delete, claude.conf); the image holds exactly that "
                        "(fatcheck clean); boot 2 restored it before init and persist status is OK")
                if not ok:
                    info = f"write: {([l for l in t1.splitlines() if 'config' in l] or ['none'])[-1]} | verify: {([l for l in t2.splitlines() if 'config' in l] or ['none'])[-1]} | disk ok={disk_ok} errs={errs[:2]} files={sorted(p for p in tree if p.startswith('CONFIG'))}"
                report(f"config persist {kind}", ok, info, t1 + t2, e1 + e2)
        if want("shell"):
            shell_img = Path(tmp) / "ntos-console.img"
            with_cmdline(IMG, "console=1", shell_img)
            for kind, source in (("bios-floppy", "bios"), ("uefi", "uefi")):
                if a.smp and a.smp != 4:
                    continue
                text, err = boot(kind, shell_img, 4, a.timeout or (180 if kind == "uefi" else 120), tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or t.count("ntos-kbd-test") >= 2 and "ntos 0." in t,
                                 a.verbose, f"shell-{kind}", script=(r"ntos:/> ", lambda m: m.type(SHELL_KEYS)))
                ok, info = check_shell(text)
                if ok and ("FAIL" in text or "PANIC" in text):
                    ok, info = False, "error line in serial output"
                report(f"shell {kind} smp=4", ok, info, text, err)
        if want("dmesg"):                        # SYS_KLOG_READ through the shell: `dmesg` prints the boot log, `dmesg > file` saves it (checked in the saved image)
            for kind in ("bios-hdd", "uefi-sata"):
                import fatcheck
                dm_img = Path(tmp) / "ntos-dmesg.img"
                with_cmdline(IMG, "console=1", dm_img)
                def dm_keys(m):
                    m.type("dmesg\n")                                           # to the console: every boot line shows up a second time on the serial log
                    time.sleep(3.0)
                    m.type("dmesg > /config/dm.txt\n")
                    time.sleep(2.0)
                    m.type("dmesg\n")                                           # a second console run, then a second saved copy
                    time.sleep(3.0)
                    m.type("dmesg > /config/dm2.txt\n")
                    time.sleep(8.0)                                            # the /config save to the disk is debounced
                SNAPSHOT = "off"
                try:
                    text, err = boot(kind, dm_img, 2, a.timeout or (180 if kind.startswith("uefi") else 120), tmp, lambda t: "FAIL" in t or "PANIC" in t or t.count("ntos:/> ") >= 5, a.verbose, "dmesg",
                                     script=(r"ntos:/> ", dm_keys), cpu="max")
                    time.sleep(2.0)
                finally:
                    SNAPSHOT = "on"
                errs, tree, _ = fatcheck.check(dm_img.read_bytes(), strict=False)
                saved = next((v for k, v in tree.items() if k.upper().replace(chr(92), "/") == "CONFIG/DM.TXT"), b"").decode("latin-1")
                miss = []
                if text.count("NTOS: acpi ok") < 2: miss.append("dmesg printed nothing to the console")
                for what, marker in (("loader line", "NTOS stage2: long mode" if kind == "bios-hdd" else "NTOS UEFI loader"), ("first kernel line", "NTOS: kernel ok"), ("late boot line", "NTOS: utest ok")):
                    if marker not in saved: miss.append(f"the saved log lacks the {what}")
                if len(saved) < 1500: miss.append(f"saved log only {len(saved)} bytes")
                saved2 = next((v for k, v in tree.items() if k.upper().replace(chr(92), "/") == "CONFIG/DM2.TXT"), b"")
                if not saved2 or len(saved2) - len(saved) > len(saved) // 2:        # a user program's console output must not be recorded: the log may grow by a few kernel lines only
                    miss.append(f"dmesg doubles the log: {len(saved)} bytes after one console run, {len(saved2)} after two")
                if errs: miss.append(f"fatcheck {errs[:2]}")
                report(f"dmesg (SYS_KLOG_READ) {kind}", not miss and "PANIC" not in text, f"dmesg printed the boot log to the console; `dmesg > /config/dm.txt` saved {len(saved)} bytes, from the loader's first line to the last boot marker; a second console run grew the log by only {len(saved2) - len(saved)} bytes; fatcheck clean" if not miss else "; ".join(miss), text, err)
        if want("failwrite"):                    # one block write fails while the write-behind queue saves /config: the next `sync` says so, the file is on the disk anyway, fatcheck clean
            import fatcheck
            fw_img = Path(tmp) / "ntos-failwrite.img"
            with_cmdline(IMG, "console=1 failinject", fw_img)
            def fw_keys(m):
                time.sleep(1.0)
                m.type("sync\n")                                                # nothing pending: ok
                time.sleep(2.0)
                m.type("echo 1 > /dev/failwrite\n")                             # the next block write fails, once
                time.sleep(1.0)
                m.type("echo inject-me-1234 > /config/inj.txt\n")               # saved in the background: its first disk write fails
                time.sleep(5.0)
                m.type("sync\n")                                                # reports the error
                time.sleep(4.0)
                m.type("sync\n")                                                # and only once
                time.sleep(3.0)
            SNAPSHOT = "off"
            try:
                text, err = boot("bios-hdd", fw_img, 2, a.timeout or 120, tmp, lambda t: "PANIC" in t or t.count("sync: ok") >= 2 and "sync: error" in t, a.verbose, "failwrite",
                                 script=(r"ntos:/> ", fw_keys), cpu="max")
                time.sleep(8.0)                                                 # the retried save and the clean mark reach the disk
            finally:
                SNAPSHOT = "on"
            errs, tree, _ = fatcheck.check(fw_img.read_bytes(), strict=False)
            got = next((v for k, v in tree.items() if k.upper().replace(chr(92), "/") == "CONFIG/INJ.TXT"), None)
            miss = []
            if "injected write failure" not in text: miss.append("the injected failure never fired")
            if "sync: error" not in text: miss.append("sync did not report the failed save")
            if text.count("sync: ok") < 2: miss.append("sync did not come back ok (first, and after the error)")
            elif "sync: error" in text and text.index("sync: error") < text.index("sync: ok"): miss.append("the first sync (nothing pending) was not ok")
            if got is None or b"inject-me-1234" not in got: miss.append("/config/inj.txt is not on the disk: the failed save was lost")
            if errs: miss.append(f"fatcheck {errs[:2]}")
            report("failure injection: write-behind save + sync", not miss and "PANIC" not in text, "one disk write failed under the /config save; the next sync printed the error, the one after was ok, the file was saved by the retry, fatcheck clean" if not miss else "; ".join(miss), text, err)
        if want("fsck"):                        # SYS_FSCK / shell `fsck`: the boot disk is checked read-only (clean), a name that is not a FAT volume is refused, and the image is not changed by the check
            fk_img = Path(tmp) / "ntos-fsck.img"
            with_cmdline(IMG, "console=1 failinject", fk_img)
            def fk_keys(m):
                time.sleep(1.0)
                m.type("sync\n")
                time.sleep(2.0)
                m.type("fsck /disk\n")
                time.sleep(3.0)
                m.type("fsck /nosuch\n")
                time.sleep(2.0)
                m.type("fsck /ram\n")
                time.sleep(2.0)
                m.type("echo 1 > /dev/failread\n")                              # the next block read fails: the check says it could not finish (no hang, no write)
                m.type("fsck /disk\n")
                time.sleep(3.0)
                m.type("fsck /disk\n")                                          # and works again
                time.sleep(3.0)
            text, err = boot("bios-hdd", fk_img, 2, a.timeout or 120, tmp, lambda t: "PANIC" in t or t.count("is not a mounted FAT volume") >= 2 and t.count("fsck: clean") >= 2, a.verbose, "fsck",
                             script=(r"ntos:/> ", fk_keys), cpu="max")
            miss = []
            if "fsck /disk: FAT" not in text: miss.append("no result line for /disk")
            if "fsck: clean" not in text: miss.append("the boot disk was not reported clean")
            if text.count("is not a mounted FAT volume") < 2: miss.append("a name that is not a FAT volume was not refused")
            if "NTOS: fsck /disk:" not in text: miss.append("the kernel did not log the check")
            if "injected read failure" not in text or "the check could not finish" not in text: miss.append("a failing read did not make the check say it could not finish")
            if text.count("fsck: clean") < 2: miss.append("the check after the failed one was not clean")
            report("fsck (SYS_FSCK, read only)", not miss and "PANIC" not in text, "fsck /disk printed the counters and `fsck: clean`; /nosuch and the RAM drive were refused; a failing read made it report that it could not finish, and the next check was clean" if not miss else "; ".join(miss), text, err)
        if want("usbfail"):                     # one write to a USB stick (BOT and UAS) fails: `sync` reports it, the next sync is ok, a failed file write is reported to the shell, the FAT stays clean
            import fatcheck, mkfat
            for kind, dev in (("usb-storage", ["-device", "usb-storage,bus=sx.0,drive=sc,id=ub"]),
                              ("uas", ["-device", "usb-uas,bus=sx.0,id=ub", "-device", "scsi-hd,bus=ub.0,scsi-id=0,lun=0,drive=sc"])):
                uf_stick = Path(tmp) / f"usbfail-{kind}-stick.img"
                uf_stick.write_bytes(mkfat.make({"HELLO.TXT": b"hello-from-stick"}, fat=16, sectors=16384, label="FAILSTICK"))
                uf_img = Path(tmp) / f"ntos-usbfail-{kind}.img"
                with_cmdline(IMG, "console=1 failinject", uf_img)
                def uf_keys(m):
                    time.sleep(4.0)                                                 # the stick is mounted at /usb
                    m.type("echo before > /usb/a.txt\n")
                    time.sleep(1.0)
                    m.type("sync\n")
                    time.sleep(2.0)
                    m.type("echo during > /usb/b.txt\n")                            # leaves the volume marked dirty: the clean mark is written by sync
                    m.type("echo 1 usb > /dev/failwrite\n")                         # the next write to a usb* disk fails
                    time.sleep(1.0)
                    m.type("sync\n")                                                # the clean mark is that write: sync says so
                    time.sleep(3.0)
                    m.type("sync\n")                                                # and the second one works
                    time.sleep(2.0)
                    m.type("echo 1 usb > /dev/failwrite\n")
                    m.type("echo lost-or-whole > /usb/d.txt\n")                     # a file write fails directly
                    time.sleep(2.0)
                    m.type("echo after > /usb/c.txt\n")
                    time.sleep(1.0)
                    m.type("sync\n")
                    time.sleep(3.0)
                    m.type("echo 1 usb > /dev/failread\n")                          # a read from the stick fails during the check
                    m.type("fsck /usb\n")
                    time.sleep(3.0)
                    m.type("echo usbfail-done\n")
                    time.sleep(1.0)
                SNAPSHOT = "off"
                try:
                    text, err = boot("bios-hdd", uf_img, 2, a.timeout or 120, tmp, lambda t: "PANIC" in t or "usbfail-done" in t.replace("echo usbfail-done", ""), a.verbose, f"usbfail-{kind}",
                                     script=(r"ntos:/> ", uf_keys), cpu="max",
                                     extra=["-device", "qemu-xhci,id=sx", "-drive", f"if=none,id=sc,format=raw,file={uf_stick},snapshot=off"] + dev)
                    time.sleep(1.0)
                finally:
                    SNAPSHOT = "on"
                errs, tree, _ = fatcheck.check(uf_stick.read_bytes(), strict=False)
                def tg(name): return next((v for k, v in tree.items() if k.upper().replace(chr(92), "/").strip("/") == name), None)
                miss = []
                if text.count("injected write failure on usb") < 2: miss.append(f"the injected failure fired {text.count('injected write failure on usb')} times, wanted 2")
                if "sync: error" not in text: miss.append("sync did not report the failed write")
                elif text.count("sync: ok", text.index("sync: error")) < 2: miss.append("the syncs after the error were not ok")
                if "injected read failure on usb" not in text or "the check could not finish" not in text: miss.append("fsck /usb did not report the failed read")
                if tg("HELLO.TXT") != b"hello-from-stick": miss.append("HELLO.TXT damaged")
                if tg("A.TXT") != b"before" + bytes([10]): miss.append("A.TXT lost")
                if tg("C.TXT") != b"after" + bytes([10]): miss.append("C.TXT (written after the failures) is not on the stick")
                if tg("D.TXT") not in (None, b"", b"lost-or-whole" + bytes([10])): miss.append("D.TXT is half written")
                if errs: miss.append(f"fatcheck {errs[:2]}")
                report(f"usb write failure: sync + FAT ({kind})", not miss and "PANIC" not in text, f"one write to the {kind} stick failed under a pending clean mark (sync said error, the next was ok) and one under a file write; A and C are on the stick, D whole or absent, fatcheck clean" if not miss else "; ".join(miss), text, err)
        if want("shellnet"):
            sn_img = Path(tmp) / "ntos-shellnet.img"
            with_cmdline(IMG, "console=1", sn_img)
            text, err = boot("bios-floppy", sn_img, 2, a.timeout or 120, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or "configured (DHCP)" in t,
                             a.verbose, "shellnet", script=(r"ntos:/> ", lambda m: m.type(NET_KEYS)), cpu="max")
            ok, info = check_shellnet(text)
            report("shell net (ping, ifconfig)", ok, info, text, err)
        if want("netcfg"):
            nc_img = Path(tmp) / "ntos-netcfg.img"
            with_cmdline(IMG, "console=1", nc_img)
            text, err = boot("bios-floppy", nc_img, 2, a.timeout or 120, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or (
                                 "DHCP started" in t and "configured (DHCP)" in t[t.find("DHCP started"):]),
                             a.verbose, "netcfg", script=(r"ntos:/> ", netcfg_script), cpu="max")
            ok, info = check_netcfg(text)
            report("net config (static, dhcp)", ok, info, text, err)
        if want("sysconf"):                      # SYS_INPUT_CONFIG / SYS_RTC_SET from the shell, boot-time internet time
            sc_img = Path(tmp) / "ntos-sysconf.img"
            with_cmdline(IMG, "console=1", sc_img)

            def sc_script(m):
                time.sleep(1.0)
                m.type("mouse speed 7 left on natural on\ndate set 2030-01-02 03:04\ndate -u\ndevices\nmouse speed 11\n")
            text, err = boot("bios-floppy", sc_img, 2, a.timeout or 150, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or "speed must be" in t,
                             a.verbose, "sysconf", script=(r"NTOS: timesync: (ok|failed|no network)", sc_script), cpu="max",
                             extra=["-device", "qemu-xhci,id=xhci", "-device", "usb-tablet,bus=xhci.0"])
            ok = ("NTOS: input: mouse speed=7 accel=1 left-handed=1 natural-scroll=1" in text
                  and "NTOS: time: clock set to 2030-01-02 03:04:00 UTC" in text
                  and re.search(r"^2030-01-02 03:04:0\d UTC", text, re.M) is not None and "mouse: speed must be 1..10" in text
                  and re.search(r"8086:100e  class 02\.00\.00  Intel Ethernet controller  \[e1000\]", text) is not None
                  and re.search(r"^  fd0  disk  1\.4 MB", text, re.M) is not None
                  and re.search(r"usb port \d+  0627:0001  QEMU USB input device  .*\[hid\]", text) is not None)
            sync = re.search(r"NTOS: timesync: (.*)", text)
            info = ("mouse speed 7 + left-handed + natural scrolling applied; hardware clock set to 2030-01-02 03:04 and read back; "
                    f"speed 11 refused; devices lists the e1000 NIC, the USB tablet and fd0; boot internet time: {sync.group(1) if sync else 'no line'}") if ok else \
                   f"log: {[l for l in text.splitlines() if 'input:' in l or 'time' in l or 'mouse' in l][-6:]}"
            report("sysconf (mouse, clock, internet time)", ok, info, text, err)
        if want("theme"):                        # Settings > Appearance saved in /config/desktop.conf: applied at boot
            th_img = Path(tmp) / "ntos-theme.img"
            # time.conf as saved before summer time existed (no dst=): Paris gets the EU rule
            # picture wallpaper: /etc/wallpaper.bin is RAM, so the desktop has imgview make it again from picture=
            bw, bh = 64, 32
            bmp = bytearray(b"BM" + struct.pack("<IHHIIiiHHIIiiII", 54 + bw * bh * 3, 0, 0, 54, 40, bw, bh, 1, 24, 0,
                                                bw * bh * 3, 0, 0, 0, 0))
            for y in range(bh):
                bmp += bytes((0, 0, 255)) * (bw // 2) + bytes((255, 0, 0)) * (bw // 2)
            with_cmdline(IMG, "", th_img, {"CONFIG/desktop.conf": b"theme=dark\naccent=teal\nwallpaper=4\npicture=/config/wall.bmp\n",
                                           "CONFIG/time.conf": b"tz=60\nntp=0\n", "CONFIG/wall.bmp": bytes(bmp)})
            # then PrtSc: the desktop saves the screen as a PNG in /pictures
            text, err = boot("bios-floppy", th_img, 2, a.timeout or 120, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or "NTOS: screenshot" in t, a.verbose, "theme",
                             script=(r"NTOS: desktop: picture wallpaper", lambda m: m.cmd("sendkey print", 0.5)))
            shot = re.search(r"NTOS: screenshot /pictures/screenshot-\d{4}-\d\d-\d\d-\d{6}\.png (\d+)x(\d+) (\d+) bytes", text)
            ok = (shot is not None and 1000 < int(shot.group(3)) < int(shot.group(1)) * int(shot.group(2))
                  and "NTOS: desktop: theme dark accent=teal wallpaper=Picture" in text
                  and "NTOS: wallpaper /config/wall.bmp: ok" in text and "NTOS: desktop: picture wallpaper 64x32" in text
                  and "NTOS: time: zone UTC+1:00, summer time EU, hardware clock in UTC" in text)
            line = re.search(r"NTOS: desktop: theme.*", text)
            zone = re.search(r"NTOS: time: zone.*", text)
            pic = re.search(r"NTOS: (desktop: picture wallpaper|wallpaper /config).*", text)
            report("desktop.conf + time.conf at boot (theme, accent, picture wallpaper, summer time) + PrtSc screenshot", ok,
                   f"{line.group(0) if line else 'no theme line'} | {pic.group(0) if pic else 'no picture line'} | "
                   f"{shot.group(0)[6:] if shot else 'no screenshot line'} | "
                   f"{zone.group(0) if zone else 'no zone line'}", text, err)
        if want("lock"):                         # Settings > Lock screen: lock.conf (salt + hash) and atstart=1: locked at boot
            lk_img = Path(tmp) / "ntos-lock.img"
            salt = "00112233445566778899aabbccddeeff"
            d = bytes(32)
            for _ in range(20000):                # lib/pwhash.c: SHA-256 over (previous, salt, password), 20000 times
                d = hashlib.sha256(d + salt.encode() + b"fox").digest()
            with_cmdline(IMG, "", lk_img, {"CONFIG/lock.conf": f"salt={salt}\nhash={d.hex()}\natstart=1\nidle=5\n".encode()})

            def unlock(m):
                time.sleep(1.0)
                for k in ("z", "ret"):            # wrong first
                    m.cmd("sendkey " + k, 0.3)
                time.sleep(2.0)
                for k in ("f", "o", "x", "ret"):
                    m.cmd("sendkey " + k, 0.3)
            text, err = boot("bios-floppy", lk_img, 2, a.timeout or 120, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or "NTOS: desktop: locked after idle" in t, a.verbose, "lock",
                             script=(r"NTOS: desktop: locked at start", unlock))
            ok = ("NTOS: desktop: locked at start" in text and "NTOS: desktop: wrong password" in text
                  and "NTOS: desktop: unlocked" in text and text.index("wrong password") < text.index("unlocked")
                  and "NTOS: desktop: lock after 5 s idle" in text and "NTOS: desktop: locked after idle" in text
                  and text.index("unlocked") < text.index("locked after idle"))
            report("lock screen at start (wrong password refused, right one unlocks) + idle lock", ok,
                   "locked at start; 'z' refused; 'fox' unlocked; locked again after 5 s idle" if ok else
                   f"log: {[l for l in text.splitlines() if 'desktop' in l][-5:]}", text, err)
        if want("addons"):                       # add-on package on the boot disk + /config/addons.conf: installed at start, Snake from the start menu
            subprocess.run([sys.executable, str(ROOT / "build.py"), "addons"], check=True, capture_output=True)
            npk = (ROOT / "build" / "addons" / "GAMES.NPK").read_bytes()
            ad_img = Path(tmp) / "ntos-addons.img"
            with_cmdline(IMG, "", ad_img, {"ADDONS/GAMES.NPK": npk, "CONFIG/addons.conf": b"games=/disk/ADDONS/GAMES.NPK\n"})

            def play(m):
                time.sleep(1.5)
                m.move_abs(34, 742)                                      # start button
                time.sleep(0.3)
                m.click()
                time.sleep(1.0)
                for k in ("up", "up", "up", "up", "up", "ret"):         # Shut Down, About NTOS, Blocks, Solitaire, Snake (add-on apps)
                    m.cmd("sendkey " + k, 0.4)
                time.sleep(2.5)
                m.cmd("sendkey up", 0.3)                                 # go: straight up into the wall
                time.sleep(3.0)
                m.cmd("sendkey alt-print", 0.5)                          # Alt+PrtSc: only the Snake window
            text, err = boot("bios-floppy", ad_img, 2, a.timeout or 150, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or "NTOS: screenshot" in t, a.verbose, "addons",
                             script=("NTOS: addons: at start: 1 installed", play))
            shot = re.search(r"NTOS: screenshot \S+ (\d+)x(\d+) \d+ bytes", text)
            ok = ("NTOS: addons: games installed at start, version 1.1" in text and "NTOS: desktop: started add-on app /addons/games/bin/snake" in text
                  and "NTOS: snake: started" in text and "NTOS: snake: game over" in text
                  and shot is not None and 400 < int(shot.group(1)) < 1024 and 300 < int(shot.group(2)) < 768)
            report("add-ons (installed at start from /disk/ADDONS, Snake from the start menu) + Alt+PrtSc", ok,
                   f"GAMES.NPK {len(npk)} bytes; installed at start; Snake started from the start menu and played; Alt+PrtSc {shot.group(1)}x{shot.group(2)}" if ok else
                   f"log: {[l for l in text.splitlines() if 'addons' in l or 'snake' in l or 'add-on' in l][-6:]}", text, err)
        if want("homeui"):                       # Settings > Storage > "Save my files": storage.conf home=1 reaches the kernel
            def tick(m):
                time.sleep(1.5)
                m.move_abs(34, 742)                                      # start button
                time.sleep(0.3)
                m.click()
                time.sleep(1.0)
                m.move_abs(94, 402)                                      # "Settings"
                m.click()
                time.sleep(2.5)
                for _ in range(7):                                       # Appearance ... Display > Storage
                    m.cmd("sendkey down", 0.3)
                time.sleep(1.0)
                m.move_abs(256, 454)                                     # the "Save my files" box (first window: top left)
                time.sleep(0.3)
                m.click()
            text, err = boot("bios-floppy", IMG, 2, a.timeout or 120, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or "NTOS: persist: /home saving is on" in t, a.verbose, "homeui",
                             script=("NTOS: desktop ok", tick))
            ok = "NTOS: settings: saving /home on" in text and "NTOS: persist: /home saving is on" in text
            report("Settings > Storage > Save my files (storage.conf reaches the kernel)", ok,
                   "box ticked; /config/storage.conf home=1; kernel: /home saving is on" if ok else
                   f"log: {[l for l in text.splitlines() if 'home' in l or 'settings' in l][-5:]}", text, err)
        if want("micui"):                        # Settings > Sound > Test microphone: records 3 s from micsim through SYS_AUDIO_CAPTURE/READ
            mimg = Path(tmp) / "ntos-micui.img"
            with_cmdline(IMG, "micsim", mimg)
            def mic(m):
                time.sleep(1.5)
                m.move_abs(34, 742)                                      # start button
                time.sleep(0.3)
                m.click()
                time.sleep(1.0)
                m.move_abs(94, 402)                                      # "Settings"
                m.click()
                time.sleep(2.5)
                for _ in range(5):                                       # Appearance ... Network > Sound
                    m.cmd("sendkey down", 0.3)
                time.sleep(1.0)
                m.move_abs(305, 405)                                     # "Test microphone" (first window: client at 41,69)
                time.sleep(0.3)
                m.click()
            text, err = boot("bios-floppy", mimg, 2, a.timeout or 120, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or "NTOS: settings: mic test recorded" in t, a.verbose, "micui",
                             script=("NTOS: desktop ok", mic), cpu="max",
                             extra=["-audiodev", "none,id=snd0,in.frequency=48000,out.frequency=48000"] + AUDIO_CARDS["hda-duplex"])
            mm = re.search(r"NTOS: settings: mic test recorded (\d+) frames, peak (\d+)", text)
            ok = mm is not None and 129600 <= int(mm.group(1)) <= 144000 and int(mm.group(2)) > 10000
            report("Settings > Sound > Test microphone (micsim)", ok,
                   f"recorded {mm.group(1)} frames, peak {mm.group(2)}" if ok else
                   f"log: {[l for l in text.splitlines() if 'mic' in l or 'settings' in l or 'audio' in l][-5:]}", text, err)
        if want("paint"):                        # Paint from the start menu: draw with the mouse, Ctrl+S + Enter saves /home/picture.png
            def draw(m):
                time.sleep(1.5)
                m.move_abs(34, 742)                                      # start button
                time.sleep(0.3)
                m.click()
                time.sleep(1.0)
                for k in ("up", "up", "up", "up", "up", "ret"):         # Shut Down, About NTOS, Video Player, Claude, Paint
                    m.cmd("sendkey " + k, 0.4)
                time.sleep(3.0)
                m.move_abs(220, 300)
                time.sleep(0.3)
                m.cmd("mouse_button 1", 0.3)
                for x in range(240, 441, 40):
                    m.move_abs(x, 300 + (x - 220) // 4)
                    time.sleep(0.15)
                m.cmd("mouse_button 0", 0.5)
                m.cmd("sendkey ctrl-s", 1.5)                             # untitled: the Save As dialog, "picture.png" in /home
                m.cmd("sendkey ret", 1.0)
            text, err = boot("bios-floppy", IMG, 2, a.timeout or 120, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or "NTOS: paint: saved" in t, a.verbose, "paint",
                             script=("NTOS: desktop ok", draw))
            ok = "NTOS: paint: started" in text and "NTOS: paint: saved picture.png 640x400" in text
            report("Paint (start menu, draw with the mouse, save PNG)", ok,
                   "started from the start menu; drew a line; saved /home/picture.png 640x400" if ok else
                   f"log: {[l for l in text.splitlines() if 'paint' in l or 'desktop' in l][-5:]}", text, err)
        if want("display"):                      # loaders: EDID preferred mode, res=WxH override, 1920x1200 cap keeping the aspect
            global VGA
            cases = [("bios-floppy", "VGA,edid=on,xres=1600,yres=900", None, (1600, 900), "EDID 1600x900"),
                     ("bios-floppy", "VGA,edid=on,xres=1600,yres=900", "res=1280x1024", (1280, 1024), "res= beats EDID"),
                     ("bios-floppy", "VGA,edid=on,xres=2560,yres=1440", None, (1920, 1080), "EDID 2560x1440 -> capped, same aspect"),
                     ("uefi", "VGA,edid=on,xres=1600,yres=900", "res=1280x1024", (1280, 1024), "res= on UEFI"),
                     ("uefi", "VGA,edid=on,xres=1600,yres=900", None, None, "EDID on UEFI (if the firmware exposes it)")]
            saved_vga = VGA
            try:
                for kind, vga, cmd, want_wh, what in cases:
                    VGA = vga
                    dimg = IMG
                    if cmd:
                        dimg = Path(tmp) / f"ntos-disp-{cmd[4:]}.img"
                        with_cmdline(IMG, cmd, dimg)
                    text, err = boot(kind, dimg, 1, a.timeout or (180 if kind == "uefi" else 90), tmp,
                                     lambda t: "desktop ok" in t or "PANIC" in t, a.verbose, f"display-{kind}")
                    m = re.search(r"kernel ok source=\w+ fb=(\d+)x(\d+)", text)
                    got = (int(m.group(1)), int(m.group(2))) if m else None
                    if want_wh is None:                  # informational: OVMF may not publish EDID to the loader
                        ok = got in ((1600, 900), (1024, 768))
                        info = f"{what}: {got[0]}x{got[1]}" if got else "no kernel-ok line"
                    else:
                        ok = got == want_wh and "desktop ok" in text
                        info = f"{what}: {got[0]}x{got[1]}, desktop up" if ok else f"{what}: wanted {want_wh}, got {got}"
                    report(f"display {kind} {what}", ok, info, text, err)
                # live switch after boot (bochs DISPI driver): the device mode really changes, the desktop follows
                for kind, vga, dname in (("bios-floppy", "VGA,edid=off", "bochs-dispi"), ("uefi", "VGA,edid=off", "bochs-dispi"),
                                         ("bios-floppy", "vmware-svga", "vmware-svga"), ("uefi", "vmware-svga", "vmware-svga"),
                                         ("bios-floppy", "virtio-vga,edid=off", "virtio-gpu"), ("uefi", "virtio-vga,edid=off", "virtio-gpu")):
                    VGA = vga
                    limg = Path(tmp) / "ntos-mode.img"
                    with_cmdline(IMG, "mode=1280x720", limg)
                    shot = Path(tmp) / f"mode-{kind}-{dname}.ppm"
                    shot2 = Path(tmp) / f"mode-{kind}-{dname}-ptr.ppm"

                    def live(m, shot=shot, shot2=shot2):
                        time.sleep(2.0)
                        m.screendump(str(shot))
                        m.move_abs(1270, 710, 1280, 720)           # absolute pointer (vmmouse), then relative (PS/2): both
                        m.move(2000, 2000)                         # must reach the new bottom-right corner, past 1024x768
                        time.sleep(1.0)
                        m.screendump(str(shot2))
                        if a.verbose:
                            shutil.copy(shot2, Path("build") / shot2.name)
                    text, err = boot(kind, limg, 1, a.timeout or (180 if kind == "uefi" else 90), tmp,
                                     lambda t: "desktop: display" in t or "PANIC" in t, a.verbose, f"mode-{kind}-{dname}",
                                     script=(r"desktop: display", live))
                    ptr = False                                    # the cursor moved into the area only the new mode has
                    if shot.exists() and shot2.exists():
                        p1, p2 = shot.read_bytes(), shot2.read_bytes()
                        if len(p1) == len(p2) >= 1280 * 720 * 3:
                            off = len(p1) - 1280 * 720 * 3
                            ptr = any(p1[off + (y * 1280 + x) * 3:off + (y * 1280 + x) * 3 + 3] !=
                                      p2[off + (y * 1280 + x) * 3:off + (y * 1280 + x) * 3 + 3]
                                      for y in range(600, 720) for x in range(1150, 1280))
                    dims = None
                    if shot.exists():
                        hdr = shot.read_bytes()[:32].split()
                        if len(hdr) >= 3 and hdr[0] == b"P6":
                            dims = (int(hdr[1]), int(hdr[2]))
                    ok = (f"NTOS: display: 1280x720 ({dname})" in text and "desktop: display 1280x720 set" in text
                          and dims == (1280, 720) and ptr)
                    report(f"display live mode {kind} {dname}", ok,
                           f"booted 1024x768, switched live to 1280x720 ({dname}): device mode 1280x720, desktop resized, "
                           "pointer reaches the new corner"
                           if ok else f"switch failed: screen {dims}, pointer in new area {ptr}, log: {[l for l in text.splitlines() if 'display' in l][-3:]}",
                           text, err)
            finally:
                VGA = saved_vga
        if want("netboot"):                      # boot 1 saves /config/network.conf from the shell; boot 2: init applies it at once
            nb_img = Path(tmp) / "ntos-netboot.img"
            with_cmdline(IMG, "console=1", nb_img)
            SNAPSHOT = "off"
            try:
                t1, e1 = boot("bios-hdd", nb_img, 2, a.timeout or 120, tmp,
                              lambda t: "FAIL" in t or "PANIC" in t or t.count("ntos:/> ") >= 3, a.verbose, "netboot1",
                              script=(r"ntos:/> ", lambda m: m.type("echo static 10.0.2.77/24 10.0.2.2 10.0.2.3 > /config/network.conf\n"
                                                                    "echo 30 > /config/sound.conf\n")), cpu="max")
                t2, e2 = boot("bios-hdd", nb_img, 2, a.timeout or 120, tmp,
                              lambda t: "FAIL" in t or "PANIC" in t or re.search(r"^NTOS: ping .* sent=1", t, re.M),
                              a.verbose, "netboot2", script=(r"ntos:/> ", lambda m: (time.sleep(1.0), m.type("ifconfig\nping -c 1 10.0.2.2\n"))), cpu="max")
            finally:
                SNAPSHOT = "on"
            ok = bool(re.search(r"configured \(static\)", t2) and re.search(r"^\s+ip\s+10\.0\.2\.77$", t2, re.M)
                      and re.search(r"^NTOS: ping 10\.0\.2\.2 sent=1 received=1$", t2, re.M) and "bad /config/network.conf" not in t2
                      and "net: config static" in t2)
            report("net config from /config at boot", ok,
                   "boot 1 saved network.conf + sound.conf; boot 2: init applied the static 10.0.2.77, ping 1/1 from it"
                   if ok else "the saved static address was not used on the next boot", t1 + t2, e1 + e2)
        NL = chr(10)
        if want("claudekey"):                       # typing the API key at claude's prompt must not echo it to serial/screen
            ck_img = Path(tmp) / "ntos-claudekey.img"
            with_cmdline(IMG, "console=1", ck_img)
            secret = "zzsecretkey42"

            def ck_script(m):
                m.type("claude" + NL)
                time.sleep(4)
                m.type(secret + NL)
                time.sleep(3)
            text, err = boot("bios-floppy", ck_img, 2, a.timeout or 120, tmp, lambda t: "FAIL" in t or "PANIC" in t,
                             a.verbose, "claudekey", script=(r"ntos:/> ", ck_script), cpu="max")
            if "Paste your Anthropic API key" not in text:
                ok, info = False, "the key prompt never appeared"
            elif secret in text:
                ok, info = False, "the typed key was echoed to the serial output"
            elif "*" * len(secret) not in text:
                ok, info = False, "no masked echo (%d x '*') seen" % len(secret)
            else:
                ok, info = True, "key typed at the prompt shows as %d '*' on serial, never in clear" % len(secret)
            report("claude key prompt does not echo", ok, info, text, err)
        if want("fetch"):
            host = HttpHost(tmp)
            try:
                fimg = Path(tmp) / "ntos-fetch.img"
                with_cmdline(IMG, f"nettest=http://10.0.2.2:{host.port}/file", fimg)
                for kind, source in (("bios-floppy", "bios"), ("uefi", "uefi")):
                    text, err = boot(kind, fimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or "NTOS: fetch" in t,
                                     a.verbose, f"fetch-{kind}", cpu="max")
                    ok, info = check_fetch(text, 200, len(host.data), zlib.crc32(host.data))
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"fetch http {kind} smp=2", ok, info, text, err)
            finally:
                host.close()
        if want("claude"):
            mock = MockClaude()
            try:
                cimg = Path(tmp) / "ntos-claude.img"
                with_cmdline(IMG, f"claudetest=http://10.0.2.2:{mock.port}", cimg)
                for kind in ("bios-floppy", "uefi"):
                    del mock.errors[:]
                    del mock.requests[:]
                    text, err = boot(kind, cimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or "NTOS: claude ok" in t,
                                     a.verbose, f"claude-{kind}", cpu="max")
                    ok, info = check_claude(text, mock)
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"claude mock api {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()
        if want("claudegui"):
            mock = MockClaude()
            try:
                gimg = Path(tmp) / "ntos-claudegui.img"
                with_cmdline(IMG, f"claudegui=http://10.0.2.2:{mock.port}", gimg)
                for kind in ("bios-floppy", "uefi"):
                    del mock.errors[:]
                    del mock.requests[:]
                    shot = ROOT / "build" / "qemu" / f"claude-gui-{kind}.ppm"

                    def drive(m, shot=shot):
                        time.sleep(2.5)                                   # the window is up and painted
                        m.type("read the version file")
                        m.type("\n")
                        for _ in range(60):                               # until the second reply has been drawn
                            time.sleep(0.5)
                            if len(mock.requests) >= 2:
                                break
                        time.sleep(2.0)
                        m.screendump(shot)
                    text, err = boot(kind, gimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or "NTOS: claude-gui ok" in t,
                                     a.verbose, f"claudegui-{kind}", script=(r'window created: id=\d+ title="Claude"', drive), cpu="max")
                    ok, info = check_claude_gui(text, mock)
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"claude gui {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()


        if want("browser"):
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browser.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/index.html", bimg)
                for kind in ("bios-floppy", "uefi"):
                    del mock.hits[:]
                    del mock.cookies[:]
                    shots = {k: ROOT / "build" / "qemu" / f"browser-{k}-{kind}.ppm" for k in ("text", "text2", "images", "css", "resized", "file")}
                    shots["images"] = shots["images"]
                    state = {"done": False}
                    logp = Path(tmp) / f"browser-{kind}.log"

                    def ready(n, secs=45):
                        end = time.time() + secs
                        while time.time() < end:
                            if len(re.findall(r"^NTOS: browser page ready$", logp.read_text(errors="replace"), re.M)) >= n:
                                time.sleep(1.0)                           # painted
                                return True
                            time.sleep(0.25)
                        return False

                    def drive(m, shots=shots, state=state):
                        ready(1)
                        m.screendump(shots["text"])
                        pos = find_color(read_ppm(shots["text"]), (0, 0, 238))
                        if pos:
                            m.move_abs(*pos)
                            time.sleep(0.5)
                            m.click()
                        ready(2)
                        m.screendump(shots["images"])
                        m.cmd("sendkey alt-left", 0.5)                    # back to the text page
                        ready(3)
                        m.screendump(shots["text2"])
                        pos2 = find_color(read_ppm(shots["text2"]), (0, 0, 238), below=pos[1] + 2) if pos else None
                        if pos2:
                            m.move_abs(*pos2)                             # a web page's link to a local file: refused
                            time.sleep(0.5)
                            m.click()
                            time.sleep(1.5)
                        m.cmd("sendkey ctrl-l", 0.3)
                        m.type(f"http://10.0.2.2:{mock.port}/css.html")
                        m.cmd("sendkey ret", 0.5)
                        ready(4)
                        m.screendump(shots["css"])
                        m.move_abs(893, 49)                               # maximize: the page is laid out again at the new width
                        time.sleep(0.5)
                        m.click()
                        ready(5)
                        m.screendump(shots["resized"])
                        m.cmd("sendkey ctrl-l", 0.3)
                        m.type("file:///sys/etc/version")
                        m.cmd("sendkey ret", 0.5)
                        ready(6)
                        m.screendump(shots["file"])
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browser-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = check_browser(text, mock, shots) if state["done"] else (False, "the test script did not finish")
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserdetails"):                      # <details>: click on the summary opens it, click closes, Enter opens again
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserdetails.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/details.html", bimg)
                for kind in ("bios-floppy", "uefi"):
                    names = ("closed", "open", "closed2", "enter")
                    shots = {k: ROOT / "build" / "qemu" / f"browserdetails-{k}-{kind}.ppm" for k in names}
                    state = {"done": False}
                    logp = Path(tmp) / f"browserdetails-{kind}.log"

                    def drive(m, shots=shots, state=state):
                        end = time.time() + 45
                        while time.time() < end and "NTOS: browser page ready" not in logp.read_text(errors="replace"):
                            time.sleep(0.25)
                        time.sleep(1.0)
                        m.screendump(shots["closed"])
                        red = find_color(read_ppm(shots["closed"]), (255, 0, 0), min_run=40)
                        if red:
                            m.move_abs(red[0] + 20, red[1] + 3)
                            time.sleep(0.5)
                            m.click()
                            time.sleep(1.5)
                            m.screendump(shots["open"])
                            m.click()
                            time.sleep(1.5)
                            m.screendump(shots["closed2"])
                            m.cmd("sendkey ret", 1.5)
                            m.screendump(shots["enter"])
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserdetails-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        def seen(k, c): return find_color(read_ppm(shots[k]), c, min_run=40)
                        R, B, G = (255, 0, 0), (0, 0, 255), (0, 255, 0)
                        g0, g1 = seen("closed", G), seen("open", G)
                        if not seen("closed", R) or seen("closed", B):
                            ok, info = False, "closed details should show the summary only (red %r blue %r)" % (seen("closed", R), seen("closed", B))
                        elif not seen("open", B) or not g0 or not g1 or g1[1] <= g0[1]:
                            ok, info = False, "a click on the summary should open it (blue %r, green %r -> %r)" % (seen("open", B), g0, g1)
                        elif seen("closed2", B) or seen("closed2", G) is None or seen("closed2", G)[1] != g0[1]:
                            ok, info = False, "a second click should close it again (blue %r, green %r)" % (seen("closed2", B), seen("closed2", G))
                        elif not seen("enter", B):
                            ok, info = False, "Enter should open the summary last clicked"
                        else:
                            ok, info = True, "click opened, click closed (green block moved %d px and back), Enter opened again" % (g1[1] - g0[1])
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser details {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserselect"):                       # long <select>: type-to-find picks an option below the visible rows; Tab reaches the summary
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserselect.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/select.html", bimg)
                for kind in ("bios-floppy", "uefi"):
                    del mock.hits[:]
                    shots = {k: ROOT / "build" / "qemu" / f"browserselect-{k}-{kind}.ppm" for k in ("closed", "popup", "open")}
                    state = {"done": False}
                    logp = Path(tmp) / f"browserselect-{kind}.log"

                    def drive(m, shots=shots, state=state):
                        end = time.time() + 90
                        while time.time() < end and "NTOS: browser page ready" not in logp.read_text(errors="replace"):
                            time.sleep(0.25)
                        time.sleep(1.0)
                        m.screendump(shots["closed"])
                        m.cmd("sendkey tab", 0.5)                         # the select
                        m.cmd("sendkey ret", 0.7)                         # popup opens
                        m.screendump(shots["popup"])
                        m.type("ju")                                      # type-to-find: Juliet (row 10 of 12)
                        time.sleep(0.4)
                        m.cmd("sendkey ret", 0.5)
                        time.sleep(1.2)
                        m.type("ki")                                      # closed select: type-to-select moves to Kilo (Juliet was picked in the popup)
                        time.sleep(0.5)
                        m.cmd("sendkey tab", 0.4)                         # Go button
                        m.cmd("sendkey tab", 0.4)                         # the summary
                        m.cmd("sendkey ret", 1.5)                         # opens the details
                        m.screendump(shots["open"])
                        m.cmd("sendkey shift-tab", 0.4)                   # back to Go
                        m.cmd("sendkey ret", 1.5)                         # submit
                        time.sleep(1.5)
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserselect-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        B = (0, 0, 255)
                        picks = [h for h in mock.hits if h.startswith("/pick")]
                        if find_color(read_ppm(shots["closed"]), B, min_run=40):
                            ok, info = False, "the closed details must not show its body"
                        elif not find_color(read_ppm(shots["open"]), B, min_run=40):
                            ok, info = False, "Tab to the summary and Enter should open the details"
                        elif not picks or "c=kilo" not in picks[-1]:
                            ok, info = False, "typing on the closed select should have picked Kilo, got %r" % picks
                        else:
                            ok, info = True, "popup type-to-find, then closed type-to-select ended on Kilo (%s), Tab+Enter on the summary opened the details" % picks[-1]
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser select/summary keys {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserdl"):                           # download: progress shows, Esc cancels it, a second one completes
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserdl.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/slow.bin", bimg)
                for kind in ("bios-floppy", "uefi"):
                    shots = {k: ROOT / "build" / "qemu" / f"browserdl-{k}-{kind}.ppm" for k in ("running",)}
                    state = {"done": False, "seen": 0}
                    logp = Path(tmp) / f"browserdl-{kind}.log"

                    def waitlog(pat, secs=60, n=1):
                        end = time.time() + secs
                        while time.time() < end:
                            if len(re.findall("^" + re.escape(pat), logp.read_text(errors="replace"), re.M)) >= n:
                                return True
                            time.sleep(0.25)
                        return False

                    def drive(m, shots=shots, state=state):
                        if waitlog("NTOS: browser error"):
                            time.sleep(0.5)
                            m.cmd("sendkey ctrl-s", 0.5)
                            if waitlog("NTOS: browser download progress", 30):
                                state["seen"] = 1
                                m.screendump(shots["running"])
                                m.cmd("sendkey esc", 0.5)
                                if waitlog("NTOS: browser download Not saved: cancelled", 20):
                                    state["seen"] = 2
                                    m.cmd("sendkey ctrl-s", 0.5)
                                    if waitlog("NTOS: browser download saved", 40):
                                        state["seen"] = 3
                                        m.cmd("sendkey ctrl-s", 0.5)
                                        if waitlog("NTOS: browser download progress", 30, 3):
                                            m.move_abs(897, 697)                  # the Cancel button in the status line
                                            time.sleep(0.4)
                                            m.click()
                                            if waitlog("NTOS: browser download Not saved: cancelled", 20, 2):
                                                state["seen"] = 4
                                                time.sleep(0.5)
                                                m.move_abs(897, 697)              # the same spot now holds Retry
                                                time.sleep(0.4)
                                                m.click()
                                                if waitlog("NTOS: browser download progress", 30, 4):
                                                    state["seen"] = 5
                                                    m.cmd("sendkey esc", 0.5)
                                                    waitlog("NTOS: browser download Not saved: cancelled", 20, 3)
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 180, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserdl-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        info = {0: "the error page / download did not start", 1: "no download progress or Esc did not cancel it", 2: "the download after the cancel did not complete", 3: "the Cancel button did not cancel", 4: "the Retry button did not restart the download"}.get(state["seen"], "")
                        ok = state["seen"] == 5
                        if ok: info = "progress shown while downloading, Esc cancelled it, a second download completed, the Cancel button cancelled a third, the Retry button started it again"
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    rs = [r for r in mock.ranges if r[0] == "/slow.bin"]
                    if ok and not any(re.match(r"bytes=[1-9]\d*-$", r[1]) and r[2] == '"slow1"' for r in rs):
                        ok, info = False, "the download after the cancel should resume with Range: bytes=N- and If-Range: the ETag; saw %r" % rs
                    if ok and not re.search(r"^NTOS: browser download Saved /disk/slow\.bin \(400000 bytes\)$", text, re.M):
                        ok, info = False, "the resumed download should end with a complete slow.bin of 400000 bytes (Saved /disk/slow.bin (400000 bytes))"
                    if ok: info += "; the second one resumed with Range/If-Range"
                    report(f"browser download cancel {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserstart"):                        # no start URL: the bookmarks are listed under the address box, a click opens one
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserstart.img"
                with_cmdline(IMG, f"browsertest=bookmarks:http://10.0.2.2:{mock.port}/scrollbox.html", bimg)
                for kind in ("bios-floppy", "uefi"):
                    del mock.hits[:]
                    shot = ROOT / "build" / "qemu" / f"browserstart-{kind}.ppm"
                    state = {"done": False}
                    logp = Path(tmp) / f"browserstart-{kind}.log"

                    def drive(m, shot=shot, state=state):
                        time.sleep(1.5)
                        m.screendump(shot)
                        m.move_abs(400, 238)                          # first bookmark row
                        time.sleep(0.5)
                        m.click()
                        end = time.time() + 30
                        while time.time() < end and "NTOS: browser page ready" not in logp.read_text(errors="replace"):
                            time.sleep(0.25)
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserstart-{kind}", script=(r"NTOS: browser start page", drive), cpu="max")
                    hit = [h for h in mock.hits if h.startswith("/scrollbox.html")]
                    ok = state["done"] and bool(hit) and "NTOS: browser navigate" in text
                    info = "bookmark listed on the start page and opened by a click (GET /scrollbox.html)" if ok else "the bookmark click did not load its page (hits %r)" % mock.hits
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser start page bookmarks {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserdlpanel"):                      # Ctrl+J: a saved download is listed and Open launches the editor; a cancelled one is listed and Retry resumes it
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserdlpanel.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/note.txt", bimg)
                for kind in ("bios-floppy", "uefi"):
                    del mock.hits[:]
                    del mock.ranges[:]
                    state = {"done": False, "stage": 0}
                    logp = Path(tmp) / f"browserdlpanel-{kind}.log"

                    def waitlog(pat, secs=40, n=1):
                        end = time.time() + secs
                        while time.time() < end:
                            if len(re.findall("^" + re.escape(pat), logp.read_text(errors="replace"), re.M)) >= n:
                                return True
                            time.sleep(0.25)
                        return False

                    def drive(m, state=state):
                        if waitlog("NTOS: browser error"):
                            time.sleep(0.5)
                            m.cmd("sendkey ctrl-s", 0.5)
                            if waitlog("NTOS: browser download Saved /disk/note.txt (31 bytes)", 40):
                                state["stage"] = 1
                                m.cmd("sendkey ctrl-l", 0.4)
                                m.type(f"http://10.0.2.2:{mock.port}/slow.bin")
                                m.cmd("sendkey ret", 0.5)
                                if waitlog("NTOS: browser error", 30, 2):
                                    time.sleep(0.5)
                                    m.cmd("sendkey ctrl-s", 0.5)
                                    if waitlog("NTOS: browser download progress", 30, 2):
                                        m.cmd("sendkey esc", 0.5)
                                        if waitlog("NTOS: browser download Not saved: cancelled", 20):
                                            state["stage"] = 2
                                            m.cmd("sendkey ctrl-j", 0.6)
                                            if waitlog("NTOS: browser downloads panel 2"):
                                                state["stage"] = 3
                                                m.cmd("sendkey ret", 0.6)                          # the top row is the cancelled one: Retry
                                                end = time.time() + 30
                                                while time.time() < end and not any(r[0] == "/slow.bin" for r in mock.ranges): time.sleep(0.25)
                                                if any(r[0] == "/slow.bin" for r in mock.ranges):
                                                    time.sleep(1.0)
                                                    m.cmd("sendkey esc", 0.5)                      # the panel closes first
                                                    m.cmd("sendkey esc", 0.5)                      # then the download is cancelled
                                                    if waitlog("NTOS: browser download Not saved: cancelled", 20, 2):
                                                        state["stage"] = 4
                                                        m.cmd("sendkey ctrl-j", 0.6)
                                                        m.cmd("sendkey down", 0.4)                 # the saved note.txt
                                                        m.cmd("sendkey ret", 0.6)                  # Open
                                                        if waitlog("NTOS: browser downloads open editor /disk/note.txt", 10):
                                                            state["stage"] = 5
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 200, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserdlpanel-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok = state["done"] and state["stage"] == 5
                    rs = [r for r in mock.ranges if r[0] == "/slow.bin"]
                    info = {0: "the note.txt download did not finish", 1: "the slow.bin download was not cancelled", 2: "Ctrl+J did not open the panel with two rows", 3: "Enter on the cancelled row did not retry the download",
                            4: "Down + Enter on the saved row did not open the editor"}.get(state["stage"], "")
                    if ok and not any(re.match(r"bytes=[1-9]\d*-$", r[1]) for r in rs): ok, info = False, "Retry from the panel should resume with a Range request; saw %r" % rs
                    if ok: info = "Ctrl+J lists the saved and the cancelled download: Retry resumed it with Range, Open launched the editor"
                    if ok and ("FAIL" in text or "PANIC" in text): ok, info = False, "error line in serial output"
                    report(f"browser downloads panel {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserdlfull"):                       # disk full: the .part and .part.url are kept; after the space is freed a second boot resumes with Range
            mock = MockWeb()
            try:
                for kind in ("bios-floppy", "bios-hdd"):                      # the image is read back, so BIOS boots only
                    del mock.hits[:]
                    del mock.ranges[:]
                    bimg = Path(tmp) / f"ntos-browserdlfull-{kind}.img"
                    base = Path(tmp) / f"ntos-browserdlfull-base-{kind}.img"
                    with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/slow.bin", base)
                    raw = base.read_bytes()
                    free = mkfloppy.read_fat12(raw)["\0free_bytes"]
                    fill = max(4096, free - 150000)                                         # leaves ~150 KB: a 400000-byte download cannot fit
                    with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/slow.bin", bimg, extra_files={"FILL.BIN": bytes(fill)})
                    state = {"done": False, "stage": 0}
                    logp = [None]

                    def waitlog(pat, secs=60):
                        end = time.time() + secs
                        while time.time() < end:
                            if re.search("^" + re.escape(pat), logp[0].read_text(errors="replace"), re.M):
                                return True
                            time.sleep(0.25)
                        return False

                    def drive1(m, state=state):
                        logp[0] = Path(tmp) / f"browserdlfull1-{kind}.log"
                        if waitlog("NTOS: browser error", 40):
                            time.sleep(0.5)
                            m.cmd("sendkey ctrl-s", 0.5)
                            if waitlog("NTOS: browser download Not saved: the disk is full", 120):
                                time.sleep(6)                                                       # let the pending floppy writes land
                                state["stage"] = 1
                        state["done"] = True
                    SNAPSHOT = "off"
                    try:
                        t1, e1 = boot(kind, bimg, 2, a.timeout or 300, tmp, lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                      a.verbose, f"browserdlfull1-{kind}", script=(r"NTOS: browser navigate", drive1), cpu="max")
                        import fatcheck
                        raw1 = bimg.read_bytes()
                        errs1, tree, _ = fatcheck.check(raw1, strict=False)
                        names = {k: len(v) for k, v in tree.items() if v is not None}
                        part = [k for k in names if k.endswith(".part")]
                        keep = not errs1 and len(part) == 1 and (part[0] + ".url") in names and names[part[0]] > 0
                        if state["stage"] == 1 and keep:
                            b = mkfloppy.Builder()
                            for k, v in tree.items():
                                if v is not None and k.upper() != "FILL.BIN":
                                    b.add_file(k, v)
                            bimg.write_bytes(b.build(raw1[:512], raw1[512:64 * 512]))
                            del mock.ranges[:]
                            state2 = {"done": False, "stage": 0}

                            def drive2(m, state=state2):
                                logp[0] = Path(tmp) / f"browserdlfull2-{kind}.log"
                                if waitlog("NTOS: browser error", 40):
                                    time.sleep(0.5)
                                    m.cmd("sendkey ctrl-s", 0.5)
                                    if waitlog("NTOS: browser download Saved /disk/slow.bin (400000 bytes)", 240):
                                        state["stage"] = 1
                                state["done"] = True
                            t2, e2 = boot(kind, bimg, 2, a.timeout or 300, tmp, lambda t: "FAIL" in t or "PANIC" in t or state2["done"],
                                          a.verbose, f"browserdlfull2-{kind}", script=(r"NTOS: browser navigate", drive2), cpu="max")
                        else:
                            t2, e2, state2 = "", "", {"stage": 0}
                    finally:
                        SNAPSHOT = "on"
                    ok = state["stage"] == 1 and keep and state2["stage"] == 1
                    info = "boot 1: the disk filled up, .part + .part.url kept; boot 2 (space freed) resumed with Range and saved all 400000 bytes"
                    if state["stage"] != 1: info = "no 'the disk is full' message in boot 1"
                    elif not keep: info = "boot 1 did not leave exactly one .part with its .part.url: %r" % sorted(names)
                    elif state2["stage"] != 1: info = "boot 2 did not finish the download"
                    elif not any(re.match(r"bytes=[1-9]\d*-$", r[1]) for r in mock.ranges if r[0] == "/slow.bin"):
                        ok, info = False, "boot 2 should resume with a Range request; saw %r" % mock.ranges
                    if ok and ("PANIC" in t1 + t2): ok, info = False, "panic in serial output"
                    report(f"browser download disk full + resume across reboot {kind} smp=2", ok, info, t1 + t2, e1 + e2)
            finally:
                mock.close()

        if want("browserdlurl"):                        # a planted .part.url naming another path (/config/x) must not steer the rename
            mock = MockWeb()
            try:
                import fatcheck
                for kind in ("bios-hdd",):
                    del mock.hits[:]
                    del mock.ranges[:]
                    bimg = Path(tmp) / f"ntos-browserdlurl-{kind}.img"
                    url = f"http://10.0.2.2:{mock.port}/slow.bin"
                    meta = (url + chr(10) + "/config/x" + chr(10) + '"slow1"' + chr(10)).encode()
                    with_cmdline(IMG, f"browsertest={url}", bimg, extra_files={"slow.bin.part": bytes(4096), "slow.bin.part.url": meta})
                    state = {"done": False, "stage": 0}
                    logp = Path(tmp) / f"browserdlurl-{kind}.log"

                    def drive(m, state=state):
                        end = time.time() + 40
                        while time.time() < end and "NTOS: browser error" not in logp.read_text(errors="replace"): time.sleep(0.25)
                        time.sleep(0.5)
                        m.cmd("sendkey ctrl-s", 0.5)
                        end = time.time() + 240
                        while time.time() < end:
                            t = logp.read_text(errors="replace")
                            if "NTOS: browser download Saved " in t:
                                state["stage"] = 1
                                time.sleep(4)
                                break
                            time.sleep(0.25)
                        state["done"] = True
                    SNAPSHOT = "off"
                    try:
                        text, err = boot(kind, bimg, 2, a.timeout or 300, tmp, lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                         a.verbose, f"browserdlurl-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    finally:
                        SNAPSHOT = "on"
                    errs, tree, _ = fatcheck.check(bimg.read_bytes(), strict=False)
                    names = {k.lower(): len(v) for k, v in tree.items() if v is not None}
                    ok = state["stage"] == 1 and names.get("slow.bin") == 400000 and "config/x" not in names and "x" not in names and "slow.bin.part" not in names and not errs
                    info = "a .part.url whose line 2 was /config/x was ignored: the file was saved as /disk/slow.bin (400000 bytes) after a Range resume, nothing was written to /config/x"
                    if not ok: info = f"stage {state['stage']}, files {sorted(k for k in names if 'slow' in k or k.endswith('x'))}, fatcheck {errs[:2]}"
                    if ok and not any(re.match(r"bytes=4096-$", r[1]) for r in mock.ranges): ok, info = False, "expected Range bytes=4096-, saw %r" % mock.ranges
                    report(f"browser download untrusted .part.url {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserdlclean"):                      # Downloads panel: Clear finished (C) empties the list, Delete orphans (D) removes .part files without a .part.url
            mock = MockWeb()
            try:
                import fatcheck
                for kind in ("bios-hdd",):
                    bimg = Path(tmp) / f"ntos-browserdlclean-{kind}.img"
                    url = f"http://10.0.2.2:{mock.port}/note.txt"
                    meta = ("http://10.0.2.2:1/keep.bin" + chr(10) + "x" + chr(10) + chr(10)).encode()
                    with_cmdline(IMG, f"browsertest={url}", bimg, extra_files={"orph.bin.part": bytes(700), "keep.bin.part": bytes(700), "keep.bin.part.url": meta})
                    state = {"done": False, "stage": 0}
                    logp = Path(tmp) / f"browserdlclean-{kind}.log"

                    def waitlog(pat, secs=40):
                        end = time.time() + secs
                        while time.time() < end:
                            if re.search("^" + re.escape(pat), logp.read_text(errors="replace"), re.M): return True
                            time.sleep(0.25)
                        return False

                    def drive(m, state=state):
                        if waitlog("NTOS: browser error"):
                            time.sleep(0.5)
                            m.cmd("sendkey ctrl-s", 0.5)
                            if waitlog("NTOS: browser download Saved /disk/note.txt (31 bytes)", 60):
                                m.cmd("sendkey ctrl-j", 0.6)
                                if waitlog("NTOS: browser downloads panel 1"):
                                    state["stage"] = 1
                                    m.cmd("sendkey c", 0.6)
                                    if waitlog("NTOS: browser downloads cleared"):
                                        state["stage"] = 2
                                        m.cmd("sendkey d", 0.6)
                                        if waitlog("NTOS: browser downloads orphans 1", 30):
                                            state["stage"] = 3
                                            time.sleep(4)
                                            m.cmd("sendkey esc", 0.4)
                                            m.cmd("sendkey ctrl-j", 0.6)
                                            if waitlog("NTOS: browser downloads panel 0"): state["stage"] = 4
                        state["done"] = True
                    SNAPSHOT = "off"
                    try:
                        text, err = boot(kind, bimg, 2, a.timeout or 200, tmp, lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                         a.verbose, f"browserdlclean-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    finally:
                        SNAPSHOT = "on"
                    errs, tree, _ = fatcheck.check(bimg.read_bytes(), strict=False)
                    names = {k.lower() for k, v in tree.items() if v is not None}
                    ok = state["stage"] == 4 and "orph.bin.part" not in names and {"keep.bin.part", "keep.bin.part.url", "note.txt"} <= names and not errs
                    info = "Clear finished emptied the list (panel 0 after), Delete orphans removed orph.bin.part and kept keep.bin.part + .url; fatcheck clean"
                    if not ok: info = f"stage {state['stage']}, files {sorted(n for n in names if '.' in n and 'part' in n or n == 'note.txt')}, fatcheck {errs[:2]}"
                    report(f"browser downloads clear + orphans {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserbmfile"):                       # bookmarks: Export writes /disk/bookmarks.html (Netscape format); Import merges a file without duplicates and refuses javascript: addresses
            mock = MockWeb()
            try:
                import fatcheck
                for kind in ("bios-hdd",):
                    bimg = Path(tmp) / f"ntos-browserbmfile-{kind}.img"
                    url = f"http://10.0.2.2:{mock.port}/index.html"
                    imp = ('<!DOCTYPE NETSCAPE-Bookmark-file-1><DL><p><DT><A HREF="' + url + '">same page</A>'
                           '<DT><A HREF="https://new1.example/a?x=1&amp;y=2">New &amp; One</A><DT><A HREF="javascript:alert(1)">evil</A>'
                           '<DT><A HREF="file:///sys/etc/version">local</A><DT><A HREF="http://new2.example/">Two</A></DL>').encode()
                    with_cmdline(IMG, f"browsertest={url}", bimg, extra_files={"in.html": imp})
                    state = {"done": False, "stage": 0}
                    logp = Path(tmp) / f"browserbmfile-{kind}.log"

                    def waitlog(pat, secs=40):
                        end = time.time() + secs
                        while time.time() < end:
                            if re.search("^" + re.escape(pat), logp.read_text(errors="replace"), re.M): return True
                            time.sleep(0.25)
                        return False

                    def drive(m, state=state):
                        if waitlog("NTOS: browser page ready"):
                            time.sleep(1.0)
                            m.cmd("sendkey ctrl-d", 0.6)
                            if waitlog("NTOS: browser bookmark added", 10):
                                m.cmd("sendkey ctrl-b", 0.6)
                                m.cmd("sendkey e", 0.6)
                                if waitlog("NTOS: browser bookmarks exported 1", 20):
                                    state["stage"] = 1
                                    m.cmd("sendkey ctrl-b", 0.6)
                                    m.cmd("sendkey i", 1.0)
                                    m.type("/disk/in.html" + chr(10))
                                    if waitlog("NTOS: browser bookmarks imported 2 dup 1 rejected 2 full 0", 20):
                                        state["stage"] = 2
                                        m.cmd("sendkey ctrl-b", 0.6)
                                        m.cmd("sendkey e", 0.6)
                                        if waitlog("NTOS: browser bookmarks exported 3", 20):
                                            state["stage"] = 3
                                            time.sleep(4)
                        state["done"] = True
                    SNAPSHOT = "off"
                    try:
                        text, err = boot(kind, bimg, 2, a.timeout or 200, tmp, lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                         a.verbose, f"browserbmfile-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    finally:
                        SNAPSHOT = "on"
                    errs, tree, _ = fatcheck.check(bimg.read_bytes(), strict=False)
                    html = tree.get("bookmarks.html", b"").decode("utf-8", "replace") if isinstance(tree.get("bookmarks.html", b""), bytes) else ""
                    ok = state["stage"] == 3 and not errs and "NETSCAPE-Bookmark-file-1" in html and "https://new1.example/a?x=1&amp;y=2" in html and "New &amp; One" in html                         and "http://new2.example/" in html and "javascript" not in html and "file:///" not in html and html.count("<DT><A HREF=") == 3
                    info = "Export wrote a Netscape bookmark file; Import added 2 new links, skipped the one already there and refused javascript: and file: addresses; the second export holds all 3"
                    if not ok: info = f"stage {state['stage']}, fatcheck {errs[:2]}, bookmarks.html {html[:300]!r}"
                    report(f"browser bookmarks export/import {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserupload"):                      # <input type=file>: the system file dialog picks, the form goes out as multipart with the file name only
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserupload.img"
                url = f"http://10.0.2.2:{mock.port}/upload.html"
                payload = bytes((i * 7 + (i >> 8)) & 255 for i in range(300 * 1024 + 11))          # 300 KB: far over the 16 KB a plain form body holds
                with_cmdline(IMG, f"browsertest={url}", bimg, extra_files={"up.dat": payload})
                state = {"done": False, "stage": 0}
                logp = Path(tmp) / "browserupload.log"

                def waitlog(pat, secs=90):
                    end = time.time() + secs
                    while time.time() < end:
                        if re.search("^" + re.escape(pat), logp.read_text(errors="replace"), re.M): return True
                        time.sleep(0.25)
                    return False

                def drive(m, state=state):
                    if waitlog("NTOS: browser page ready"):
                        time.sleep(1.0)
                        m.cmd("sendkey tab", 0.5)                         # the file input
                        m.cmd("sendkey ret", 0.3)                         # opens the system file dialog
                        waitlog("NTOS: browser file dialog open", 30)
                        time.sleep(0.5)
                        m.type("/disk/up.dat" + chr(10))
                        waitlog("NTOS: browser file picked", 30)         # the typed path was accepted
                        time.sleep(0.5)
                        state["stage"] = 1
                        m.cmd("sendkey tab", 0.5)                         # the Send button
                        m.cmd("sendkey ret", 0.5)
                        if waitlog("NTOS: browser form post", 60):
                            state["stage"] = 2
                            time.sleep(8)
                    state["done"] = True
                SNAPSHOT = "off"
                try:
                    text, err = boot("bios-hdd", bimg, 2, a.timeout or 200, tmp, lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, "browserupload", script=(r"NTOS: browser navigate", drive), cpu="max")
                finally:
                    SNAPSHOT = "on"
                posts = [x for x in mock.posts if x[0] == "/upload"]
                body = posts[0][1].encode("latin-1") if posts else b""
                ctype = posts[0][3] if posts else ""
                ok = (state["stage"] == 2 and len(posts) == 1 and ctype.startswith("multipart/form-data; boundary=") and b'name="doc"; filename="up.dat"' in body
                      and payload in body and b"/disk" not in body)
                info = "the dialog picked /disk/up.dat; the 300 KB file went out in multipart/form-data as filename=up.dat, with no folder in the body"
                if not ok: info = f"stage {state['stage']}, posts {len(posts)}, ctype {ctype!r}, body {len(body)} bytes {body[:200]!r}"
                report("browser file upload bios-hdd smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browsersidebtn"):                      # mouse side buttons 4/5 (QMP btn side/extra -> PS/2 IntelliMouse Explorer) = history back / forward
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browsersidebtn.img"
                with_cmdline(IMG, f"mouseaccel=0 vmmouse=0 browsertest=http://10.0.2.2:{mock.port}/index.html", bimg)
                for kind in ("bios-floppy", "uefi"):
                    del mock.hits[:]
                    state = {"done": False, "stage": 0}
                    logp = Path(tmp) / f"browsersidebtn-{kind}.log"

                    def wait_hits(n, secs=30):
                        end = time.time() + secs
                        while time.time() < end and len([h for h in mock.hits if h.endswith(".html")]) < n:
                            time.sleep(0.25)
                        return len([h for h in mock.hits if h.endswith(".html")]) >= n

                    def side(m, which):
                        for down in (True, False):
                            m.qmp("input-send-event", {"events": [{"type": "btn", "data": {"down": down, "button": which}}]})
                            time.sleep(0.2)

                    def drive(m, state=state):
                        if wait_hits(1):
                            time.sleep(1.0)
                            m.move(-1500, -1500)                                       # relative mouse: park the pointer over the browser window
                            m.move(400, 400)
                            m.cmd("sendkey ctrl-l", 0.4)
                            m.type(f"http://10.0.2.2:{mock.port}/img.html")
                            m.cmd("sendkey ret", 0.5)
                            if wait_hits(2):
                                time.sleep(1.5)
                                side(m, "side")                                        # back: /index.html again
                                state["stage"] = 1 if wait_hits(3) else 0
                                if state["stage"]:
                                    time.sleep(1.5)
                                    side(m, "extra")                                   # forward: /img.html again
                                    state["stage"] = 2 if wait_hits(4) else 1
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browsersidebtn-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    pages = [h for h in mock.hits if h.endswith(".html")]
                    ok = state["done"] and state["stage"] == 2 and pages[:4] == ["/index.html", "/img.html", "/index.html", "/img.html"]
                    info = "side button went back to /index.html, the extra button forward to /img.html (QMP btn side/extra, 5-button PS/2 mouse)" if ok else                            "stage %d, page requests %r (want index, img, index, img); mouse line: %r" % (state["stage"], pages, re.findall(r"NTOS: input: .*mouse.*", text)[:1])
                    if ok and ("FAIL" in text or "PANIC" in text): ok, info = False, "error line in serial output"
                    report(f"browser mouse side buttons {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserstartconf"):                    # keyboard on the start page; start= in /config/browser.conf
            mock = MockWeb()
            try:
                variants = [("keys", None, "bookmarks"), ("blank", b"start=blank" + bytes([10]), "bookmarks"), ("url", b"js=0" + bytes([10]) + b"start=http://10.0.2.2:%d/css.html" % mock.port + bytes([10]), "bookmarks"),
                            ("ddg", b"start=duckduckgo" + bytes([10]), "bookmarks"), ("list", b"start=bookmarks" + bytes([10]), "bookmarks")]
                for name, conf, _ in variants:
                    for kind in (("bios-floppy", "uefi") if name == "keys" else ("bios-floppy",)):
                        bimg = Path(tmp) / f"ntos-browserstart-{name}.img"
                        extra = {"CONFIG/browser.conf": conf} if conf else None
                        with_cmdline(IMG, f"browsertest=bookmarks:http://10.0.2.2:{mock.port}/scrollbox.html", bimg, extra)
                        del mock.hits[:]
                        state = {"done": False}
                        logp = Path(tmp) / f"browserstart-{name}-{kind}.log"

                        def drive(m, state=state, name=name):
                            time.sleep(2.0)
                            if name == "keys":
                                m.cmd("sendkey down", 0.4)
                                m.cmd("sendkey ret", 0.4)
                                end = time.time() + 30
                                while time.time() < end and "NTOS: browser page ready" not in logp.read_text(errors="replace"):
                                    time.sleep(0.25)
                            else:
                                time.sleep(4.0)
                            state["done"] = True
                        wait = r"NTOS: browser (start page|navigate)"
                        text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                         lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                         a.verbose, f"browserstart-{name}-{kind}", script=(wait, drive), cpu="max")
                        sc = [h for h in mock.hits if h.startswith("/scrollbox.html")]
                        css = [h for h in mock.hits if h.startswith("/css.html")]
                        why = "the test script did not finish"
                        ok = state["done"]
                        if ok and name == "keys": ok, why = bool(sc), "Down then Enter on the start page should open the first bookmark (hits %r)" % mock.hits
                        if ok and name == "blank": ok, why = "NTOS: browser start page blank" in text and not mock.hits, "start=blank: expected the blank page and no request (hits %r)" % mock.hits
                        if ok and name == "url": ok, why = bool(css) and not sc, "start=<URL> should load that page and not the bookmark list (hits %r)" % mock.hits
                        if ok and name == "list": ok, why = "NTOS: browser start page" in text and not mock.hits, "start=bookmarks: expected the list and no request (hits %r)" % mock.hits
                        if ok and name == "ddg": ok, why = "NTOS: browser navigate" in text and not sc, "start=duckduckgo should navigate to the search page, not the list"
                        if ok and ("FAIL" in text or "PANIC" in text): ok, why = False, "error line in serial output"
                        info = {"keys": "Down + Enter opened the first bookmark from the start page", "blank": "start=blank: empty page, nothing requested", "url": "start=<URL> opened that page instead of the bookmark list",
                                "ddg": "start=duckduckgo navigated to the search page", "list": "start=bookmarks: the list, nothing requested"}[name] if ok else why
                        report(f"browser start page {name} {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserjs"):                           # the JavaScript add-on: scripts run, a timer and a click change the page, preventDefault holds a link back
            subprocess.run([sys.executable, str(ROOT / "build.py"), "addons"], check=True, capture_output=True)
            npk = (ROOT / "build" / "addons" / "JAVASCRI.NPK").read_bytes()
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserjs.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/js.html", bimg,
                             {"ADDONS/JAVASCRI.NPK": npk, "CONFIG/addons.conf": b"javascript=/disk/ADDONS/JAVASCRI.NPK\n"})
                for kind in ("bios-floppy", "uefi"):
                    del mock.hits[:]
                    shots = {k: ROOT / "build" / "qemu" / f"browserjs-{k}-{kind}.ppm" for k in ("start", "timer", "click", "link")}
                    state = {"done": False}
                    logp = Path(tmp) / f"browserjs-{kind}.log"

                    def waitlog(pat, secs=45):
                        end = time.time() + secs
                        while time.time() < end:
                            if pat in logp.read_text(errors="replace"):
                                return True
                            time.sleep(0.25)
                        return False

                    def drive(m, shots=shots, state=state):
                        waitlog("NTOS: browser page ready")
                        waitlog("NTOS: js script ran", 30)
                        m.screendump(shots["start"])
                        waitlog("NTOS: js timer ran", 20)
                        time.sleep(1.0)
                        m.screendump(shots["timer"])
                        red = find_color(read_ppm(shots["timer"]), (0, 255, 0), min_run=40)
                        if red:
                            m.move_abs(red[0] + 20, red[1] + 10)
                            time.sleep(0.5)
                            m.click()
                            time.sleep(1.5)
                            m.screendump(shots["click"])
                            y = find_color(read_ppm(shots["click"]), (255, 255, 0), min_run=40)
                            if y:
                                m.move_abs(y[0] + 20, y[1] + 10)
                                time.sleep(0.5)
                                m.click()
                                waitlog("NTOS: js prevented", 10)
                                time.sleep(2.0)
                                m.screendump(shots["link"])
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserjs-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        R, G, B, Y = (255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 0)
                        def seen(k, c): return find_color(read_ppm(shots[k]), c, min_run=40)
                        if "NTOS: js start" not in text:
                            ok, info = False, "the script process did not start (add-on not installed?)"
                        elif not seen("start", R) or seen("start", B) or not seen("start", Y):
                            ok, info = False, "start: expected the red box, the yellow link and no blue block"
                        elif not seen("timer", G) or seen("timer", R):
                            ok, info = False, "the setTimeout callback should have turned the box green"
                        elif not seen("click", B):
                            ok, info = False, "a click on the box should have shown the blue block"
                        elif any(h.startswith("/jsnav") for h in mock.hits) or not seen("link", Y):
                            ok, info = False, "preventDefault should have kept the page from following the link (hits %r)" % mock.hits
                        else:
                            ok, info = True, "inline script ran, setTimeout recoloured the box, a click showed the blue block, preventDefault held the link back"
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser JavaScript add-on {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserjsloop"):                       # watchdog: while(true){} is interrupted, the page goes on (DOMContentLoaded, external script)
            subprocess.run([sys.executable, str(ROOT / "build.py"), "addons"], check=True, capture_output=True)
            npk = (ROOT / "build" / "addons" / "JAVASCRI.NPK").read_bytes()
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserjsloop.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/jsloop.html", bimg,
                             {"ADDONS/JAVASCRI.NPK": npk, "CONFIG/addons.conf": b"javascript=/disk/ADDONS/JAVASCRI.NPK\n"})
                for kind in ("bios-floppy", "uefi"):
                    shot = ROOT / "build" / "qemu" / f"browserjsloop-{kind}.ppm"
                    state = {"done": False}
                    logp = Path(tmp) / f"browserjsloop-{kind}.log"

                    def drive(m, shot=shot, state=state):
                        end = time.time() + (120 if kind == "uefi" else 60)      # UEFI under load is slow: wait for both markers
                        while time.time() < end:
                            t = logp.read_text(errors="replace")
                            if "interrupted" in t and "NTOS: js ext ran" in t:
                                break
                            time.sleep(0.25)
                        else:
                            state["timeout"] = True
                        time.sleep(1.5)
                        m.screendump(shot)
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserjsloop-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        img = read_ppm(shot)
                        if state.get("timeout") and "interrupted" not in text:
                            ok, info = False, "timed out waiting: the endless loop was never reported as interrupted"
                        elif state.get("timeout") and "NTOS: js ext ran" not in text:
                            ok, info = False, "timed out waiting: the external script never ran after the interrupt"
                        elif "interrupted" not in text:
                            ok, info = False, "the endless loop was not reported as interrupted"
                        elif not find_color(img, (0, 255, 0), min_run=40):
                            ok, info = False, "DOMContentLoaded after the interrupted script should have turned the box green"
                        elif find_color(img, (0, 0, 255), min_run=40) or "NTOS: js ext ran" not in text:
                            ok, info = False, "the external script should have run and hidden the blue block"
                        else:
                            ok, info = True, "while(true){} interrupted after ~1.5 s, DOMContentLoaded and the external script still ran"
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser JavaScript watchdog {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        def js_case(name, page, conf, wait_for, wait_s, check, with_addon=True):    # one page with the add-on installed (conf = /config/browser.conf or None)
            subprocess.run([sys.executable, str(ROOT / "build.py"), "addons"], check=True, capture_output=True)
            npk = (ROOT / "build" / "addons" / "JAVASCRI.NPK").read_bytes()
            mock = MockWeb()
            try:
                bimg = Path(tmp) / f"ntos-{name}.img"
                files = {"ADDONS/JAVASCRI.NPK": npk, "CONFIG/addons.conf": b"javascript=/disk/ADDONS/JAVASCRI.NPK\n"}
                if conf:
                    files["CONFIG/browser.conf"] = conf
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/{page}", bimg, files)
                for kind in ("bios-floppy", "uefi"):
                    shot = ROOT / "build" / "qemu" / f"{name}-{kind}.ppm"
                    state = {"done": False}
                    logp = Path(tmp) / f"{name}-{kind}.log"

                    def drive(m, shot=shot, state=state, logp=logp, kind=kind):
                        end = time.time() + wait_s * (2 if kind == "uefi" else 1)
                        while time.time() < end and wait_for not in logp.read_text(errors="replace"):
                            time.sleep(0.25)
                        else:
                            if wait_for not in logp.read_text(errors="replace"):
                                state["timeout"] = True
                        time.sleep(1.5)
                        m.screendump(shot)
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 200, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"{name}-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        if state.get("timeout"):
                            ok, info = False, f"timed out waiting for {wait_for!r} in the serial log"
                        else:
                            ok, info = check(text, read_ppm(shot), mock) if check.__code__.co_argcount == 3 else check(text, read_ppm(shot))
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser JavaScript {name} {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserjsdom"):                        # M2: createElement/insertBefore, innerHTML, remove, noscript hidden
            def chk(text, img):
                C = lambda c: find_color(img, c, min_run=40)
                if "NTOS: js start" not in text: return False, "the script process did not start (add-on not installed?)"
                if not C((0, 255, 0)): return False, "the element created with createElement and inserted with insertBefore is missing (green)"
                if not C((0, 255, 255)): return False, "the innerHTML child was not mirrored or its later style change was not applied (cyan)"
                if C((0, 0, 255)): return False, "the innerHTML child should have turned from blue to cyan"
                if C((255, 255, 0)): return False, "remove() should have taken the yellow block away"
                if C((255, 0, 255)): return False, "<noscript> content should be hidden when scripts run"
                if not C((255, 0, 0)): return False, "the untouched red box is gone"
                return True, "createElement+insertBefore, innerHTML (children mirrored, later change applied), remove and Text.data work; noscript hidden"
            js_case("browserjsdom", "jsdom.html", None, "NTOS: js inner div", 40, chk)

        if want("browserjsconf"):                       # /config/browser.conf js=0: the add-on is installed but nothing starts; noscript content shows
            def chk(text, img):
                C = lambda c: find_color(img, c, min_run=40)
                if "NTOS: js start" in text: return False, "js=0 but the script process started"
                if "NTOS: browser scripts off" not in text: return False, "no 'JavaScript is off' hint for a page with scripts"
                if C((0, 255, 0)) or C((0, 255, 255)): return False, "no script should have run"
                if not C((255, 0, 255)): return False, "without scripts the <noscript> content should be shown"
                if not C((255, 255, 0)) or not C((255, 0, 0)): return False, "the page should be shown as loaded"
                return True, "js=0: no process, page as loaded, noscript shown"
            js_case("browserjsconf", "jsdom.html", b"# browser settings" + bytes([10]) + b"js=0" + bytes([10]), "NTOS: browser navigate", 20, chk)

        if want("browserjskill"):                       # a script that ignores the interrupt for longer than 5 s: the browser kills the process and shows the page
            def chk(text, img):
                C = lambda c: find_color(img, c, min_run=40)
                if "NTOS: js unresponsive, killed" not in text: return False, "the browser did not kill the unresponsive script process"
                if "NTOS: js stopped" not in text: return False, "no 'js stopped' after the kill"
                if not C((255, 0, 0)) or not C((0, 0, 255)): return False, "the page should still be shown (red box, blue block) after the kill"
                return True, "unresponsive script process killed after ~5 s, page still shown"
            js_case("browserjskill", "jsloop.html", b"js_budget_ms=60000" + bytes([10]), "NTOS: js stopped", 40, chk)

        if want("browserjsfetch"):                      # M3: fetch and XMLHttpRequest go through the browser, same origin only
            def chk(text, img):
                C = lambda c: find_color(img, c, min_run=40)
                if "NTOS: js fetch hello" not in text: return False, "fetch('/api/hello') did not give 'hello'"
                if "NTOS: js xhr echo:ping" not in text: return False, "the XMLHttpRequest POST did not come back with echo:ping"
                if "NTOS: js blocked TypeError" not in text: return False, "the cross-origin fetch should have been refused"
                if "NTOS: js badct TypeError" not in text or "bad content type" not in text: return False, "a Content-Type with CR LF must be refused (no header injection from scripts)"
                if not (C((0, 255, 0)) and C((0, 255, 255)) and C((255, 0, 255))): return False, "the callbacks' style changes (green, cyan, magenta) were not applied"
                if C((255, 0, 0)): return False, "a box is still red"
                return True, "fetch and XHR (GET, POST) answered by the browser, a cross-origin fetch refused"
            js_case("browserjsfetch", "jsfetch.html", None, "NTOS: js blocked TypeError", 40, chk)

        if want("browserjsm5"):                        # M5: script submit stays on the site, hashchange, long value, radio group, relative action after pushState
            def chk(text, img, mock):
                if "NTOS: browser blocked script form" not in text: return False, "form.submit() to another site should have been blocked"
                if "NTOS: js hashchange sec #sec" not in text: return False, "location.hash = 'sec' should have fired hashchange (newURL ...#sec, location.hash #sec)"
                if text.count("NTOS: browser form post") != 1: return False, "only the same-site form should have been sent (%d form posts)" % text.count("NTOS: browser form post")
                posts = [x for x in mock.posts if x[0].endswith("/b5")]
                if not posts: return False, "the relative form action after pushState did not go to /dir/x/b5: %r" % [x[0] for x in mock.posts]
                path, body = posts[-1][0], posts[-1][1]
                if path != "/dir/x/b5": return False, "the form went to %s, not /dir/x/b5" % path
                if "t=" + "x" * 5000 + "&" not in body and not body.startswith("t=" + "x" * 5000): return False, "the 5000-byte value set by the script was cut (body %d bytes)" % len(body)
                if "r=2" not in body or "r=1" in body: return False, "the radio group should send only r=2: %r" % body[-20:]
                if any(x[0].endswith("/steal") for x in mock.posts): return False, "the blocked form reached the other site"
                return True, "script submit to another site blocked, hashchange fired, 5000-byte value sent, only the ticked radio sent, relative action followed pushState"
            js_case("browserjsm5", "jsm5.html", None, "NTOS: browser form post", 60, chk)

        if want("browsercss"):                         # CSS grid, floats, @media range syntax
            def chk(text, img):
                F = lambda c, run=40: find_color(img, c, min_run=run)
                R, G, B, M, Y, S, O, C, K = F((255, 0, 0)), F((0, 255, 0)), F((0, 0, 255)), F((255, 0, 255)), F((255, 255, 0)), F((0, 128, 255)), F((255, 128, 0)), F((0, 255, 255)), F((0, 160, 0))
                if not (R and G and B and M): return False, "grid cells missing: red %r green %r blue %r magenta %r" % (R, G, B, M)
                if not (R[1] == G[1] == B[1]) or not (R[0] < G[0] < B[0]): return False, "the first row should hold red, green, blue left to right: %r %r %r" % (R, G, B)
                if G[0] - R[0] != 100 or B[0] - G[0] != 200: return False, "columns should be 100, 200 and 300 px wide: %r %r %r" % (R, G, B)
                if M[1] != G[1] + 40 or M[0] != G[0]: return False, "grid-column: 2 / 4 should start under the green cell on the next row: green %r magenta %r" % (G, M)
                if not F((255, 0, 255), 450): return False, "the spanning cell should be 500 px wide"
                if not (Y and S and O): return False, "template areas missing: yellow %r blue %r orange %r" % (Y, S, O)
                if not F((255, 255, 0), 550) or F((0, 128, 255), 200) or not F((255, 128, 0), 400): return False, "grid-template-areas: the header spans 600, the side column is 150, main takes the rest"
                if S[1] != Y[1] + 30 or O[1] != S[1] or O[0] - S[0] != 150: return False, "areas: side and main sit on row 2, 150 px apart: %r %r %r" % (Y, S, O)
                if not C or not K: return False, "float page missing: cyan %r green %r" % (C, K)
                if K[1] < C[1] + 60: return False, "clear: both should put the green block below the float (and the cyan block): cyan %r green %r" % (C, K)
                if not F((0, 255, 0), 250): return False, "the @media (width >= 300px) and (height >= 200px) rule should have turned the box green"
                return True, "grid tracks/spans/areas, floats with clear and the range-syntax @media rule all render as expected"
            js_case("browsercss", "css1.html", None, "NTOS: browser page ready", 40, chk)

        if want("browserjsm6"):                        # M6: layout reads, document.cookie through the jar (HttpOnly hidden), relative URLs after pushState
            def chk(text, img, mock):
                C = lambda c: find_color(img, c, min_run=40)
                L = [l.split("NTOS: js ", 1)[1] for l in text.splitlines() if "NTOS: js " in l]
                if "first 0 0 true" not in L: return False, "the first layout read should be 0 0 (no box yet) with a real innerWidth: %r" % L
                if "box 300x40 300 0 true true" not in L: return False, "later reads should give the box (300x40, top 0, innerWidth/clientWidth > 300): %r" % L
                if not C((0, 255, 0)): return False, "the script saw the box size and should have turned it green"
                if "cookie pub=1" not in L: return False, "document.cookie should list pub=1 only (sid is HttpOnly): %r" % L
                if "cookie2 pub=1; w=7" not in L: return False, "the written cookie should show at once and the HttpOnly one stay untouched: %r" % L
                if not C((0, 255, 255)): return False, "document.cookie did not read pub=1; w=7"
                sent = [c for p, c in mock.cookies if p == "/api/cookie"]
                if not sent or "sid=abc" not in sent[-1] or "w=7" not in sent[-1] or "pub=1" not in sent[-1] or "evil" in sent[-1]: return False, "the fetch should carry sid=abc (untouched), pub=1 and w=7: %r" % sent
                if "/sub/dir/pic.png" not in mock.hits: return False, "an image added after pushState should be fetched from /sub/dir/pic.png: %r" % [x for x in mock.hits if "pic" in x]
                return True, "layout reads (stale first, exact later), document.cookie via the jar with HttpOnly protected, an image after pushState fetched relative to the new URL"
            js_case("browserjsm6", "jsm6.html", None, "NTOS: js m6 done", 60, chk)

        if want("browsercss2"):                        # gradients, inline SVG, aspect-ratio
            def chk(text, img):
                F = lambda c, run=40: find_color(img, c, min_run=run)
                R, B, Cy, Mg, O, Gr, A, P = F((255, 0, 0), 140), F((0, 0, 255), 140), F((0, 255, 255), 40), F((255, 0, 255), 40), F((255, 128, 0), 50), F((0, 160, 0), 12), F((0, 128, 255), 190), F((128, 0, 255), 190)
                if not (R and B): return False, "linear-gradient(to right, red 50%, blue 50%) should paint a red and a blue half: %r %r" % (R, B)
                if R[1] != B[1] or B[0] - R[0] < 140 or B[0] - R[0] > 160: return False, "the two halves should sit side by side: red %r blue %r" % (R, B)
                if not (Cy and Mg): return False, "radial-gradient should paint a cyan centre and a magenta ring: %r %r" % (Cy, Mg)
                if not O or not Gr: return False, "svg shapes missing: orange rect %r green circle %r" % (O, Gr)
                if Gr[0] - O[0] < 40: return False, "the svg circle belongs to the right of the rect (viewBox scaled 2x): %r %r" % (O, Gr)
                if not A or not P: return False, "aspect-ratio boxes missing: %r %r" % (A, P)
                if P[1] - A[1] != 100: return False, "aspect-ratio: 2/1 with width 200px should be 100px tall: blue at %r, next block at %r" % (A, P)
                return True, "gradients (linear and radial), inline SVG (rect, circle, viewBox scaling) and aspect-ratio render as expected"
            js_case("browsercss2", "css2.html", None, "NTOS: browser page ready", 40, chk)

        if want("browsersvgimg"):                      # <img src=x.svg>, background-image: url(x.svg), SVG gradient fills
            def chk(text, img):
                F = lambda c, run=20: find_color(img, c, min_run=run)
                R, B, G, Y, M = F((255, 0, 0), 150), F((0, 0, 255), 25), F((0, 255, 0), 50), F((255, 255, 0), 50), F((255, 0, 255), 50)
                if not R: return False, "the SVG <img> (160x80, red) is missing"
                if not B: return False, "the SVG background-image (blue 30x20) is missing"
                if B[1] - R[1] < 70: return False, "the background div sits below the image: red at %r, blue at %r" % (R, B)
                if not M: return False, "url(img/bg2.svg) in /css/bgx.css should resolve against /css/ (/css/img/bg2.svg): the magenta 60x20 background is missing"
                O, Ow = F((255, 128, 0), 20), F((255, 128, 0), 45)
                if not O or Ow: return False, "the clipPath (circle r=15) should leave an orange disc at most 30px wide, not the 60px rect: %r %r" % (O, Ow)
                if not (G and Y): return False, "the gradient halves (green, yellow) are missing: %r %r" % (G, Y)
                if Y[0] - G[0] < 55 or Y[0] - G[0] > 65 or G[1] != Y[1]: return False, "green then yellow side by side, 60px apart: %r %r" % (G, Y)
                return True, "an SVG <img> and a background SVG render, a linearGradient fill gives its two hard-stop halves, and a clipPath cuts a rect to a disc"
            js_case("browsersvgimg", "svgimg.html", None, "NTOS: browser page ready", 40, chk)

        if want("browserjsnav"):                       # M4: FormData/URLSearchParams, pushState and popstate (no reload), form.submit(), location.replace, a script cannot leave the site
            def chk(text, img):
                C = lambda c: find_color(img, c, min_run=40)
                if "NTOS: js fd q=hi&c=on&s=y 3" not in text: return False, "FormData of the form is wrong"
                if "NTOS: js echo echo:a=1+2" not in text: return False, "a URLSearchParams body should go out urlencoded"
                if "NTOS: js pushed /jsnav.html?pushed=1 2" not in text: return False, "pushState did not update location/history.length"
                i = text.find("NTOS: js popstate {\"n\":1}")
                if i < 0 and "NTOS: js popstate null /jsnav.html" not in text: return False, "history.back() should have fired popstate"
                if "NTOS: js popstate null /jsnav.html" not in text: return False, "popstate after back should show state null at /jsnav.html"
                pop = text.find("NTOS: js popstate")
                if text[:pop].count("NTOS: browser navigate") != 1: return False, "going back over a pushState entry reloaded the page"
                if "NTOS: js page2 ?q=hi&c=on&s=y" not in text: return False, "form.submit() should have sent the form to /jsnav2.html"
                if "NTOS: js page3 /jsnav3.html" not in text: return False, "location.replace('/jsnav3.html') did not load page 3"
                if "NTOS: browser blocked script navigation" not in text: return False, "a script navigating to another site must be blocked"
                if not C((255, 0, 255)) or C((0, 255, 255)): return False, "the last page (magenta) should be on screen"
                return True, "FormData, urlencoded bodies, pushState + back (popstate, no reload), form.submit(), location.replace; cross-site navigation blocked"
            js_case("browserjsnav", "jsnav.html", None, "NTOS: browser blocked script navigation", 60, chk)

        if want("browserjskeys"):                       # M6: keydown preventDefault stops the key, so does beforeinput; keypress fires for the keys that got through
            subprocess.run([sys.executable, str(ROOT / "build.py"), "addons"], check=True, capture_output=True)
            npk = (ROOT / "build" / "addons" / "JAVASCRI.NPK").read_bytes()
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserjskeys.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/jskeys.html", bimg,
                             {"ADDONS/JAVASCRI.NPK": npk, "CONFIG/addons.conf": b"javascript=/disk/ADDONS/JAVASCRI.NPK" + bytes([10])})
                for kind in ("bios-floppy", "uefi"):
                    shot = ROOT / "build" / "qemu" / f"browserjskeys-{kind}.ppm"
                    state = {"done": False}
                    logp = Path(tmp) / f"browserjskeys-{kind}.log"

                    def drive(m, shot=shot, state=state, logp=logp, kind=kind):
                        def waitlog(s, secs):
                            end = time.time() + secs * (2 if kind == "uefi" else 1)
                            while time.time() < end and s not in logp.read_text(errors="replace"):
                                time.sleep(0.25)
                        waitlog("NTOS: js start", 40)
                        time.sleep(3.0)
                        m.screendump(shot)
                        red = find_color(read_ppm(shot), (255, 0, 0), min_run=40)
                        if red:
                            m.move_abs(red[0] + 20, red[1] + 10)
                            time.sleep(0.4)
                            m.click()
                            time.sleep(0.5)
                            m.cmd("sendkey tab", 0.4)               # the text field
                            m.type("axbzc")
                            waitlog("NTOS: js input abc", 20)
                            time.sleep(1.5)
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 200, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserjskeys-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        L = [l.split("NTOS: js ", 1)[1] for l in text.splitlines() if "NTOS: js " in l]
                        inputs = [l for l in L if l.startswith("input ")]
                        if "NTOS: js start" not in text: ok, info = False, "the script process did not start"
                        elif inputs != ["input a", "input ab", "input abc"]: ok, info = False, "keydown/beforeinput cancelling: the field should have gone a, ab, abc: %r" % inputs
                        elif [l for l in L if l.startswith("press ")] != ["press a 97", "press b 98", "press z 122", "press c 99"]: ok, info = False, "keypress should fire for a, b, z, c (x was cancelled at keydown): %r" % [l for l in L if l.startswith("press ")]
                        else: ok, info = True, "keydown preventDefault stopped x, beforeinput preventDefault stopped z, keypress fired for the rest"
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser JavaScript cancelable keys {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserjsform"):                       # M3: typing fires input events, keys fire keydown, Enter fires submit and preventDefault holds the form back
            subprocess.run([sys.executable, str(ROOT / "build.py"), "addons"], check=True, capture_output=True)
            npk = (ROOT / "build" / "addons" / "JAVASCRI.NPK").read_bytes()
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserjsform.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/jsform.html", bimg,
                             {"ADDONS/JAVASCRI.NPK": npk, "CONFIG/addons.conf": b"javascript=/disk/ADDONS/JAVASCRI.NPK" + bytes([10])})
                for kind in ("bios-floppy", "uefi"):
                    shots = {k: ROOT / "build" / "qemu" / f"browserjsform-{kind}-{k}.ppm" for k in ("start", "typed", "sent")}
                    state = {"done": False}
                    logp = Path(tmp) / f"browserjsform-{kind}.log"

                    def drive(m, shots=shots, state=state, logp=logp, kind=kind):
                        def waitlog(s, secs):
                            end = time.time() + secs * (2 if kind == "uefi" else 1)
                            while time.time() < end and s not in logp.read_text(errors="replace"):
                                time.sleep(0.25)
                        waitlog("NTOS: js start", 40)
                        time.sleep(3.0)
                        m.screendump(shots["start"])
                        red = find_color(read_ppm(shots["start"]), (255, 0, 0), min_run=40)
                        if red:
                            m.move_abs(red[0] + 20, red[1] + 10)
                            time.sleep(0.4)
                            m.click()
                            time.sleep(0.5)
                            m.cmd("sendkey tab", 0.4)               # the first control: the text field
                            m.type("hi")
                            waitlog("NTOS: js input hi", 15)
                            time.sleep(1.5)
                            m.screendump(shots["typed"])
                            m.cmd("sendkey ret", 0.4)               # Enter in the field: submit, vetoed by the page
                            waitlog("NTOS: js submit prevented", 15)
                            time.sleep(2.0)
                            m.screendump(shots["sent"])
                            m.cmd("sendkey ret", 0.4)               # the second Enter: the handler lets it through
                            waitlog("NTOS: browser form get", 15)
                            time.sleep(1.0)
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 200, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserjsform-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        seen = lambda k, c: find_color(read_ppm(shots[k]), c, min_run=40)
                        if "NTOS: js start" not in text: ok, info = False, "the script process did not start"
                        elif not seen("start", (255, 0, 0)): ok, info = False, "start: the red box is missing"
                        elif "NTOS: js input hi" not in text or not seen("typed", (0, 255, 0)): ok, info = False, "typing 'hi' should have fired input events and turned the box green"
                        elif "NTOS: js key h" not in text or "NTOS: js key Enter" not in text: ok, info = False, "keydown events for h and Enter are missing"
                        elif "NTOS: js submit prevented" not in text or text.find("NTOS: browser form get") != -1 and text.find("NTOS: browser form get") < text.find("NTOS: js submit prevented"): ok, info = False, "the first submit event should have been vetoed (no form request before it)"
                        elif "NTOS: js submit allowed" not in text or "NTOS: browser form get" not in text: ok, info = False, "the second submit (not prevented) should have been sent"
                        elif not seen("sent", (0, 255, 255)): ok, info = False, "the submit handler's change (cyan) was not applied"
                        else: ok, info = True, "typing fired input events and keydown, Enter fired submit, preventDefault held the form back, a script set the field and style, the next Enter went through"
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser JavaScript form events {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserjsoff"):                        # without the add-on a page with scripts just loads: nothing starts, the box stays red
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserjsoff.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/js.html", bimg)
                shot = ROOT / "build" / "qemu" / "browserjsoff.ppm"
                state = {"done": False}
                logp = Path(tmp) / "browserjsoff-bios-floppy.log"

                def drive(m):
                    end = time.time() + 45
                    while time.time() < end and "NTOS: browser page ready" not in logp.read_text(errors="replace"):
                        time.sleep(0.25)
                    time.sleep(3.0)
                    m.screendump(shot)
                    state["done"] = True
                text, err = boot("bios-floppy", bimg, 2, a.timeout or 120, tmp, lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                 a.verbose, "browserjsoff-bios-floppy", script=(r"NTOS: browser navigate", drive), cpu="max")
                ok = state["done"] and "NTOS: js" not in text and "NTOS: browser scripts off" in text and find_color(read_ppm(shot), (255, 0, 0), min_run=40) is not None                     and find_color(read_ppm(shot), (0, 255, 0), min_run=40) is None
                report("browser without the JavaScript add-on: scripts are ignored, nothing starts", ok,
                       "page with scripts loaded, no script process, box still red" if ok else "unexpected: %r" % [l for l in text.splitlines() if "js" in l][:4], text, err)
            finally:
                mock.close()

        if want("browsertls"):                          # a self-signed HTTPS site: the "connection not private" page, nothing sent to the site
            import socket, ssl, threading
            crt, key = Path(tmp) / "bad.crt", Path(tmp) / "bad.key"
            openssl = shutil.which("openssl") or "C:/Program Files/Git/usr/bin/openssl.exe"
            gen = subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", str(key), "-out", str(crt), "-days", "2", "-subj", "/CN=10.0.2.2"],
                                 capture_output=True)
            if gen.returncode != 0:
                report("browser tls error page", False, "openssl could not make a test certificate: %s" % gen.stderr.decode(errors="replace")[-200:], "", "")
            else:
                sctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
                sctx.load_cert_chain(str(crt), str(key))
                srv = socket.socket()
                srv.bind(("0.0.0.0", 0))
                srv.listen(5)
                srv.settimeout(0.5)
                tls_state = {"hello": 0, "request": 0, "stop": False}

                def serve():
                    while not tls_state["stop"]:
                        try:
                            c, _ = srv.accept()
                        except OSError:
                            continue
                        tls_state["hello"] += 1
                        try:
                            c.settimeout(3)
                            t = sctx.wrap_socket(c, server_side=True)
                            if t.recv(1):
                                tls_state["request"] += 1
                            t.close()
                        except Exception:
                            pass
                        c.close()
                th = threading.Thread(target=serve, daemon=True)
                th.start()
                try:
                    bimg = Path(tmp) / "ntos-browsertls.img"
                    with_cmdline(IMG, f"browsertest=https://10.0.2.2:{srv.getsockname()[1]}/", bimg)
                    for kind in ("bios-floppy", "uefi"):
                        shot = ROOT / "build" / "qemu" / f"browsertls-{kind}.ppm"
                        state = {"done": False}
                        logp = Path(tmp) / f"browsertls-{kind}.log"

                        def drive(m, shot=shot, state=state):
                            end = time.time() + 45
                            while time.time() < end and "NTOS: browser error" not in logp.read_text(errors="replace"):
                                time.sleep(0.25)
                            time.sleep(1.5)
                            m.screendump(shot)
                            state["done"] = True
                        text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                         lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                         a.verbose, f"browsertls-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                        ok, info = False, "the test script did not finish"
                        if state["done"]:
                            if "NTOS: browser error TLS: " not in text: ok, info = False, "the failed handshake should give a TLS error: %r" % [l for l in text.splitlines() if "browser error" in l]
                            elif tls_state["hello"] == 0: ok, info = False, "the site never saw the connection"
                            elif tls_state["request"]: ok, info = False, "the browser sent a request over the untrusted connection"
                            else: ok, info = True, "an untrusted certificate stops the load (TLS error reported, no request sent to the site)"
                        if ok and ("FAIL" in text or "PANIC" in text):
                            ok, info = False, "error line in serial output"
                        report(f"browser tls error page {kind} smp=2", ok, info, text, err)
                finally:
                    tls_state["stop"] = True
                    srv.close()

        if want("browserctx"):                          # right-click on a link: "Copy link address" (pasted into the address bar), "Open link in new tab"
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserctx.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/ctx.html", bimg)
                for kind in ("bios-floppy", "uefi"):
                    shot = ROOT / "build" / "qemu" / f"browserctx-{kind}.ppm"
                    state = {"done": False}
                    logp = Path(tmp) / f"browserctx-{kind}.log"
                    hits0 = mock.hits.count("/tabs2.html")

                    def count(pat):
                        return len(re.findall("^" + re.escape(pat), logp.read_text(errors="replace"), re.M))

                    def wait(pat, n, secs=45):
                        end = time.time() + secs
                        while time.time() < end and count(pat) < n: time.sleep(0.25)
                        time.sleep(1.0)

                    def rclick(m, x, y):
                        m.move_abs(x, y)
                        time.sleep(0.4)
                        for down in (True, False):
                            m.qmp("input-send-event", {"events": [{"type": "btn", "data": {"down": down, "button": "right"}}]})
                            time.sleep(0.2)
                        time.sleep(0.3)

                    def drive(m, shot=shot, state=state):
                        wait("NTOS: browser page ready", 1)
                        rclick(m, 65, 140)
                        state["menu1"] = count("NTOS: browser context menu")
                        m.screendump(shot)
                        m.move_abs(85, 140 + 92)                      # Copy link address
                        time.sleep(0.4)
                        m.click()
                        time.sleep(0.5)
                        m.cmd("sendkey ctrl-l", 0.4)
                        m.cmd("sendkey ctrl-v", 0.4)
                        m.cmd("sendkey ret", 0.5)
                        wait("NTOS: browser page ready", 2)
                        m.cmd("sendkey alt-left", 0.5)
                        wait("NTOS: browser page ready", 3)
                        rclick(m, 65, 140)
                        m.move_abs(85, 140 + 66)                      # Open link in new tab
                        time.sleep(0.4)
                        m.click()
                        wait("NTOS: browser page ready", 4)
                        m.screendump(shot.with_name(shot.stem + "-tab.ppm"))
                        state["tabs"] = count("NTOS: browser tab new")
                        m.cmd("sendkey ctrl-w", 0.5)                      # back to the first tab (loaded again)
                        wait("NTOS: browser page ready", 5)
                        t1 = mock.hits.count("/tabs1.html")
                        m.move_abs(65, 176)                               # the target=_blank link
                        time.sleep(0.4)
                        m.click()
                        wait("NTOS: browser page ready", 6)
                        state["blank"] = mock.hits.count("/tabs1.html") - t1
                        state["tabs2"] = count("NTOS: browser tab new")
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserctx-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        got = mock.hits.count("/tabs2.html") - hits0
                        if state.get("menu1", 0) < 1: ok, info = False, "a right-click on the link did not open the menu"
                        elif got < 2: ok, info = False, "Copy link address (pasted) and Open link in new tab should each fetch /tabs2.html: saw %d" % got
                        elif "NTOS: browser tab new" not in text: ok, info = False, "Open link in new tab did not open a tab"
                        elif state.get("blank", 0) < 1 or state.get("tabs2", 0) <= state.get("tabs", 0): ok, info = False, "a target=_blank link should open its page in a new tab (fetches %r, tabs %r -> %r)" % (state.get("blank"), state.get("tabs"), state.get("tabs2"))
                        else: ok, info = True, "right-click opened the menu; Copy link address then paste opened /tabs2.html, Open link in new tab opened it in a new tab, a target=_blank link did too"
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser context menu {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browsermonkey"):                      # 2000 random clicks, keys and wheel events (fixed seed): no PANIC, no hang, the browser still navigates
            import random
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browsermonkey.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/monkey.html", bimg)
                kind = "bios-floppy"
                state = {"done": False, "n": 0}
                logp = Path(tmp) / f"browsermonkey-{kind}.log"

                def count(pat):
                    return len(re.findall("^" + re.escape(pat), logp.read_text(errors="replace"), re.M))

                def drive(m, state=state):
                    end = time.time() + 60
                    while time.time() < end and count("NTOS: browser page ready") < 1: time.sleep(0.25)
                    time.sleep(1.5)
                    rnd = random.Random(0x4d4f4e4b)
                    keys = ["ctrl-t", "ctrl-w", "ctrl-tab", "ctrl-h", "ctrl-j", "ctrl-b", "ctrl-d", "ctrl-f", "ctrl-equal", "ctrl-minus", "ctrl-0",
                            "f5", "alt-left", "alt-right", "esc", "ret", "tab", "shift-tab", "pgdn", "pgup", "home", "end", "up", "down", "left", "right",
                            "backspace", "delete", "spc", "a", "h", "t", "slash", "ctrl-a", "ctrl-c", "ctrl-v", "ctrl-l"]
                    for i in range(2000):
                        r = rnd.random()
                        x, y = rnd.randint(4, 1019), rnd.randint(60, 700)         # inside the window; the taskbar stays out of reach
                        if r < 0.40:
                            m.move_abs(x, y)
                            btn = rnd.choice(["left", "left", "left", "right", "middle"])
                            for down in (True, False):
                                m.qmp("input-send-event", {"events": [{"type": "btn", "data": {"down": down, "button": btn}}]})
                        elif r < 0.60:
                            m.move_abs(x, y)
                            m.qmp("input-send-event", {"events": [{"type": "btn", "data": {"down": True, "button": rnd.choice(["wheel-up", "wheel-down"])}},
                                                                  {"type": "btn", "data": {"down": False, "button": "wheel-up"}}]})
                        else:
                            k = rnd.choice(keys)
                            m.cmd("sendkey " + k, 0)
                        state["n"] = i + 1
                        time.sleep(0.02)
                        if i % 100 == 99:
                            t = logp.read_text(errors="replace")
                            if "PANIC" in t or "FAIL" in t: return
                    for _ in range(8): m.cmd("sendkey esc", 0.3)                  # every layer (context menu, popup, panels, find, address box) closes on its own Esc
                    m.cmd("sendkey ctrl-l", 0.5)
                    m.cmd("sendkey ctrl-a", 0.3)
                    m.type(f"http://10.0.2.2:{mock.port}/monkeyend.html")          # no underscore: the typed shifted key is dropped after the monkey run
                    m.cmd("sendkey ret", 0.5)
                    end = time.time() + 30
                    while time.time() < end and not any(p.startswith(("/monkey_end.html", "/monkeyend.html")) for p in mock.hits): time.sleep(0.25)
                    m.screendump(ROOT / "build" / "qemu" / "browsermonkey-end.ppm")
                    state["done"] = True
                text, err = boot(kind, bimg, 2, a.timeout or 600, tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                 a.verbose, f"browsermonkey-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                ok, info = False, f"the monkey stopped after {state['n']} of 2000 actions"
                if state["done"]:
                    if any(p.startswith(("/monkey_end.html", "/monkeyend.html")) for p in mock.hits): ok, info = True, "2000 random clicks, keys and wheel events; the browser still navigated afterwards"
                    else: info = "the browser did not navigate after the monkey"
                if ok and ("FAIL" in text or "PANIC" in text): ok, info = False, "error line in serial output"
                report(f"browser monkey {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browsertabreopen"):                   # Ctrl+Shift+T brings back the last closed tab (URL and history); nothing left to bring back does nothing
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browsertabreopen.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/tabs1.html", bimg)
                kind = "bios-floppy"
                state = {"done": False}
                logp = Path(tmp) / f"browsertabreopen-{kind}.log"

                def count(pat):
                    return len(re.findall("^" + re.escape(pat), logp.read_text(errors="replace"), re.M))

                def wait(pat, n, secs=45):
                    end = time.time() + secs
                    while time.time() < end and count(pat) < n: time.sleep(0.25)
                    time.sleep(1.0)

                def drive(m, state=state):
                    wait("NTOS: browser page ready", 1)
                    m.cmd("sendkey ctrl-t", 0.8)
                    m.type(f"http://10.0.2.2:{mock.port}/tabs2.html")
                    m.cmd("sendkey ret", 0.5)
                    wait("NTOS: browser page ready", 2)
                    m.cmd("sendkey ctrl-w", 1.0)                                 # tabs2 closes, tabs1 is back
                    state["h1"] = mock.hits.count("/tabs2.html")
                    m.cmd("sendkey ctrl-shift-t", 1.0)
                    wait("NTOS: browser page ready", 4)
                    state["reopened"] = count("NTOS: browser tab reopened")
                    state["h2"] = mock.hits.count("/tabs2.html")
                    m.cmd("sendkey ctrl-shift-t", 1.0)                           # nothing more to bring back
                    state["again"] = count("NTOS: browser tab reopened")
                    state["done"] = True
                text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                 a.verbose, f"browsertabreopen-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                ok, info = False, "the test script did not finish"
                if state["done"]:
                    if state["reopened"] != 1: ok, info = False, "Ctrl+Shift+T did not reopen the closed tab (%d)" % state["reopened"]
                    elif state["h2"] <= state["h1"]: ok, info = False, "the reopened tab did not load its page"
                    elif state["again"] != 1: ok, info = False, "a second Ctrl+Shift+T with nothing closed reopened something"
                    else: ok, info = True, "the closed tab came back and loaded its page; a second Ctrl+Shift+T did nothing"
                if ok and ("FAIL" in text or "PANIC" in text): ok, info = False, "error line in serial output"
                report(f"browser tab reopen {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browsersession"):                     # the last session is offered on the start page: one click opens its tabs (the others load when shown); the open tabs are written every 30 s
            mock = MockWeb()
            try:
                for variant in ("on", "off"):
                    base = f"http://10.0.2.2:{mock.port}"
                    sess = f"{base}/tabs1.html\tSeed one\n{base}/tabs2.html\tSeed two\n{base}/ctx.html\tSeed three\nftp://evil/x\tbad\n".encode()
                    files = {"CONFIG/session.txt": sess}
                    if variant == "off": files["CONFIG/browser.conf"] = b"history=0\n"
                    bimg = Path(tmp) / f"ntos-browsersession-{variant}.img"
                    with_cmdline(IMG, f"browsertest=bookmarks:{base}/scrollbox.html", bimg, files)
                    kind = "bios-floppy"
                    del mock.hits[:]
                    shot = ROOT / "build" / "qemu" / f"browsersession-{variant}.ppm"
                    state = {"done": False}
                    logp = Path(tmp) / f"browsersession-{variant}-{kind}.log"

                    def count(pat):
                        return len(re.findall("^" + re.escape(pat), logp.read_text(errors="replace"), re.M))

                    def drive(m, state=state, variant=variant, shot=shot):
                        time.sleep(1.5)
                        m.screendump(shot)
                        m.move_abs(400, 188)                                     # the "Restore last session" line
                        time.sleep(0.5)
                        m.click()
                        time.sleep(4.0)
                        state["h1"] = len([h for h in mock.hits if h.startswith("/tabs1.html")])
                        state["h2"] = len([h for h in mock.hits if h.startswith("/tabs2.html")])
                        if variant == "on":
                            m.cmd("sendkey ctrl-tab", 3.0)                       # the second tab loads now
                            state["h2b"] = len([h for h in mock.hits if h.startswith("/tabs2.html")])
                            time.sleep(33)                                       # the 30 s write
                        state["restored"] = count("NTOS: browser session restored")
                        state["done"] = True
                    SNAPSHOT = "off"
                    try:
                        text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                         lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                         a.verbose, f"browsersession-{variant}-{kind}", script=(r"NTOS: browser start page", drive), cpu="max")
                        import fatcheck
                        errs, tree, _ = fatcheck.check(bimg.read_bytes(), strict=False)
                    finally:
                        SNAPSHOT = "on"
                    sf = [v for k, v in tree.items() if k.lower().endswith("session.txt") and v is not None] if state["done"] else []
                    body = bytes(sf[0]).decode("latin-1") if sf else ""
                    ok, info = False, "the test script did not finish"
                    if state["done"] and variant == "on":
                        if state["restored"] != 1: ok, info = False, "the offer was not taken (no restore log line)"
                        elif state["h1"] != 1 or state["h2"] != 0: ok, info = False, "the first tab should load at once and the others not (tabs1 %d, tabs2 %d)" % (state["h1"], state["h2"])
                        elif state["h2b"] != 1: ok, info = False, "the second tab did not load when switched to"
                        elif "tabs1" not in body or "ftp:" in body or body.count(chr(10)) != 3: ok, info = False, "session.txt after 30 s is wrong: %r" % body[:200]
                        else: ok, info = True, "one click restored 3 tabs (first loaded, others on demand; the bad line was dropped); the 30 s write kept them"
                    elif state["done"]:
                        if state["restored"] or state["h1"]: ok, info = False, "history=0 must not offer a session"
                        elif body != sess.decode("latin-1"): ok, info = False, "history=0 must not write session.txt"
                        else: ok, info = True, "history=0: no offer, session.txt untouched"
                    if ok and ("FAIL" in text or "PANIC" in text): ok, info = False, "error line in serial output"
                    report(f"browser session {variant} {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserpdf"):                         # Ctrl+P: the page is saved as /disk/<title>.pdf (cleaned name, never overwritten: -1), the status line says so
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserpdf.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/pdf.html", bimg)
                kind = "bios-floppy"
                state = {"done": False}
                logp = Path(tmp) / f"browserpdf-{kind}.log"
                shot = ROOT / "build" / "qemu" / f"browserpdf-{kind}.ppm"

                def count(pat):
                    return len(re.findall("^" + re.escape(pat), logp.read_text(errors="replace"), re.M))

                def wait(pat, n, secs=60):
                    end = time.time() + secs
                    while time.time() < end and count(pat) < n: time.sleep(0.25)
                    time.sleep(1.0)

                def drive(m, state=state):
                    wait("NTOS: browser page ready", 1)
                    time.sleep(2.0)                                              # the image arrives
                    m.cmd("sendkey ctrl-p", 1.0)
                    wait("NTOS: browser printed pdf", 1, 90)
                    m.screendump(shot)
                    m.cmd("sendkey ctrl-p", 1.0)
                    wait("NTOS: browser printed pdf", 2, 40)
                    for _ in range(12):                                          # keep printing: the small /disk fills up, and the last try must fail cleanly
                        if count("NTOS: browser print failed full"): break
                        n0 = count("NTOS: browser printed pdf")
                        m.cmd("sendkey ctrl-p", 1.0)
                        end = time.time() + 40
                        while time.time() < end and count("NTOS: browser printed pdf") == n0 and not count("NTOS: browser print failed full"): time.sleep(0.25)
                    m.screendump(shot.with_name(shot.stem + "-last.ppm"))
                    state["done"] = True
                text, err = boot(kind, bimg, 2, a.timeout or 240, tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                 a.verbose, f"browserpdf-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                ok, info = False, "the test script did not finish"
                names = re.findall(r"^NTOS: browser printed pdf (.+\.pdf) (\d+)", logp.read_text(errors="replace"), re.M)
                if state["done"]:
                    if len(names) < 2: ok, info = False, "Ctrl+P did not print twice (%r)" % names
                    elif names[0][0] != "Report Q1.pdf": ok, info = False, "the first file should be 'Report Q1.pdf' (the title, cleaned), not %r" % names[0][0]
                    elif names[1][0] != "Report Q1-1.pdf": ok, info = False, "a second print must not overwrite: expected 'Report Q1-1.pdf', got %r" % names[1][0]
                    elif int(names[0][1]) < 2: ok, info = False, "the page should take at least two PDF pages (%s)" % names[0][1]
                    elif not count("NTOS: browser print failed full"): ok, info = False, "the disk never reported full after %d prints" % len(names)
                    else: ok, info = True, "Ctrl+P saved %s (%s pages), then %s without overwriting; after %d files the full disk was refused cleanly" % (names[0][0], names[0][1], names[1][0], len(names))
                if ok and ("FAIL" in text or "PANIC" in text): ok, info = False, "error line in serial output"
                report(f"browser print to pdf {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserstack"):                       # a dropdown goes over a later sibling with a smaller z-index; a position:sticky bar stays at the top while scrolling
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserstack.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/stack.html", bimg)
                kind = "bios-floppy"
                shots = {k: ROOT / "build" / "qemu" / f"browserstack-{k}.ppm" for k in ("top", "scrolled")}
                state = {"done": False}
                logp = Path(tmp) / f"browserstack-{kind}.log"

                def drive(m, state=state):
                    end = time.time() + 45
                    while time.time() < end and "NTOS: browser page ready" not in logp.read_text(errors="replace"): time.sleep(0.25)
                    time.sleep(1.5)
                    m.screendump(shots["top"])
                    for _ in range(3): m.cmd("sendkey pgdn", 0.4)
                    time.sleep(1.0)
                    m.screendump(shots["scrolled"])
                    state["done"] = True
                text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                 a.verbose, f"browserstack-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                ok, info = False, "the test script did not finish"
                if state["done"]:
                    top, sc = read_ppm(shots["top"]), read_ppm(shots["scrolled"])
                    red_top, red_sc = find_color(top, (255, 0, 0), min_run=100), find_color(sc, (255, 0, 0), min_run=100)
                    green_sc = find_color(sc, (0, 200, 0), min_run=100)
                    if red_top is None: ok, info = False, "the dropdown (z-index 100 in a plain relative wrapper) is hidden under the later z-index:1 sibling"
                    elif red_sc is not None: ok, info = False, "the dropdown did not scroll away"
                    elif green_sc is None or not 113 <= green_sc[1] <= 145: ok, info = False, "the sticky bar is not at the top of the page after scrolling: %r" % (green_sc,)
                    else: ok, info = True, "the dropdown is over the later z-index:1 sibling; the sticky bar stays at the top while scrolling"
                if ok and ("FAIL" in text or "PANIC" in text): ok, info = False, "error line in serial output"
                report(f"browser stacking and sticky {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browseranim"):                        # an animated GIF changes frame while it is on screen
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browseranim.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/anim.html", bimg)
                kind = "bios-floppy"
                shots = [ROOT / "build" / "qemu" / f"browseranim-{i}.ppm" for i in range(8)]
                state = {"done": False}
                logp = Path(tmp) / f"browseranim-{kind}.log"

                def drive(m, state=state):
                    end = time.time() + 45
                    while time.time() < end and "NTOS: browser page ready" not in logp.read_text(errors="replace"): time.sleep(0.25)
                    time.sleep(1.0)
                    for p in shots:
                        m.screendump(p)
                        time.sleep(0.12)
                    state["done"] = True
                text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                 a.verbose, f"browseranim-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                ok, info = False, "the test script did not finish"
                if state["done"]:
                    seen_r = sum(1 for p in shots if find_color(read_ppm(p), (255, 0, 0), min_run=100) is not None)
                    seen_g = sum(1 for p in shots if find_color(read_ppm(p), (0, 255, 0), min_run=100) is not None)
                    if not seen_r or not seen_g: ok, info = False, "the GIF shows one frame only: red in %d of 8 shots, green in %d" % (seen_r, seen_g)
                    else: ok, info = True, "the animated GIF alternates its frames on screen (red in %d, green in %d of 8 shots)" % (seen_r, seen_g)
                if ok and ("FAIL" in text or "PANIC" in text): ok, info = False, "error line in serial output"
                report(f"browser animated gif {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browseranimhide"):                    # minimise stops the GIF ticks (log line from the browser), restoring from the taskbar resumes them
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browseranimhide.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/anim.html", bimg)
                kind = "bios-floppy"
                shots = [ROOT / "build" / "qemu" / f"browseranimhide-{i}.ppm" for i in range(6)]
                state = {"done": False}
                logp = Path(tmp) / f"browseranimhide-{kind}.log"

                def drive(m, state=state):
                    def logtext(): return logp.read_text(errors="replace")
                    def wait(pat, secs=60):
                        end = time.time() + secs
                        while time.time() < end and pat not in logtext(): time.sleep(0.25)
                    wait("NTOS: browser page ready", 90)
                    time.sleep(1.0)
                    m.screendump(ROOT / "build" / "qemu" / "browseranimhide-before.ppm")
                    m.move_abs(863, 49)                      # the window's minimise button
                    time.sleep(0.4)
                    m.click()
                    wait("NTOS: browser animations paused")
                    time.sleep(1.0)
                    m.screendump(ROOT / "build" / "qemu" / "browseranimhide-hidden.ppm")
                    m.move_abs(160, 742)                      # its taskbar button
                    time.sleep(0.4)
                    m.click()
                    wait("NTOS: browser animations resumed")
                    time.sleep(1.0)
                    for p in shots:
                        m.screendump(p)
                        time.sleep(0.12)
                    state["done"] = True
                text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                 a.verbose, f"browseranimhide-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                ok, info = False, "the test script did not finish"
                if state["done"]:
                    seen_r = sum(1 for p in shots if find_color(read_ppm(p), (255, 0, 0), min_run=100) is not None)
                    seen_g = sum(1 for p in shots if find_color(read_ppm(p), (0, 255, 0), min_run=100) is not None)
                    if "NTOS: browser animations paused" not in text: ok, info = False, "minimising did not pause the animations"
                    elif "NTOS: browser animations resumed" not in text: ok, info = False, "restoring did not resume them"
                    elif not seen_r or not seen_g: ok, info = False, "after restoring the GIF shows one frame only: red in %d of 6, green in %d" % (seen_r, seen_g)
                    else: ok, info = True, "minimise paused the GIF ticks, restore resumed them (red in %d, green in %d of 6 shots)" % (seen_r, seen_g)
                if ok and ("FAIL" in text or "PANIC" in text): ok, info = False, "error line in serial output"
                report(f"browser animations hidden {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserfavicon"):                      # <link rel=icon> shows in the tab strip, for the tab on screen and for one in the background
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserfavicon.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/icon.html", bimg)
                for kind in ("bios-floppy", "uefi"):
                    shots = {k: ROOT / "build" / "qemu" / f"browserfavicon-{k}-{kind}.ppm" for k in ("bg", "live", "single")}
                    state = {"done": False}
                    logp = Path(tmp) / f"browserfavicon-{kind}.log"
                    hits0 = mock.hits.count("/pic.png")

                    def count(pat):
                        return len(re.findall("^" + re.escape(pat), logp.read_text(errors="replace"), re.M))

                    def wait(pat, n, secs=45):
                        end = time.time() + secs
                        while time.time() < end and count(pat) < n: time.sleep(0.25)
                        time.sleep(1.5)

                    def drive(m, shots=shots, state=state):
                        wait("NTOS: browser page ready", 1)
                        m.screendump(shots["single"])                    # one tab: no strip yet
                        m.cmd("sendkey ctrl-t", 1.0)                     # the icon page goes to the background
                        m.screendump(shots["bg"])
                        m.cmd("sendkey ctrl-tab", 0.5)                   # back: loaded again, the icon is the live page's
                        wait("NTOS: browser page ready", 2)
                        m.screendump(shots["live"])
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserfavicon-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        def icon_in_strip(path):
                            f = find_color(read_ppm(path), (255, 0, 255), min_run=10)
                            return f is not None and 113 <= f[1] <= 141
                        if mock.hits.count("/pic.png") - hits0 < 1: ok, info = False, "the icon was never fetched"
                        elif icon_in_strip(shots["single"]): ok, info = False, "with one tab there is no strip"
                        elif not icon_in_strip(shots["bg"]): ok, info = False, "the background tab's favicon (magenta, 16 px) is missing in the strip"
                        elif not icon_in_strip(shots["live"]): ok, info = False, "the favicon of the tab on screen is missing in the strip"
                        else: ok, info = True, "<link rel=icon> was fetched; its 16x16 icon shows in the strip for a background tab and for the tab on screen"
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser favicon {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserzoomsite"):                     # zoom is per site (host:port), remembered in /config/zoom.txt
            mockA, mockB = MockWeb(), MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserzoomsite.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mockA.port}/zoom.html", bimg)
                kind = "bios-floppy"
                names = ("a100", "a150", "b", "aback")
                shots = {k: ROOT / "build" / "qemu" / f"browserzoomsite-{k}.ppm" for k in names}
                state = {"done": False}
                logp = Path(tmp) / f"browserzoomsite-{kind}.log"

                def count(pat):
                    return len(re.findall("^" + re.escape(pat), logp.read_text(errors="replace"), re.M))

                def wait(pat, n, secs=45):
                    end = time.time() + secs
                    while time.time() < end and count(pat) < n: time.sleep(0.25)
                    time.sleep(1.0)

                def drive(m, state=state):
                    wait("NTOS: browser page ready", 1)
                    m.screendump(shots["a100"])
                    for _ in range(3): m.cmd("sendkey ctrl-equal", 0.5)                # 110 125 150
                    time.sleep(1.5)
                    m.screendump(shots["a150"])
                    m.cmd("sendkey ctrl-l", 0.4)
                    m.type(f"http://10.0.2.2:{mockB.port}/zoom.html")
                    m.cmd("sendkey ret", 0.5)
                    wait("NTOS: browser page ready", 2)
                    time.sleep(1.5)
                    m.screendump(shots["b"])
                    m.cmd("sendkey alt-left", 0.5)
                    wait("NTOS: browser page ready", 3)
                    time.sleep(1.5)
                    m.screendump(shots["aback"])
                    time.sleep(17)                                                      # the list is written within 15 s
                    state["done"] = True
                SNAPSHOT = "off"
                try:
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp, lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserzoomsite-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    import fatcheck
                    errs, tree, _ = fatcheck.check(bimg.read_bytes(), strict=False)
                finally:
                    SNAPSHOT = "on"

                def width(path, rgb=(255, 0, 0)):
                    w, h, px = read_ppm(path)
                    best = 0
                    for y in range(h - 60):
                        run = 0
                        for x in range(w):
                            o = (y * w + x) * 3
                            if abs(px[o] - rgb[0]) <= 24 and abs(px[o + 1] - rgb[1]) <= 24 and abs(px[o + 2] - rgb[2]) <= 24:
                                run += 1
                                best = max(best, run)
                            else:
                                run = 0
                    return best
                ok, info = False, "the test script did not finish"
                if state["done"]:
                    wa, wb, wc, wd = (width(shots[k]) for k in names)
                    zf = [k for k in tree if k.lower().endswith("zoom.txt") and tree[k] is not None]
                    ztxt = tree[zf[0]].decode("latin-1") if zf else ""
                    if abs(wa - 100) > 2: ok, info = False, "unzoomed box should be 100 px, got %d" % wa
                    elif abs(wb - 150) > 3: ok, info = False, "three Ctrl+plus (150%%) should give ~150 px, got %d" % wb
                    elif abs(wc - 100) > 2: ok, info = False, "another site should start at 100%% (got %d px)" % wc
                    elif abs(wd - 150) > 3: ok, info = False, "back on the first site its 150%% should return (got %d px)" % wd
                    elif errs: ok, info = False, "fatcheck: %r" % errs[:3]
                    elif ("10.0.2.2:%d	150" % mockA.port) not in ztxt: ok, info = False, "zoom.txt should list the site with 150: %r" % ztxt
                    else: ok, info = True, "100 -> 150 on one site, 100 on another, 150 again when back, saved in /config/zoom.txt"
                if ok and ("FAIL" in text or "PANIC" in text):
                    ok, info = False, "error line in serial output"
                report(f"browser zoom per site {kind} smp=2", ok, info, text, err)
            finally:
                mockA.close(); mockB.close()

        if want("browserhistclear"):                    # Ctrl+H, Clear history: the file is empty afterwards and the FAT is clean
            mock = MockWeb()
            try:
                hist = (f"http://10.0.2.2:{mock.port}/tabs2.html\tZebra page\nhttp://10.0.2.2:{mock.port}/ctx.html\tCtx page\n").encode()
                bimg = Path(tmp) / "ntos-browserhistclear.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/tabs1.html", bimg, {"CONFIG/history.txt": hist, "CONFIG/zoom.txt": b"example.test\t150\n",
                                                                                                                  "CONFIG/session.txt": f"http://10.0.2.2:{mock.port}/tabs1.html\tA\nhttp://10.0.2.2:{mock.port}/tabs2.html\tB\n".encode()})
                kind = "bios-floppy"
                state = {"done": False}
                logp = Path(tmp) / f"browserhistclear-{kind}.log"

                def drive(m, state=state):
                    end = time.time() + 45
                    while time.time() < end and "NTOS: browser page ready" not in logp.read_text(errors="replace"): time.sleep(0.25)
                    time.sleep(1.0)
                    m.cmd("sendkey ctrl-h", 1.0)
                    m.move_abs(780, 131)                                # the Clear history button
                    time.sleep(0.4)
                    m.click()
                    end = time.time() + 20
                    while time.time() < end and "NTOS: browser history cleared" not in logp.read_text(errors="replace"): time.sleep(0.25)
                    time.sleep(6)                                       # let the floppy write land
                    state["done"] = True
                SNAPSHOT = "off"
                try:
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp, lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserhistclear-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    import fatcheck
                    errs, tree, _ = fatcheck.check(bimg.read_bytes(), strict=False)
                finally:
                    SNAPSHOT = "on"
                names = {k: len(v) for k, v in tree.items() if v is not None} if state["done"] else {}
                hf = [k for k in names if k.lower().endswith("history.txt")]
                ok, info = False, "the test script did not finish"
                if state["done"]:
                    if "NTOS: browser history cleared" not in text: ok, info = False, "Clear history was not pressed (no log line)"
                    elif errs: ok, info = False, "fatcheck: %r" % errs[:3]
                    elif hf and names[hf[0]] != 0: ok, info = False, "history.txt still has %d bytes after Clear" % names[hf[0]]
                    elif [k for k in names if k.lower().endswith("zoom.txt") and names[k] != 0]: ok, info = False, "zoom.txt (sites visited) should be emptied by Clear history too"
                    elif [k for k in names if k.lower().endswith("session.txt") and names[k] != 0]: ok, info = False, "session.txt (the open tabs) should be emptied by Clear history too"
                    else: ok, info = True, "Clear history emptied /config/history.txt (%s) and the FAT is clean" % ("removed" if not hf else "0 bytes")
                if ok and ("FAIL" in text or "PANIC" in text):
                    ok, info = False, "error line in serial output"
                report(f"browser history clear {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserhist"):                         # history: suggestions from the saved list, a pick opens it; history=0 reads and keeps nothing
            mock = MockWeb()
            try:
                for variant in ("on", "off"):
                    hist = f"http://10.0.2.2:{mock.port}/tabs2.html\tZebra page\n".encode()
                    files = {"CONFIG/history.txt": hist, "CONFIG/zoom.txt": f"10.0.2.2:{mock.port}\t150\n".encode()}
                    if variant == "off": files["CONFIG/browser.conf"] = b"history=0\n"
                    bimg = Path(tmp) / f"ntos-browserhist-{variant}.img"
                    with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/tabs1.html", bimg, files)
                    for kind in ("bios-floppy", "uefi"):
                        shot = ROOT / "build" / "qemu" / f"browserhist-{variant}-{kind}.ppm"
                        state = {"done": False}
                        logp = Path(tmp) / f"browserhist-{variant}-{kind}.log"
                        hits0 = mock.hits.count("/tabs2.html")

                        def count(pat):
                            return len(re.findall("^" + re.escape(pat), logp.read_text(errors="replace"), re.M))

                        def wait(pat, n, secs=45):
                            end = time.time() + secs
                            while time.time() < end and count(pat) < n: time.sleep(0.25)
                            time.sleep(1.0)

                        def drive(m, shot=shot, state=state, variant=variant):
                            wait("NTOS: browser page ready", 1)
                            m.screendump(shot.with_name(shot.stem + "-first.ppm"))
                            m.cmd("sendkey ctrl-l", 0.3)
                            m.type("zebra")
                            time.sleep(0.5)
                            m.cmd("sendkey down", 0.4)
                            m.cmd("sendkey ret", 0.5)
                            if variant == "on":
                                wait("NTOS: browser page ready", 2)
                                m.screendump(shot)
                                m.cmd("sendkey ctrl-h", 1.0)
                                m.screendump(shot.with_name(shot.stem + "-panel.ppm"))
                            else:
                                wait("NTOS: browser navigate", 2)
                                time.sleep(3.0)
                            state["done"] = True
                        text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                         lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                         a.verbose, f"browserhist-{variant}-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                        ok, info = False, "the test script did not finish"
                        if state["done"]:
                            got = mock.hits.count("/tabs2.html") - hits0
                            rec = len(re.findall("^NTOS: browser history recorded", text, re.M))
                            w = 0
                            wi, hi, pxi = read_ppm(shot.with_name(shot.stem + "-first.ppm"))
                            for yy in range(hi - 60):
                                run = 0
                                for xx in range(wi):
                                    oo = (yy * wi + xx) * 3
                                    if pxi[oo] > 200 and pxi[oo + 1] < 40 and pxi[oo + 2] < 40:
                                        run += 1
                                        w = max(w, run)
                                    else:
                                        run = 0
                            if variant == "on" and abs(w - 180) > 4: ok, info = False, "zoom.txt (150%% for this site) should make the 120 px box ~180 px: %d" % w
                            elif variant == "off" and abs(w - 120) > 3: ok, info = False, "history=0: zoom.txt must not be read (box should stay 120 px): %d" % w
                            elif variant == "on":
                                if got < 1: ok, info = False, "typing 'zebra' and picking the suggestion should open /tabs2.html (the saved entry titled Zebra page)"
                                elif not find_color(read_ppm(shot), (0, 0, 255), min_run=100): ok, info = False, "the picked page (blue) is not shown"
                                elif rec < 2: ok, info = False, "visited pages should be recorded (saw %d)" % rec
                                elif "NTOS: browser history opened" not in text: ok, info = False, "Ctrl+H did not open the history page"
                                else: ok, info = True, "'zebra' matched the saved entry, Down+Enter opened it, %d pages recorded, Ctrl+H opens the list" % rec
                            else:
                                if got: ok, info = False, "history=0: the saved list must not be read for suggestions (/tabs2.html was fetched)"
                                elif rec: ok, info = False, "history=0: nothing may be recorded (saw %d)" % rec
                                else: ok, info = True, "history=0: no suggestion from the file, nothing recorded"
                        if ok and ("FAIL" in text or "PANIC" in text):
                            ok, info = False, "error line in serial output"
                        report(f"browser history ({variant}) {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browsersel"):                          # double-click selects a word, Ctrl+C copies it: pasted into the address bar it opens the page
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browsersel.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/sel.html", bimg)
                for kind in ("bios-floppy", "uefi"):
                    shot = ROOT / "build" / "qemu" / f"browsersel-{kind}.ppm"
                    state = {"done": False}
                    logp = Path(tmp) / f"browsersel-{kind}.log"
                    hits0 = mock.hits.count("/tabs2.html")

                    def drive(m, shot=shot, state=state):
                        end = time.time() + 45
                        while time.time() < end and "NTOS: browser page ready" not in logp.read_text(errors="replace"): time.sleep(0.25)
                        time.sleep(1.0)
                        m.move_abs(110, 135)
                        time.sleep(0.4)
                        m.cmd("mouse_button 1", 0.05); m.cmd("mouse_button 0", 0.05)
                        m.cmd("mouse_button 1", 0.05); m.cmd("mouse_button 0", 0.3)     # a double-click
                        time.sleep(0.5)
                        m.screendump(shot)
                        m.cmd("sendkey ctrl-c", 0.4)
                        m.cmd("sendkey ctrl-l", 0.4)
                        m.cmd("sendkey ctrl-v", 0.4)
                        m.cmd("sendkey ret", 0.5)
                        end = time.time() + 20
                        while time.time() < end and len(re.findall("^NTOS: browser page ready", logp.read_text(errors="replace"), re.M)) < 2: time.sleep(0.25)
                        time.sleep(1.0)
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browsersel-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        if "NTOS: browser select word" not in text: ok, info = False, "the double-click did not select a word"
                        elif mock.hits.count("/tabs2.html") - hits0 < 1: ok, info = False, "the copied word pasted into the address bar should open /tabs2.html"
                        else: ok, info = True, "double-click selected the address word, Ctrl+C and Ctrl+V into the address bar opened it"
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser select word + copy {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browsertabs"):                         # Ctrl+T, typing a second page, Ctrl+Tab back (the first reloads), Ctrl+W
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browsertabs.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/tabs1.html", bimg)
                for kind in ("bios-floppy", "uefi"):
                    names = ("t1", "t2", "t1b", "t2b")
                    shots = {k: ROOT / "build" / "qemu" / f"browsertabs-{k}-{kind}.ppm" for k in names}
                    state = {"done": False}
                    logp = Path(tmp) / f"browsertabs-{kind}.log"

                    def drive(m, shots=shots, state=state, mock=mock):
                        end = time.time() + 45
                        while time.time() < end and "NTOS: browser page ready" not in logp.read_text(errors="replace"):
                            time.sleep(0.25)
                        time.sleep(1.0)
                        m.screendump(shots["t1"])
                        m.cmd("sendkey ctrl-t", 1.0)
                        m.type(f"http://10.0.2.2:{mock.port}/tabs2.html")
                        m.cmd("sendkey ret", 3.0)
                        m.screendump(shots["t2"])
                        m.cmd("sendkey ctrl-tab", 3.0)
                        m.screendump(shots["t1b"])
                        m.cmd("sendkey ctrl-w", 3.0)
                        m.screendump(shots["t2b"])
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browsertabs-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        R = lambda k: find_color(read_ppm(shots[k]), (255, 0, 0), min_run=100)
                        B = lambda k: find_color(read_ppm(shots[k]), (0, 0, 255), min_run=100)
                        if not R("t1") or B("t1"): ok, info = False, "the first tab should show only the red page: red %r blue %r" % (R("t1"), B("t1"))
                        elif not B("t2") or R("t2"): ok, info = False, "Ctrl+T and the typed address should show only the blue page: red %r blue %r" % (R("t2"), B("t2"))
                        elif not R("t1b") or B("t1b"): ok, info = False, "Ctrl+Tab should bring back the red page: red %r blue %r" % (R("t1b"), B("t1b"))
                        elif not B("t2b") or R("t2b"): ok, info = False, "Ctrl+W should close the red tab and leave the blue one: red %r blue %r" % (R("t2b"), B("t2b"))
                        elif mock.hits.count("/tabs1.html") < 2 and kind == "bios-floppy": ok, info = False, "the first tab should be loaded again when switched back to: %r" % mock.hits
                        elif "NTOS: browser tab new" not in text or "NTOS: browser tab switch" not in text or "NTOS: browser tab closed" not in text: ok, info = False, "tab log markers missing"
                        else: ok, info = True, "Ctrl+T opened a tab and loaded a second page, Ctrl+Tab went back to the first (reloaded), Ctrl+W closed it"
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser tabs {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browsertabpost"):                      # a form POST result in a tab: leaving the tab and coming back must not send the POST again
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browsertabpost.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/login.html", bimg)
                for kind in ("bios-floppy", "uefi"):
                    shot = ROOT / "build" / "qemu" / f"browsertabpost-{kind}.ppm"
                    state = {"done": False}
                    logp = Path(tmp) / f"browsertabpost-{kind}.log"
                    posts0 = len(mock.posts)

                    def ready(n, secs=45):
                        end = time.time() + secs
                        while time.time() < end:
                            if len(re.findall("^NTOS: browser page ready", logp.read_text(errors="replace"), re.M)) >= n:
                                time.sleep(0.8)
                                return
                            time.sleep(0.25)

                    def drive(m, shot=shot, state=state):
                        ready(1)
                        m.cmd("sendkey tab", 0.3)
                        m.type("alice")
                        m.cmd("sendkey tab", 0.3)
                        m.type("s3cret7")
                        m.cmd("sendkey ret", 0.5)                         # POST /login
                        ready(2)
                        m.cmd("sendkey ctrl-t", 0.8)
                        m.type(f"http://10.0.2.2:{mock.port}/tabs2.html")
                        m.cmd("sendkey ret", 0.5)
                        ready(3)
                        m.cmd("sendkey ctrl-tab", 0.5)                    # back to the POST result: loaded again with GET
                        ready(4)
                        m.screendump(shot)
                        m.cmd("sendkey ctrl-tab", 0.5)
                        ready(5)
                        m.cmd("sendkey ctrl-tab", 0.5)
                        ready(6)
                        time.sleep(1.0)
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browsertabpost-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        sent = [p for p in mock.posts[posts0:] if p[0] == "/login"]
                        if len(sent) != 1: ok, info = False, "the server should see exactly one POST /login, saw %d" % len(sent)
                        elif "NTOS: browser tab switch" not in text: ok, info = False, "no tab switch happened"
                        else: ok, info = True, "one POST /login in total: switching tabs away and back (three loads) loaded the result with GET"
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser tab POST not resent {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserzoom"):                         # Ctrl+plus / Ctrl+minus / Ctrl+0 scale the page
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserzoom.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/zoom.html", bimg)
                for kind in ("bios-floppy", "uefi"):
                    names = ("z100", "zin", "zout", "zreset", "zhover")
                    shots = {k: ROOT / "build" / "qemu" / f"browserzoom-{k}-{kind}.ppm" for k in names}
                    state = {"done": False}
                    logp = Path(tmp) / f"browserzoom-{kind}.log"

                    def drive(m, shots=shots, state=state):
                        end = time.time() + 45
                        while time.time() < end and "NTOS: browser page ready" not in logp.read_text(errors="replace"):
                            time.sleep(0.25)
                        time.sleep(1.0)
                        m.screendump(shots["z100"])
                        for _ in range(4): m.cmd("sendkey ctrl-equal", 0.5)           # 110 125 150 175
                        time.sleep(1.5)
                        m.screendump(shots["zin"])
                        m.cmd("sendkey ctrl-0", 1.0)
                        for _ in range(4): m.cmd("sendkey ctrl-minus", 0.5)           # 90 80 67 50
                        time.sleep(1.5)
                        m.screendump(shots["zout"])
                        m.cmd("sendkey ctrl-0", 1.0)
                        time.sleep(1.5)
                        m.screendump(shots["zreset"])
                        for _ in range(4): m.cmd("sendkey ctrl-equal", 0.5)
                        time.sleep(1.5)
                        m.screendump(shots["zhover"])
                        blue = find_color(read_ppm(shots["zhover"]), (0, 0, 255), min_run=40)
                        if blue:
                            m.move_abs(blue[0] + 70, blue[1] + 5)                 # inside the zoomed link (105 px wide), outside the unzoomed one
                            time.sleep(0.5)
                            m.click()
                            time.sleep(1.0)
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserzoom-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        def width(path, rgb):
                            img = read_ppm(path)
                            w, h, px = img
                            best = 0
                            for y in range(h - 60):
                                run = 0
                                for x in range(w):
                                    o = (y * w + x) * 3
                                    if abs(px[o] - rgb[0]) <= 24 and abs(px[o + 1] - rgb[1]) <= 24 and abs(px[o + 2] - rgb[2]) <= 24:
                                        run += 1
                                        best = max(best, run)
                                    else:
                                        run = 0
                            return best
                        w0, w1, w2, w3 = (width(shots[k], (255, 0, 0)) for k in names[:4])
                        if w0 < 98 or w0 > 102: ok, info = False, "unzoomed red box should be 100 px wide, got %d" % w0
                        elif abs(w1 - 175) > 4: ok, info = False, "after four Ctrl+plus (175%%) the box should be ~175 px, got %d" % w1
                        elif abs(w2 - 50) > 3: ok, info = False, "after four Ctrl+minus (50%%) the box should be ~50 px, got %d" % w2
                        elif abs(w3 - 100) > 2: ok, info = False, "Ctrl+0 should return to 100 px, got %d" % w3
                        elif "/zoomed.html" not in mock.hits: ok, info = False, "a click on the zoomed link (right of its unzoomed edge) did not follow it: %r" % mock.hits
                        elif "NTOS: browser zoom in" not in text or "NTOS: browser zoom out" not in text: ok, info = False, "zoom log markers missing"
                        else: ok, info = True, "red box 100 px, 175 px after 4x Ctrl+plus (a click on the scaled link hit it), 50 px after 4x Ctrl+minus, 100 px after Ctrl+0"
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser zoom {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserscroll"):                       # keyboard scrolling of the inner box that was clicked in (not the page)
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserscroll.img"
                with_cmdline(IMG, f"browsertest=http://10.0.2.2:{mock.port}/scrollbox.html", bimg)
                for kind in ("bios-floppy", "uefi"):
                    shots = {k: ROOT / "build" / "qemu" / f"browserscroll-{k}-{kind}.ppm" for k in ("start", "paged", "home")}
                    state = {"done": False}
                    logp = Path(tmp) / f"browserscroll-{kind}.log"

                    def drive(m, shots=shots, state=state):
                        end = time.time() + 45
                        while time.time() < end and "NTOS: browser page ready" not in logp.read_text(errors="replace"):
                            time.sleep(0.25)
                        time.sleep(1.0)
                        m.screendump(shots["start"])
                        red = find_color(read_ppm(shots["start"]), (255, 0, 0), min_run=40)
                        if red:
                            m.move_abs(red[0], red[1] + 10)
                            time.sleep(0.5)
                            m.click()
                            m.cmd("sendkey pgdn", 0.8)
                            m.screendump(shots["paged"])
                            m.cmd("sendkey home", 0.8)
                            m.screendump(shots["home"])
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserscroll-{kind}", script=(r"NTOS: browser navigate", drive), cpu="max")
                    ok, info = False, "the test script did not finish"
                    if state["done"]:
                        red0 = find_color(read_ppm(shots["start"]), (255, 0, 0), min_run=40)
                        blue0 = find_color(read_ppm(shots["start"]), (0, 0, 255), min_run=40)
                        blue1 = find_color(read_ppm(shots["paged"]), (0, 0, 255), min_run=40)
                        red1 = find_color(read_ppm(shots["paged"]), (255, 0, 0), min_run=40)
                        red2 = find_color(read_ppm(shots["home"]), (255, 0, 0), min_run=40)
                        if not (red0 and blue0):
                            ok, info = False, "the scroll box did not render (red %r blue %r)" % (red0, blue0)
                        elif red1 is not None or blue1 is None or blue1[1] != red0[1]:
                            ok, info = False, "after PgDn the red band should be gone and the blue one at the box top (%r): red %r blue %r" % (red0[1], red1, blue1)
                        elif red2 is None or red2[1] != red0[1]:
                            ok, info = False, "after Home the red band should be back at y=%d, got %r" % (red0[1], red2)
                        else:
                            ok, info = True, "click in the box, PgDn scrolled the box (red band out, blue at the box top y=%d) and not the page, Home brought it back" % red0[1]
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser inner scroll keys {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("browserforms"):
            mock = MockWeb()
            try:
                bimg = Path(tmp) / "ntos-browserforms.img"
                with_cmdline(IMG, f"browsertest=home:http://10.0.2.2:{mock.port}/html/", bimg)
                for kind in ("bios-floppy", "uefi"):
                    del mock.hits[:]
                    del mock.posts[:]
                    del mock.cookies[:]
                    shots = {k: ROOT / "build" / "qemu" / f"browserforms-{k}-{kind}.ppm" for k in ("start", "typed", "results", "login", "loggedin", "bookmarks", "errpage")}
                    state = {"done": False}
                    logp = Path(tmp) / f"browserforms-{kind}.log"

                    def ready(n, secs=45):
                        end = time.time() + secs
                        while time.time() < end:
                            if len(re.findall(r"^NTOS: browser page ready$", logp.read_text(errors="replace"), re.M)) >= n:
                                time.sleep(1.0)
                                return True
                            time.sleep(0.25)
                        return False

                    def waitlog(pat, n, secs=45):
                        end = time.time() + secs
                        while time.time() < end:
                            if len(re.findall("^" + re.escape(pat), logp.read_text(errors="replace"), re.M)) >= n:
                                time.sleep(0.5)
                                return True
                            time.sleep(0.25)
                        return False

                    def drive(m, shots=shots, state=state):
                        ready(1)
                        m.screendump(shots["start"])
                        m.cmd("sendkey tab", 0.5)                         # first control: the search field
                        m.type("ntos kernel")
                        time.sleep(0.5)
                        m.screendump(shots["typed"])
                        m.cmd("sendkey ret", 0.5)                         # Enter in the field submits its form (GET)
                        ready(2)
                        m.screendump(shots["results"])
                        m.cmd("sendkey ctrl-l", 0.3)
                        m.type(f"http://10.0.2.2:{mock.port}/login.html")
                        m.cmd("sendkey ret", 0.5)
                        ready(3)
                        m.cmd("sendkey tab", 0.3)
                        m.type("alice")
                        m.cmd("sendkey tab", 0.3)
                        m.type("s3cret7")
                        time.sleep(0.5)
                        m.screendump(shots["login"])
                        m.cmd("sendkey ret", 0.5)                         # POST /login
                        ready(4)
                        m.screendump(shots["loggedin"])
                        m.cmd("sendkey ctrl-l", 0.3)
                        m.type(f"http://10.0.2.2:{mock.port}/secret")
                        m.cmd("sendkey ret", 0.5)
                        ready(5)
                        m.cmd("sendkey alt-left", 0.5)                    # back to the POST result: must not be sent again
                        ready(6)
                        for _ in range(3):                                # Ctrl+D: bookmark added, removed, added again
                            m.cmd("sendkey ctrl-d", 0.7)
                        m.cmd("sendkey ctrl-b", 0.5)                      # the list opens
                        m.screendump(shots["bookmarks"])
                        m.cmd("sendkey esc", 0.3)
                        m.cmd("sendkey ctrl-l", 0.3)
                        m.type(f"http://10.0.2.2:{mock.port}/blob.bin")
                        m.cmd("sendkey ret", 0.5)
                        waitlog("NTOS: browser error", 1)
                        m.screendump(shots["errpage"])
                        m.cmd("sendkey ctrl-s", 0.5)                      # Save to /disk
                        waitlog("NTOS: browser download", 3)
                        end = time.time() + 30                            # streamed to NAME.part and renamed: a floppy takes a few seconds
                        while time.time() < end:
                            t = logp.read_text(errors="replace")
                            if "NTOS: browser download saved" in t or "NTOS: browser download Not saved" in t: break
                            time.sleep(0.25)
                        time.sleep(1.0)
                        state["done"] = True
                    text, err = boot(kind, bimg, 2, a.timeout or 150, tmp,
                                     lambda t: "FAIL" in t or "PANIC" in t or state["done"],
                                     a.verbose, f"browserforms-{kind}", script=(r"NTOS: browser page ready", drive), cpu="max")
                    ok, info = check_browserforms(text, mock, shots) if state["done"] else (False, "the test script did not finish")
                    if ok and ("FAIL" in text or "PANIC" in text):
                        ok, info = False, "error line in serial output"
                    report(f"browser forms {kind} smp=2", ok, info, text, err)
            finally:
                mock.close()

        if want("audio"):
            plan = [                                        # (card, kind, playtest=, checker, label)
                ("intel-hda", "bios-floppy", "440", lambda w: analyze_wav(w, 440), "tone"),
                ("intel-hda", "uefi", "440", lambda w: analyze_wav(w, 440), "tone"),
                ("ac97", "bios-floppy", "440", lambda w: analyze_wav(w, 440), "tone"),
                ("ac97", "uefi", "440", lambda w: analyze_wav(w, 440), "tone"),
                ("usb-audio", "bios-floppy", "440", lambda w: analyze_wav(w, 440), "tone"),
                ("usb-audio", "uefi", "440", lambda w: analyze_wav(w, 440), "tone"),
                ("virtio-sound", "bios-floppy", "440", lambda w: analyze_wav(w, 440), "tone"),
                ("virtio-sound", "uefi", "440", lambda w: analyze_wav(w, 440), "tone"),
                ("virtio-sound", "bios-floppy", "mix", analyze_mix, "3-stream mix + resample"),
                ("usb-audio", "bios-floppy", "mix", analyze_mix, "3-stream mix + resample"),
                ("intel-hda", "bios-floppy", "mix", analyze_mix, "3-stream mix + resample"),
                ("ac97", "bios-floppy", "mix", analyze_mix, "3-stream mix + resample"),
                ("ac97", "uefi", "wav", lambda w: analyze_wav(w, 800), "WAV file (22.05 kHz mono)"),
                ("intel-hda", "bios-floppy", "sat", analyze_sat, "saturation"),
            ]
            only_card = os.environ.get("QEMUTEST_AUDIO_CARD")     # e.g. virtio-sound: just that card's cases
            for card, kind, pt, checker, what in plan:
                if only_card and card != only_card:
                    continue
                wav = Path(tmp) / f"cap-{card}-{kind}-{pt}.wav"
                aimg = Path(tmp) / f"ntos-audio-{card}-{kind}-{pt}.img"
                with_cmdline(IMG, "playtest=" + pt, aimg)
                need = 1 if pt in ("440", "wav") else 3 if pt == "mix" else 2
                text, err = boot(kind, aimg, 2, a.timeout or 150, tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or t.count("NTOS: play ok") >= need,
                                 a.verbose, f"audio-{card}-{kind}-{pt}", cpu="max", extra=audio_args(card, wav),
                                 script=(r"NTOS: play (ok|FAIL)", lambda m: (time.sleep(2), m.cmd("quit", 1))))
                time.sleep(0.5)
                if text.count("NTOS: play ok") < need:
                    ok, info = False, "play did not finish: " + ("; ".join(l for l in text.splitlines() if "audio" in l or "hda" in l or "ac97" in l or "play" in l) or "no audio lines")
                else:
                    ok, info = checker(wav) if wav.exists() else (False, "no capture file")
                if ok and ("FAIL" in text or "PANIC" in text):
                    ok, info = False, "error line in serial output"
                if ok and card == "usb-audio":              # the feature unit's GET_MIN/MAX/RES and SET_CUR went out and were accepted
                    m = re.search(r"NTOS: usb audio: hardware volume 100% -> (-?\d+)/256 dB \(range (-?\d+)\.\.(-?\d+) step (\d+)\)(.*)", text)
                    if not m: ok, info = False, "no 'hardware volume' line: the feature unit was not driven"
                    elif m.group(5).strip(): ok, info = False, "device refused the volume control: " + m.group(5)
                    elif int(m.group(1)) != min(int(m.group(3)), 0): ok, info = False, f"100% should be unity (0 dB) or the range maximum, got {m.group(1)} of {m.group(2)}..{m.group(3)}"
                    else: info += f"; hardware volume 100% = {m.group(1)}/256 dB (range {m.group(2)}..{m.group(3)}, step {m.group(4)})"
                report(f"audio {card} {kind} {what}", ok, info, text, err)
        if want("audio"):                                       # microphone path through the kernel: SYS_AUDIO_CAPTURE/READ with the built-in micsim source
            for kind in ("bios-floppy", "uefi"):
                rimg = Path(tmp) / f"ntos-rec-{kind}.img"
                with_cmdline(IMG, "micsim playtest=rec", rimg)
                text, err = boot(kind, rimg, 2, a.timeout or 150, tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or "NTOS: rec ok" in t, a.verbose, f"rec-{kind}")
                m = re.search(r"NTOS: rec ok frames=(\d+) ms=(\d+) hz=(\d+) peak=(\d+)", text)
                if not m:
                    ok, info = False, "rec did not finish: " + ("; ".join(l for l in text.splitlines() if "rec" in l or "audio" in l) or "no rec lines")
                else:
                    fr, ms, hz, pk = (int(x) for x in m.groups())
                    ok = 43200 <= fr <= 52800 and 900 <= ms <= 1300 and 430 <= hz <= 450 and pk > 10000
                    info = f"1 s recorded from micsim: {fr} frames in {ms} ms (wanted 48000 +-10%), {hz} Hz (440), peak {pk}; transport, timing and content only: no real input device"
                report(f"audio capture {kind} micsim", ok, info, text, err)
            for kind in ("bios-floppy", "uefi"):                        # a real input device: HDA duplex codec (QEMU feeds silence), checks transport and timing
                himg = Path(tmp) / f"ntos-rec-hda-{kind}.img"
                with_cmdline(IMG, "playtest=rec", himg)
                text, err = boot(kind, himg, 2, a.timeout or 150, tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or "NTOS: rec ok" in t, a.verbose, f"rec-hda-{kind}",
                                 cpu="max", extra=["-audiodev", "none,id=snd0,in.frequency=48000,out.frequency=48000"] + AUDIO_CARDS["hda-duplex"])        # the wav backend has no input; "none" feeds silence at real-time pace
                m = re.search(r"NTOS: rec ok frames=(\d+) ms=(\d+) hz=(\d+) peak=(\d+)", text)
                if not m or "NTOS: hda: microphone pin" not in text:
                    ok, info = False, "no HDA recording: " + ("; ".join(l for l in text.splitlines() if "rec" in l or "hda" in l) or "no lines")
                else:
                    fr, ms, hz, pk = (int(x) for x in m.groups())
                    ok = 43200 <= fr <= 52800 and 900 <= ms <= 1300
                    info = f"1 s recorded from the HDA mic: {fr} frames in {ms} ms (wanted 48000 +-10%), peak {pk}; QEMU feeds silence, so this proves transport and timing only"
                report(f"audio capture {kind} hda", ok, info, text, err)
            nimg = Path(tmp) / "ntos-rec-nodev.img"                    # no micsim and a sound card without a microphone (AC'97 driver): -ENODEV, clean failure
            with_cmdline(IMG, "playtest=rec", nimg)
            text, err = boot("bios-floppy", nimg, 2, a.timeout or 150, tmp, lambda t: "NTOS: rec" in t or "PANIC" in t, a.verbose, "rec-nodev",
                             extra=audio_args("ac97", Path(tmp) / "cap-nodev.wav"))
            ok = "NTOS: rec FAIL no device" in text and "PANIC" not in text
            report("audio capture bios-floppy no input device", ok, "SYS_AUDIO_CAPTURE gave -ENODEV and rec failed cleanly" if ok else "unexpected result", text, err)
        if want("mediakeys"):                                   # volume keys work globally; PS/2 5-button mouse found
            wav = Path(tmp) / "cap-media.wav"

            def keys(m):
                time.sleep(1.0)
                for k in ("volumedown", "volumedown", "audiomute", "audiomute", "volumeup"):
                    m.cmd("sendkey " + k, 0.4)
                time.sleep(1.0)
            text, err = boot("bios-floppy", IMG, 1, a.timeout or 90, tmp,
                             lambda t: "PANIC" in t or t.count("NTOS: audio: volume") >= 5, a.verbose, "mediakeys",
                             extra=audio_args("intel-hda", wav), script=(r"NTOS: desktop ok", keys))
            vols = re.findall(r"NTOS: audio: volume (\d+)%", text)
            ok = vols == ["95", "90", "0", "90", "95"] and "5-button" in text
            report("mediakeys bios-floppy", ok,
                   "Volume -/-/Mute/Mute/+ gave 95 90 0 90 95 %; PS/2 IntelliMouse Explorer (back/forward buttons) detected"
                   if ok else f"volumes {vols}, 5-button mouse {'5-button' in text}", text, err)
        if want("mediakeys"):                                   # USB audio with hardware volume: the master reaches the feature unit
            wav = Path(tmp) / "cap-media-usb.wav"

            def ukeys(m):
                time.sleep(1.0)
                for k in ["volumedown"] * 10 + ["audiomute", "audiomute"]:
                    m.cmd("sendkey " + k, 0.3)
                time.sleep(1.5)
            text, err = boot("bios-floppy", IMG, 1, a.timeout or 90, tmp,
                             lambda t: "PANIC" in t or t.count("NTOS: audio: volume") >= 12, a.verbose, "mediakeys-usb",
                             extra=audio_args("usb-audio", wav), script=(r"NTOS: desktop ok", ukeys))
            hw = re.findall(r"NTOS: usb audio: hardware volume (\d+)% -> (-?\d+)/256 dB \(range (-?\d+)\.\.(-?\d+) step (\d+)\)(.*)", text)
            pcts = [int(x[0]) for x in hw]
            h50 = [x for x in hw if x[0] == "50"]
            want_seq = [100] + list(range(95, 49, -5)) + [0, 50]
            ok = pcts == want_seq and not any(x[5].strip() for x in hw) and h50 and int(h50[0][2]) < int(h50[0][1]) < min(int(h50[0][3]), 0)
            report("mediakeys usb-audio bios-floppy", bool(ok),
                   f"master 100 -> 50 (10 steps), mute, unmute: {len(hw)} hardware volume requests, 50% = {h50[0][1]}/256 dB inside {h50[0][2]}..0"
                   if ok else f"hardware volume lines {pcts} (wanted {want_seq}); refusals {[x[5] for x in hw if x[5].strip()]}", text, err)
        if want("tls"):
            if not internet_up():
                print("SKIP  fetch https              host cannot reach api.anthropic.com:443 (offline?)")
            else:
                timg = Path(tmp) / "ntos-tls.img"
                with_cmdline(IMG, "nettest=https://api.anthropic.com/", timg)
                text, err = boot("bios-floppy", timg, 2, a.timeout or 150, tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or "NTOS: fetch" in t,
                                 a.verbose, "tls", cpu="max")
                ok, info = check_fetch(text)
                if ok and ("FAIL" in text or "PANIC" in text):
                    ok, info = False, "error line in serial output"
                report("fetch https api.anthropic.com", ok, "TLS 1.2 handshake + HTTP response: " + info if ok else info, text, err)
        if want("gui"):
            gui_img = Path(tmp) / "ntos-gui.img"
            with_cmdline(IMG, "mouseaccel=0 vmmouse=0", gui_img)     # relative PS/2 path (QEMU has vmport on)
            run, _ = gui_script(qdir)
            text, err = boot("bios-floppy", gui_img, 2, a.timeout or 150, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or 'title="About NTOS"' in t,
                             a.verbose, "gui", script=("NTOS: desktop ok", run), cpu="max")
            time.sleep(2)
            ok, info = check_gui(text, qdir)
            if ok and ("FAIL" in text or "PANIC" in text):
                ok, info = False, "error line in serial output"
            report("gui bios-floppy smp=2", ok, info, text, err)
        for kind in ("bios-floppy", "uefi"):
            if not want(f"vmmouse {kind}") and not want("vmmouse"):
                continue
            run, _ = gui_script(qdir, absolute=True)                 # default cmdline: vmmouse on (VMware pointer)
            text, err = boot(kind, IMG, 2, a.timeout or 150, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or 'title="About NTOS"' in t,
                             a.verbose, f"vmmouse-{kind}", script=("NTOS: desktop ok", run), cpu="max")
            time.sleep(2)
            ok, info = check_gui(text, qdir)
            if ok and "VMware absolute mouse" not in text:
                ok, info = False, "kernel did not switch the PS/2 mouse to vmmouse absolute mode"
            if ok and "vmmouse input seen" not in text:
                ok, info = False, "no vmmouse packets arrived"
            if ok and ("FAIL" in text or "PANIC" in text):
                ok, info = False, "error line in serial output"
            report(f"vmmouse {kind} smp=2", ok, "absolute pointer: " + info if ok else info, text, err)
        for kind in ("bios-floppy", "uefi"):
            if not want(f"video {kind}") and not want("video"):
                continue
            wav = Path(tmp) / f"video-{kind}.wav"
            shot = ROOT / "build" / "qemu" / f"video-{kind}.ppm"

            def drive(m, shot=shot):
                time.sleep(1.5)
                m.move_abs(34, 742)                                      # start button
                time.sleep(0.3)
                m.click()
                time.sleep(1.0)
                m.move_abs(94, 606)                                      # "Video Player": the item above About
                m.click()
                time.sleep(2.0)
                m.cmd("sendkey ctrl-o", 0.5)
                time.sleep(1.0)
                m.type("/sys/videos/demo.avi" + chr(10))
                time.sleep(2.0)
                m.screendump(shot)
            text, err = boot(kind, IMG, 2, a.timeout or 150, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or "NTOS: video ok" in t,
                             a.verbose, f"video-{kind}", script=("NTOS: desktop ok", drive), cpu="max", extra=audio_args("intel-hda", wav))
            time.sleep(1.0)
            ok, info = check_video(text, wav) if wav.exists() else (False, "no capture file")
            if ok and ("FAIL" in text or "PANIC" in text):
                ok, info = False, "error line in serial output"
            report(f"video {kind} smp=2", ok, info, text, err)
        for kind in ("bios-floppy", "uefi"):                          # Settings > Keyboard switches the layout live (no reboot)
            if not want(f"kbdsettings {kind}") and not want("kbdsettings"):
                continue
            kgi = Path(tmp) / "ntos-kbdgui.img"
            with_cmdline(IMG, "keylog=1", kgi)

            def drive(m):
                time.sleep(1.5)
                m.move_abs(34, 742)                                      # start button
                time.sleep(0.3)
                m.click()
                time.sleep(1.0)
                m.move_abs(94, 402)                                      # "Settings": six above Video Player (Task Manager, Calculator, Mines, Paint, Claude between)
                m.click()
                time.sleep(2.0)
                for k in ("down", "down", "right", "right"):             # Appearance > Date & time > Keyboard; US > UK > German
                    m.cmd("sendkey " + k, 0.4)
                time.sleep(0.5)
                for k in ("y", "z", "bracket_left", "alt_r-q"):          # now typed on a German keyboard
                    m.cmd("sendkey " + k, 0.3)
            text, err = boot(kind, kgi, 2, a.timeout or 150, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or len(re.findall("NTOS: keylog", t)) >= 4,
                             a.verbose, f"kbdsettings-{kind}", script=("NTOS: desktop ok", drive), cpu="max")
            got = [int(x, 16) for x in re.findall(r"NTOS: keylog U[+]([0-9A-F]+)", text)]
            if got != [0x7A, 0x79, 0xFC, 0x40]:
                ok, info = False, "typed " + " ".join("%04X" % c for c in got) + ", expected 007A 0079 00FC 0040"
            elif "NTOS: keyboard layout de saved to /config/keyboard.conf" not in text:
                ok, info = False, "Settings did not save /config/keyboard.conf"
            else:
                ok, info = True, "Settings > Keyboard: US > UK > German live; y z ue AltGr+q typed 007A 0079 00FC 0040; config saved"
            report(f"kbd settings {kind}", ok, info, text, err)
        for kind in ("bios-floppy", "uefi"):
            if not want(f"power off {kind}") and not want("power off") and not want("power"):
                continue
            text, err = boot(kind, IMG, 2, a.timeout or 150, tmp, lambda t: "FAIL" in t or "PANIC" in t,
                             a.verbose, f"poweroff-{kind}", script=("NTOS: desktop ok", power_script(False)), cpu="max")
            ok, info = check_power_off(text, LAST_EXIT)
            report(f"power off {kind} smp=2", ok, info, text, err)
        for kind in ("bios-floppy", "uefi"):
            if not want(f"restart {kind}") and not want("restart") and not want("power"):
                continue
            # two full boots in one run: judged by progress (serial output still arriving), not by one wall-clock budget;
            # the total cap only guards against a guest that keeps printing forever
            text, err = boot(kind, IMG, 2, a.timeout or 600, tmp,
                             lambda t: "FAIL" in t or "PANIC" in t or len(re.findall(r"NTOS: desktop ok", t)) >= 2,
                             a.verbose, f"restart-{kind}", script=("NTOS: desktop ok", power_script(True)), cpu="max",
                             extra=["-action", "reboot=reset"], stall=90)
            ok, info = check_restart(text)
            report(f"restart {kind} smp=2", ok, info, text, err)
        if want("shots"):
            for theme in ("light", "dark"):
                img = IMG
                if theme == "dark":
                    img = Path(tmp) / "ntos-dark.img"
                    with_cmdline(IMG, "theme=dark", img)
                ppm = qdir / f"desktop-{theme}.ppm"
                text, err = boot("bios-floppy", img, 2, a.timeout or 120, tmp,
                                 lambda t: "FAIL" in t or "PANIC" in t or "NTOS: utest" in t, a.verbose, f"shot-{theme}",
                                 script=("NTOS: desktop ok", lambda m, ppm=ppm: (time.sleep(2.0), m.screendump(ppm))))
                ok, info = check_desktop_pixels(ppm, theme == "dark") if ppm.exists() else (False, "no screendump")
                if ok:
                    write_png(ppm, qdir / f"desktop-{theme}.png")
                report(f"desktop {theme}", ok, info + f" -> build/qemu/desktop-{theme}.png" if ok else info, text, err)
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
