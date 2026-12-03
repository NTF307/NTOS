# NTOS

A small x86_64 operating system that fits on a single 1.44 MB floppy image,
boots on both legacy BIOS and UEFI PCs, and runs entirely from RAM.

Status: **milestone 1 in progress** (boot to a framebuffer in QEMU).

## Planned
- Simple, classy GUI with an in-kernel compositor
- Text editor, image viewer, terminal, a native Claude agent app
- Web browser and video player (as add-on packages if they don't fit)
- Drivers: framebuffer, RAM disk, multicore (SMP), Intel HDA / AC'97 sound,
  Intel e1000/e1000e, Realtek RTL8139/8169, virtio-net

## Build (Windows)
1. Install the toolchain (any folder):
   `winget install --id LLVM.LLVM -e`
2. `winget install --id NASM.NASM -e`
3. `winget install --id SoftwareFreedomConservancy.QEMU -e`
4. Check it, in the repo root: `python tools/toolchain.py` — every line shows a path, none says MISSING.

Build and run commands arrive with milestone 1.

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the design.

## License
GNU GPL v3 or later, with attribution terms. See [LICENSE](LICENSE) and
[NOTICE](NOTICE). You may use, change and share NTOS, including for money,
but you must keep the source open, keep the credit to NTF307, and not present
it as your own work.
