# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Locate the NTOS toolchain on Windows (or PATH elsewhere).

Usage:
    from toolchain import tool
    subprocess.run([tool("clang"), ...])
"""
import os
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build"

_CANDIDATES = {
    "clang":     [r"C:\Program Files\LLVM\bin\clang.exe"],
    "ld.lld":    [r"C:\Program Files\LLVM\bin\ld.lld.exe"],
    "lld-link":  [r"C:\Program Files\LLVM\bin\lld-link.exe"],
    "llvm-objcopy": [r"C:\Program Files\LLVM\bin\llvm-objcopy.exe"],
    "llvm-size": [r"C:\Program Files\LLVM\bin\llvm-size.exe"],
    "nasm":      [os.path.expandvars(r"%LOCALAPPDATA%\bin\NASM\nasm.exe"),
                  r"C:\Program Files\NASM\nasm.exe"],
    "qemu-system-x86_64": [r"C:\Program Files\qemu\qemu-system-x86_64.exe"],
}

_FIRMWARE = {
    "ovmf-code": [r"C:\Program Files\qemu\share\edk2-x86_64-code.fd"],
}


def tool(name: str) -> str:
    found = shutil.which(name)
    if found:
        return found
    for cand in _CANDIDATES.get(name, []):
        if Path(cand).is_file():
            return cand
    raise FileNotFoundError(f"toolchain: cannot find '{name}'. Install it (see README.md).")


def firmware(name: str) -> str:
    for cand in _FIRMWARE.get(name, []):
        if Path(cand).is_file():
            return cand
    raise FileNotFoundError(f"toolchain: cannot find firmware '{name}'.")


if __name__ == "__main__":
    for n in list(_CANDIDATES) + list(_FIRMWARE):
        try:
            p = tool(n) if n in _CANDIDATES else firmware(n)
            print(f"{n:22} {p}")
        except FileNotFoundError as e:
            print(f"{n:22} MISSING")
