# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Boot build/ntos.img in VMware Workstation (headless, via vmrun) and check the serial log.

For each configuration a throwaway VM is created in a temp folder (never touches the user's VMs):
  bios-floppy   BIOS firmware, image as the virtual floppy, e1000, PS/2 + vmmouse
  bios-disk     BIOS firmware, image as a raw IDE disk (flat VMDK descriptor)
  uefi-disk     EFI firmware, image as a raw SATA disk
The guest's COM1 goes to a file; we wait for the boot markers (kernel ok, user ok, utest ok, desktop ok,
the VMware absolute mouse) and for no panic, then power the VM off hard and delete it.

Run from the repo root: python tools/vmwaretest.py [--only NAME[,NAME]] [--timeout S] [--keep]
Skips (exit 0) when VMware Workstation's vmrun.exe is not installed.
"""
import argparse
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import qemutest                                        # noqa: E402  (with_cmdline: the image with kernel command line words)
IMG = ROOT / "build" / "ntos.img"
VMRUN_CANDIDATES = [Path(r"C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe"),
                    Path(r"C:\Program Files\VMware\VMware Workstation\vmrun.exe")]

CONFIGS = {
    "bios-floppy": dict(firmware="bios", disk=None),
    "bios-disk": dict(firmware="bios", disk="ide"),
    "uefi-disk": dict(firmware="efi", disk="sata"),
    # powertest=off: the desktop shuts down by its normal path (close requests, then SYS_POWER) a moment after it is up.
    # Pass = ACPI S5 was written (serial) and the VM is gone from `vmrun list` within POWER_OFF_WAIT seconds.
    "power-off": dict(firmware="bios", disk=None, powertest="off"),
    "power-off-uefi": dict(firmware="efi", disk="sata", powertest="off"),
    # mode=1280x720: the desktop switches the resolution live through the VMware SVGA II driver
    "mode-uefi": dict(firmware="efi", disk="sata", cmdline="mode=1280x720",
                      need=[(r"NTOS: display: 1280x720 \(vmware-svga\)", "SVGA II switched to 1280x720"),
                            (r"NTOS: desktop: display 1280x720 set", "desktop followed the new mode")]),
    # the paravirtual vmxnet3 NIC instead of e1000 (no DHCP on this host: driver activation + link only)
    "vmxnet3-uefi": dict(firmware="efi", disk="sata", nic="vmxnet3", guest="otherlinux-64",
                         need=[(r"NTOS: vmxnet3: link (up|down)", "vmxnet3 activated (link depends on the host network)"),
                               (r"NTOS: net: eth0 mac=00:0c:29", "registered as eth0 with the VMware MAC")]),
}
POWER_OFF_WAIT = 20

POWER_NEED = [
    (r"NTOS: kernel ok", "kernel started"),
    (r"NTOS: desktop ok", "desktop started"),
    (r"NTOS: power: off requested", "SYS_POWER(off) reached the kernel"),
    (r"NTOS: power: S5 SLP_TYP \d+/\d+", "ACPI S5 sleep type found and written"),
]

NEED = [
    (r"NTOS: kernel ok", "kernel started"),
    (r"NTOS: user ok", "first user process ran"),
    (r"NTOS: utest ok passed=\d+ failed=0", "userspace self-test passed"),
    (r"NTOS: desktop ok", "desktop started"),
    (r"VMware absolute mouse \(vmmouse\)", "PS/2 mouse switched to vmmouse absolute mode"),
]


def vmx_text(name, cfg, img_name):
    lines = [
        '.encoding = "UTF-8"', 'config.version = "8"', 'virtualHW.version = "21"',
        f'displayName = "ntos-test-{name}"', f'guestOS = "{cfg.get("guest", "other-64")}"',
        'memsize = "512"', 'numvcpus = "2"', f'firmware = "{cfg["firmware"]}"',
        'serial0.present = "TRUE"', 'serial0.fileType = "file"', 'serial0.fileName = "serial.txt"',
        'serial0.tryNoRxLoss = "FALSE"',
        'ethernet0.present = "TRUE"', 'ethernet0.connectionType = "nat"', f'ethernet0.virtualDev = "{cfg.get("nic", "e1000")}"',
        'ethernet0.addressType = "generated"', 'ethernet0.startConnected = "TRUE"',
        'mks.enable3d = "FALSE"', 'svga.present = "TRUE"',
        'msg.autoAnswer = "TRUE"', 'tools.syncTime = "FALSE"', 'isolation.tools.hgfs.disable = "TRUE"',
        'usb.present = "FALSE"', 'sound.present = "FALSE"',
    ]
    if cfg.get("nic") == "vmxnet3":                    # a PCIe device: VMware places it behind a PCIe root port
        lines += ['pciBridge4.present = "TRUE"', 'pciBridge4.virtualDev = "pcieRootPort"', 'pciBridge4.functions = "8"']
    if cfg["disk"] is None:
        lines += ['floppy0.present = "TRUE"', 'floppy0.fileType = "file"', f'floppy0.fileName = "{img_name}"',
                  'bios.bootOrder = "floppy"']
    else:
        lines += ['floppy0.present = "FALSE"']
        bus = cfg["disk"]
        if bus == "sata":
            lines += ['sata0.present = "TRUE"', 'sata0:0.present = "TRUE"', 'sata0:0.fileName = "ntos.vmdk"']
        else:
            lines += ['ide0:0.present = "TRUE"', 'ide0:0.fileName = "ntos.vmdk"']
    return "\n".join(lines) + "\n"


def vmdk_text(img_name, size):
    sectors = size // 512
    return ("# Disk DescriptorFile\nversion=1\nCID=fffffffe\nparentCID=ffffffff\ncreateType=\"monolithicFlat\"\n\n"
            f"RW {sectors} FLAT \"{img_name}\" 0\n\n"
            "ddb.virtualHWVersion = \"21\"\nddb.geometry.cylinders = \"80\"\nddb.geometry.heads = \"2\"\n"
            "ddb.geometry.sectors = \"18\"\nddb.adapterType = \"ide\"\n")


def vm_running(vmrun, vmx):
    r = subprocess.run([str(vmrun), "-T", "ws", "list"], capture_output=True, text=True, timeout=60)
    return str(vmx).lower() in (r.stdout + r.stderr).lower()


def power_wait(vmrun, vmx, serial, timeout):
    """boot with powertest=off: wait for the S5 write, then for the VM to disappear from `vmrun list`"""
    deadline = time.time() + timeout
    text = ""
    s5_at = None
    seen = False                                           # vmrun list must show the VM while it runs, or 'gone' proves nothing
    while time.time() < deadline:
        text = serial.read_text(errors="replace") if serial.exists() else ""
        if not seen:
            seen = vm_running(vmrun, vmx)
        if "PANIC" in text or "NTOS stopped" in text:
            break
        if s5_at is None and re.search(r"NTOS: power: S5 SLP_TYP", text):
            s5_at = time.time()
        if s5_at is not None and not vm_running(vmrun, vmx):
            break
        if s5_at is not None and time.time() - s5_at > POWER_OFF_WAIT:
            break
        time.sleep(1.0)
    gone = not vm_running(vmrun, vmx)
    if not gone:
        subprocess.run([str(vmrun), "-T", "ws", "stop", str(vmx), "hard"], capture_output=True, text=True, timeout=120)
    missing = [what for rx, what in POWER_NEED if not re.search(rx, text)]
    if "PANIC" in text:
        missing.insert(0, "kernel panic")
    if "did not power" in text:
        missing.append("the kernel reports that S5 did not power the machine off")
    if not seen:
        missing.append("vmrun list never showed the VM (cannot tell when it is off)")
    if not missing and not gone:
        missing.append("the VM was still running %d s after the S5 write" % POWER_OFF_WAIT)
    if missing:
        return False, "missing: " + ", ".join(missing), text
    typ = re.search(r"S5 SLP_TYP (\d+/\d+)", text)
    return True, "powered off by ACPI S5 (SLP_TYP %s), VM gone from vmrun list after %.0f s" % (typ.group(1) if typ else "?", time.time() - s5_at), text


def run_one(vmrun, name, cfg, timeout, keep):
    d = Path(tempfile.mkdtemp(prefix=f"ntos-vmw-{name}-"))
    try:
        if cfg.get("powertest"):
            qemutest.with_cmdline(IMG, "powertest=" + cfg["powertest"], d / "ntos.img")
        elif cfg.get("cmdline"):
            qemutest.with_cmdline(IMG, cfg["cmdline"], d / "ntos.img")
        else:
            shutil.copyfile(IMG, d / "ntos.img")
        if cfg["disk"]:
            (d / "ntos.vmdk").write_text(vmdk_text("ntos.img", IMG.stat().st_size))
        vmx = d / "ntos.vmx"
        vmx.write_text(vmx_text(name, cfg, "ntos.img"))
        serial = d / "serial.txt"
        r = subprocess.run([str(vmrun), "-T", "ws", "start", str(vmx), "nogui"], capture_output=True, text=True, timeout=120)
        if r.returncode:
            return False, f"vmrun start failed: {(r.stdout + r.stderr).strip()[:300]}", ""
        if cfg.get("powertest"):
            return power_wait(vmrun, vmx, serial, timeout)
        deadline = time.time() + timeout
        text = ""
        while time.time() < deadline:
            text = serial.read_text(errors="replace") if serial.exists() else ""
            if "PANIC" in text or "NTOS stopped" in text:
                time.sleep(1.0)
                text = serial.read_text(errors="replace")
                break
            if all(re.search(rx, text) for rx, _ in NEED + cfg.get("need", [])):
                break
            time.sleep(1.0)
        subprocess.run([str(vmrun), "-T", "ws", "stop", str(vmx), "hard"], capture_output=True, text=True, timeout=120)
        missing = [what for rx, what in NEED + cfg.get("need", []) if not re.search(rx, text)]
        if cfg.get("disk") in ("ide", "sata"):                   # the boot volume must be found on the virtual IDE disk and /config saved there
            for rx, what in ((r"NTOS: disk: /disk = (ata|sata)\d FAT12", "boot volume mounted at /disk"),
                             (r"NTOS: persist: /config is saved to the boot medium", "/config persistence enabled")):
                if not re.search(rx, text):
                    missing.append(what)
        if "PANIC" in text:
            missing.insert(0, "kernel panic")
        net = re.search(r"NTOS: net: .*?(\d+\.\d+\.\d+\.\d+)", text)
        info = "ok" if not missing else "missing: " + ", ".join(missing)
        if not missing:
            src = re.search(r"kernel ok source=(\w+)", text)
            info += f" | source={src.group(1) if src else '?'} | net={'ok ' + net.group(1) if net else '-'}"
        return not missing, info, text
    finally:
        if keep:
            print(f"      kept: {d}")
        else:
            for _ in range(10):
                try:
                    shutil.rmtree(d)
                    break
                except OSError:
                    time.sleep(1.0)                    # vmware-vmx may still hold the files for a moment


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only")
    ap.add_argument("--timeout", type=int, default=180)
    ap.add_argument("--keep", action="store_true", help="keep the temp VM folders")
    ap.add_argument("-v", "--verbose", action="store_true")
    a = ap.parse_args()
    vmrun = next((p for p in VMRUN_CANDIDATES if p.exists()), None)
    if not vmrun:
        print("vmwaretest: VMware Workstation (vmrun.exe) not found, skipping")
        return 0
    if not IMG.exists():
        print("vmwaretest: build the image first (python build.py image)")
        return 2
    only = set(a.only.split(",")) if a.only else None
    passed = failed = 0
    for name, cfg in CONFIGS.items():
        if only and name not in only:
            continue
        ok, info, text = run_one(vmrun, name, cfg, a.timeout, a.keep)
        print(f"{'PASS' if ok else 'FAIL'}  vmware {name:12} {info}")
        if not ok or a.verbose:
            for line in text.splitlines():
                if line.startswith("NTOS") or "PANIC" in line or "RIP=" in line or line.startswith("stage2"):
                    print("      | " + line[:200])
        passed += ok
        failed += not ok
    print(f"\n{passed} passed, {failed} failed, {passed + failed} total")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
