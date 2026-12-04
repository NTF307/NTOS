# NTOS — rules for every Claude session working in this repo

NTOS is a small x86_64 OS that boots from one 1.44 MB floppy image (BIOS or UEFI)
and runs entirely from RAM. Read `docs/ARCHITECTURE.md` before writing code.

## Team & ownership
- **The coordinator** (currently session `ntos-f1`; run ListAgents if unsure) owns `include/ntos/` (frozen interfaces), `docs/`,
  `CLAUDE.md`, merges into `main`, and pushes to GitHub. Only the coordinator pushes.
- **Workers** each work on their own branch in their own git worktree under
  `.worktrees/<name>` and only edit the directories assigned to them.
- Need a change in `include/ntos/` or another worker's directory? Do NOT edit
  it. Message the coordinator with the exact proposed change and why.
- When a task is done: commit on your branch, run the tests, then message
  the coordinator with the branch name, what works, test output (pass/fail counts),
  and anything left undone. Don't merge into main yourself.

## Feature notes
- Every feature discussed with the owner (or proposed in a report) goes into `docs/IDEAS.md` with its status
  (done / doing / planned / idea / no). Workers send additions to the coordinator, who keeps the file.

## Toolchain (native Windows, no WSL)
- clang/lld (LLVM 23), NASM 3, QEMU 11, Python 3.12. Paths are discovered by
  `tools/toolchain.py` — import it instead of hardcoding paths.
- Kernel/userspace C: `--target=x86_64-unknown-elf -ffreestanding -fno-stack-protector
  -fno-pic -mno-red-zone -mcmodel=kernel (kernel only) -Os -std=c11 -Wall -Wextra`.
  No libc in the OS; use `lib/`.
- UEFI loader: `--target=x86_64-unknown-windows -ffreestanding -fshort-wchar
  -mno-red-zone`, linked with `lld-link /subsystem:efi_application`.
- Hosted (Windows) builds of portable code: plain clang for Windows, under `host/`.
- Build scripts are Python, runnable from PowerShell in the repo root.

## Code rules
- C11 + NASM (Intel syntax). Assembly only where C cannot do it.
- Size matters: the whole floppy image must stay <= 1,474,560 bytes. Every
  milestone report includes the size of each produced binary and the floppy free space
  (NTOS.SYS and RAMDISK.IMG go on the floppy LZMA-compressed; `build.py image` prints both sizes).
- Portable code (GUI toolkit, decoders, net stack, TLS, apps logic) must not
  include kernel internals: only `include/ntos/*.h` and `lib/`. That's what
  lets it be built and tested on Windows under `host/`.
- GUI colors live only in `gui/theme.h`. After any visual change, grep for hex
  color literals outside the theme module and fix any found.
  Exempt: web-content defaults in the browser engine (UA stylesheet in browser/style.c, CSS named
  colours in browser/css.c). Browser chrome still uses theme colours only.
- Third-party code: permissive licenses only (MIT/BSD/ISC/zlib/public domain;
  font files may also be SIL OFL).
  Vendor it under `third_party/<name>/` with its LICENSE file, and note it in
  `docs/THIRD_PARTY.md`.
- Exception, decided by the owner: redistributable binary firmware (e.g. AMD GPU microcode) may ship
  ONLY on a separate add-on disk (first one: "AMD-Driver"), never on the main NTOS floppy and never
  committed to this repo. A build script downloads it from linux-firmware at a pinned commit, checks
  SHA-256 hashes, and packs it with its license text. The NTOS driver code that loads it is ours (GPL).
- License: GPL-3.0-or-later with the attribution terms in `NOTICE`. Every
  source file we write (C, headers, asm, Python) starts with these two lines,
  in that language's comment syntax:
      SPDX-License-Identifier: GPL-3.0-or-later
      Copyright (C) 2026 NTF307 and NTOS contributors
  Vendored third-party files keep their own headers unchanged.
- No secrets in the repo (API keys go in a runtime config on the RAM disk, never committed).

## Testing
- `python tools/qemutest.py` boots the image headless in QEMU (BIOS and UEFI)
  and checks serial output for expected markers. Every boot-affecting change
  must pass it before you report done.
- `python tools/usbtest.py` boots with qemu-xhci + USB keyboard/mouse (BIOS/UEFI) and
  checks enumeration, typed input, mouse input and hot-unplug. Run it after any
  change to kernel/usb/, kernel/input.c or the PCI/scheduler code.
- `python tools/test_ntlz.py` round-trips the boot-file LZMA decoder (`lib/lzma.c`) against Python's encoder,
  under ASan/UBSan, including corrupt and truncated input. Run it after any change to `lib/lzma.c` or `tools/ntlz.py`.
- Hosted unit tests live next to the code they test and run via the host build.
- Report real pass/fail counts; never claim something works without running it.
