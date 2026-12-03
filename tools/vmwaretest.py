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
IMG = ROOT / "build" / "ntos.img"
VMRUN_CANDIDATES = [Path(r"C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe"),
                    Path(r"C:\Program Files\VMware\VMware Workstation\vmrun.exe")]

CONFIGS = {
    "bios-floppy": dict(firmware="bios", disk=None),
    "bios-disk": dict(firmware="bios", disk="ide"),
    "uefi-disk": dict(firmware="efi", disk="sata"),
}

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
        f'displayName = "ntos-test-{name}"', 'guestOS = "other-64"',
        'memsize = "512"', 'numvcpus = "2"', f'firmware = "{cfg["firmware"]}"',
        'serial0.present = "TRUE"', 'serial0.fileType = "file"', 'serial0.fileName = "serial.txt"',
        'serial0.tryNoRxLoss = "FALSE"',
        'ethernet0.present = "TRUE"', 'ethernet0.connectionType = "nat"', 'ethernet0.virtualDev = "e1000"',
        'ethernet0.addressType = "generated"', 'ethernet0.startConnected = "TRUE"',
        'mks.enable3d = "FALSE"', 'svga.present = "TRUE"',
        'msg.autoAnswer = "TRUE"', 'tools.syncTime = "FALSE"', 'isolation.tools.hgfs.disable = "TRUE"',
        'usb.present = "FALSE"', 'sound.present = "FALSE"',
    ]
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


def run_one(vmrun, name, cfg, timeout, keep):
    d = Path(tempfile.mkdtemp(prefix=f"ntos-vmw-{name}-"))
    try:
        shutil.copyfile(IMG, d / "ntos.img")
        if cfg["disk"]:
            (d / "ntos.vmdk").write_text(vmdk_text("ntos.img", IMG.stat().st_size))
        vmx = d / "ntos.vmx"
        vmx.write_text(vmx_text(name, cfg, "ntos.img"))
        serial = d / "serial.txt"
        r = subprocess.run([str(vmrun), "-T", "ws", "start", str(vmx), "nogui"], capture_output=True, text=True, timeout=120)
        if r.returncode:
            return False, f"vmrun start failed: {(r.stdout + r.stderr).strip()[:300]}", ""
        deadline = time.time() + timeout
        text = ""
        while time.time() < deadline:
            text = serial.read_text(errors="replace") if serial.exists() else ""
            if "PANIC" in text or "NTOS stopped" in text:
                time.sleep(1.0)
                text = serial.read_text(errors="replace")
                break
            if all(re.search(rx, text) for rx, _ in NEED):
                break
            time.sleep(1.0)
        subprocess.run([str(vmrun), "-T", "ws", "stop", str(vmx), "hard"], capture_output=True, text=True, timeout=120)
        missing = [what for rx, what in NEED if not re.search(rx, text)]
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
