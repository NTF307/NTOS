# NTOS

A small x86_64 operating system with a modern desktop that fits on a single 1.44 MB floppy image,
boots on both legacy BIOS and UEFI PCs, and runs entirely from RAM.

The whole system (kernel, drivers, desktop, apps, fonts and a demo video) takes about 490 KB of the
floppy, compressed with LZMA. Nearly 1 MB stays free.

## What's in it

**Desktop and apps**
- A desktop with a compositing window manager, taskbar and start menu, plus light and dark themes.
- **Browser**: HTML and CSS (block, inline, tables, flexbox, floats), PNG/JPEG/BMP images, HTTPS and
  gzip. It has links, history, find-in-page and copy. It does not run JavaScript.
- **Claude**: a native chat client for the Claude API, with streaming replies and tool use
  (read/write files, run commands) behind approval prompts. There is also a console version.
- **Text editor**, **Files**, **Image viewer**, **Video player** (AVI with MJPEG video and PCM or
  ADPCM sound) and **Settings** (appearance, date and time, keyboard layout, storage).
- A console shell with `fetch`, `ping` and `play`.

**System**
- SMP kernel with preemptive scheduling and SMEP/SMAP/UMIP hardening.
- RAM drives: `/` and `/home` live in RAM. You can create more drives at `/ram/<name>`, sized as
  you like.
- Settings survive a reboot. Booted from an IDE or SATA disk, `/config` is saved to the boot disk
  and restored at startup. The boot disk is also mounted at `/disk` (FAT12/16/32, read-write,
  crash-safe write ordering).
- Networking: DHCP, DNS, TCP/UDP, TLS 1.2 (BearSSL) and HTTP/1.1.
- Keyboard layouts: us, uk, de, fr, es, it, se, no, dk, with AltGr and dead keys.
- Shut down and restart through ACPI.

**Drivers**
- Display: UEFI GOP / VESA framebuffer.
- Input: PS/2 keyboard and mouse, the VMware absolute mouse, and USB keyboards and mice through
  xHCI, including behind hubs.
- Network: Intel e1000/e1000e, Realtek RTL8139 and virtio-net.
- Sound: Intel HDA and AC'97.
- Storage: ATA (IDE) and AHCI (SATA).

## Runs on
- QEMU: BIOS (i440fx and q35) and UEFI (OVMF). Every change is tested there automatically.
- VMware Workstation: BIOS floppy, BIOS IDE disk and UEFI SATA disk.
- Real PCs: early testing. Please report what works and what doesn't on your hardware.

## Build (Windows)
Run every command in a PowerShell window, in the folder where you cloned the repo, unless a step says otherwise.

1. Install LLVM (in any folder): `winget install --id LLVM.LLVM -e`
2. Install NASM (in any folder): `winget install --id NASM.NASM -e`
3. Install QEMU (in any folder): `winget install --id SoftwareFreedomConservancy.QEMU -e`
4. Install Python 3.12 if you don't have it (in any folder): `winget install --id Python.Python.3.12 -e`
5. Check the toolchain: `python tools/toolchain.py`
   Success: every line shows a path and none says MISSING.
6. Build the floppy image: `python build.py image`
   Success: the last line reads `image: ...\build\ntos.img 1474560 bytes, free space on image: ...`.
7. Run it in QEMU with BIOS: `python build.py run`
   Success: a QEMU window boots to the NTOS desktop.
8. Or run it in QEMU with UEFI: `python build.py run --uefi`
   Success: the same desktop, booted through OVMF.

To boot a real PC, write `build/ntos.img` raw to a floppy or USB stick. For example, use Rufus in
"DD image" mode. The image boots with both BIOS and UEFI.

## Tests
Run each of these in the repo folder after `python build.py image`. Each one ends with
`N passed, 0 failed` (or `N checks, 0 failures`) when everything works.

- `python tools/qemutest.py`: boots the image in QEMU on every machine type and checks the
  kernel, apps, GUI, network, sound, browser, disk persistence and power off.
- `python tools/usbtest.py`: USB keyboard and mouse, including behind hubs and hot-unplug.
- `python tools/vmwaretest.py`: boots in VMware Workstation, if it is installed.
- `python host/build_host.py --test`, `python host/build_browser.py` and `python host/build_claude.py`:
  hosted unit tests of the portable code, run on Windows.
- `python tools/test_fat.py` and `python tools/test_ntlz.py`: the FAT file system and the boot-file
  LZMA decoder, under ASan/UBSan, including power-cut and corrupt-input fuzzing.

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the design and
[docs/THIRD_PARTY.md](docs/THIRD_PARTY.md) for vendored code.

## License
GNU GPL v3 or later, with attribution terms. See [LICENSE](LICENSE) and
[NOTICE](NOTICE). You may use, change and share NTOS, including for money,
but you must keep the source open, keep the credit to NTF307, and not present
it as your own work.
