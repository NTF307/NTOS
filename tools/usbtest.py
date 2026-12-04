# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""USB (xHCI + HID) boot tests in QEMU.

For each firmware (BIOS hdd, UEFI) and SMP setting, boots the image with a
qemu-xhci controller, a USB keyboard and a USB mouse attached, then:
  - checks the controller and both HID devices enumerate,
  - types a command into the console shell via the monitor (QEMU routes keys to
    the USB keyboard once it is active) and checks the shell ran it,
  - moves/clicks the mouse and checks the USB mouse delivered input,
  - hot-unplugs the mouse and checks the driver notices.

Run from the repo root: python tools/usbtest.py   (builds nothing: run build.py image first)
"""
import re
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import qemutest  # noqa: E402

USB_DEVS = ["-device", "qemu-xhci,id=xhci", "-device", "usb-kbd,bus=xhci.0", "-device", "usb-mouse,bus=xhci.0,id=umouse"]
# keyboard behind one hub, mouse behind two (tier 2: exercises the route string), like a front panel / monitor hub
HUB_DEVS = ["-device", "qemu-xhci,id=xhci", "-device", "usb-hub,bus=xhci.0,port=1,id=hub1",
            "-device", "usb-kbd,bus=xhci.0,port=1.1", "-device", "usb-hub,bus=xhci.0,port=1.2,id=hub2",
            "-device", "usb-mouse,bus=xhci.0,port=1.2.1,id=umouse"]
TABLET_DEVS = ["-device", "qemu-xhci,id=xhci", "-device", "usb-tablet,bus=xhci.0,id=utablet"]
devs = USB_DEVS

_orig_machine_args = qemutest.machine_args


def machine_args_usb(*a, **kw):
    return _orig_machine_args(*a, **kw) + devs


def script(m):
    time.sleep(2.0)                               # let the console shell reach its prompt
    m.type("echo usb-ntos-ok\n")
    m.move(20, 20)
    m.click()
    time.sleep(0.5)
    m.cmd("device_del umouse", 1.0)              # hot-unplug


def check(text):
    need = [
        (r"NTOS: usb xhci ok .* ports=\d+", "controller"),
        (r"NTOS: usb kbd ok port=\d+", "keyboard enumerated"),
        (r"NTOS: usb mouse ok port=\d+", "mouse enumerated"),
        (r"NTOS: usb kbd input seen", "keyboard input over USB"),
        (r"NTOS: usb mouse input seen", "mouse input over USB"),
        (r"(?m)^usb-ntos-ok\s*$", "shell ran the typed command"),
        (r"NTOS: usb: port \d+: device removed", "hot-unplug detected"),
    ]
    missing = [what for rx, what in need if not re.search(rx, text)]
    if "NTOS stopped" in text or "PANIC" in text:
        missing.append("kernel panic")
    return (not missing), ("ok" if not missing else "missing: " + ", ".join(missing))


def check_hub(text):
    ok, why = check(text.replace("device removed from hub port", "device removed"))
    extra = [(r"NTOS: usb hub ok port=\d+ tier=0 ", "first hub"), (r"NTOS: usb hub ok port=\d+ tier=1 ", "nested hub"),
             (r"NTOS: usb kbd ok .*behind a hub", "keyboard behind the hub"), (r"NTOS: usb mouse ok .*behind a hub", "mouse behind two hubs"),
             (r"device removed from hub port", "hot-unplug behind a hub")]
    miss = [w for rx, w in extra if not re.search(rx, text)]
    if miss:
        ok, why = False, ("" if why == "ok" else why + "; ") + "missing: " + ", ".join(miss)
    return ok, why


def main():
    global devs
    qemutest.machine_args = machine_args_usb
    img = qemutest.IMG
    if not Path(img).exists():
        print("usbtest: build the image first (python build.py image)")
        return 2
    passed = failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        shell_img = Path(tmp) / "usb-console.img"
        qemutest.with_cmdline(img, "console=1", shell_img)
        for kind in ("bios-hdd", "uefi"):
            for smp in (1, 4):
                label = f"usb-{kind}-smp{smp}"
                text, err = qemutest.boot(kind, shell_img, smp, 60, tmp,
                                          lambda t: "usb-ntos-ok" in t and "device removed" in t,
                                          False, label, script=(r"NTOS: usb kbd ok", script))
                ok, why = check(text)
                print(f"{'PASS' if ok else 'FAIL'}  {label:22} {why}")
                if not ok:
                    for line in text.splitlines():
                        if "usb" in line.lower() or "panic" in line.lower() or "stopped" in line.lower():
                            print("      | " + line)
                    if err.strip():
                        print("      qemu: " + err.strip()[:300])
                passed += ok
                failed += not ok
        devs = HUB_DEVS
        for kind in ("bios-hdd", "uefi"):
            label = f"usb-hub-{kind}"
            text, err = qemutest.boot(kind, shell_img, 2, 60, tmp,
                                      lambda t: "usb-ntos-ok" in t and "device removed" in t,
                                      False, label, script=(r"NTOS: usb mouse ok", script))
            ok, why = check_hub(text)
            print(f"{'PASS' if ok else 'FAIL'}  {label:22} {why}")
            if not ok:
                for line in text.splitlines():
                    if "usb" in line.lower() or "panic" in line.lower():
                        print("      | " + line)
            passed += ok
            failed += not ok
        devs = TABLET_DEVS                                         # absolute pointer through the HID report descriptor (vmmouse off)
        tab_img = Path(tmp) / "usb-tablet.img"
        qemutest.with_cmdline(img, "vmmouse=0", tab_img)
        qdir = Path(qemutest.ROOT) / "build" / "qemu"
        for kind in ("bios-hdd", "uefi"):
            label = f"usb-tablet-{kind}"
            run, _ = qemutest.gui_script(qdir, absolute=True)
            text, err = qemutest.boot(kind, tab_img, 2, 120, tmp,
                                      lambda t: "FAIL" in t or "PANIC" in t or 'title="About NTOS"' in t,
                                      False, label, script=("NTOS: desktop ok", run), cpu="max")
            time.sleep(2)
            ok, why = qemutest.check_gui(text, qdir)
            if ok and not re.search(r"NTOS: usb tablet ok port=\d+ .*\(report descriptor\)", text):
                ok, why = False, "tablet was not set up from its report descriptor"
            if ok and "NTOS: usb tablet input seen" not in text:
                ok, why = False, "no absolute reports arrived"
            if ok and "vmmouse input seen" in text:
                ok, why = False, "the pointer came from vmmouse, not the tablet"
            print(f"{'PASS' if ok else 'FAIL'}  {label:22} " + ("start menu opened by clicking at absolute positions: " + why if ok else why))
            passed += ok
            failed += not ok
        devs = USB_DEVS
        lay_img = Path(tmp) / "usb-layout.img"                      # layout over USB HID: the same keys as qemutest's keyboard test
        qemutest.with_cmdline(img, "console=1 layout=de keylog=1", lay_img)
        keys, want = qemutest.KBD_CASES["de"]
        for kind in ("bios-hdd", "uefi"):
            label = f"usb-layout-de-{kind}"
            text, err = qemutest.boot(kind, lay_img, 2, 90, tmp,
                                      lambda t: "PANIC" in t or len(re.findall("NTOS: keylog", t)) >= len(want),
                                      False, label, script=(r"NTOS: usb kbd ok", lambda m: (time.sleep(2.0), qemutest.kbd_script(keys)(m))))
            ok, why = qemutest.check_kbd(text, "de")
            if ok and "NTOS: usb kbd input seen" not in text:
                ok, why = False, "keys did not arrive over USB"
            print(f"{'PASS' if ok else 'FAIL'}  {label:22} {why}")
            passed += ok
            failed += not ok
    print(f"\n{passed} passed, {failed} failed, {passed + failed} total")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
