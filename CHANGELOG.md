# Changelog

The version lives in `include/ntos/version.h`; every release gets an entry here and a `vX.Y.Z` git tag.

## 0.5.0 — 2026-12-04

First tagged release: a usable desktop OS on one 1.44 MB floppy, booting BIOS or UEFI and running from RAM.

- **Boot**: BIOS (floppy, hard disk, USB stick) and UEFI loaders; kernel and RAM disk LZMA-compressed on the floppy.
- **Kernel**: x86_64, SMP, preemptive scheduler, user processes, pipes, RAM file system, RAM drives.
- **Desktop**: compositing window manager, light/dark theme, taskbar and start menu, keyboard layouts
  (US, UK, DE, FR, ES, IT, SE, NO, DK).
- **Apps**: Files, Text Editor, Image Viewer (PNG/JPEG/BMP), Video player (AVI), Settings, Claude chat
  (Anthropic API over TLS), web browser (HTML/CSS subset, https, `file://`, session cookies), shell.
- **Networking**: e1000/e1000e, RTL8139/8169 and virtio-net; DHCP or a static address (Settings > Network,
  `ifconfig dhcp|static`); DNS, TCP, TLS 1.2/1.3 (BearSSL), HTTP/1.1.
- **Audio**: Intel HD Audio and AC'97, master volume in Settings > Sound.
- **USB**: xHCI with hubs (up to 5 tiers), HID keyboard and mouse, Intel PCH port routing.
- **Storage**: ATA (IDE) and AHCI (SATA); the boot volume is mounted at `/disk`; `/config` (all settings,
  including the Claude API key) is written through to it and restored at boot.
- **VMs**: QEMU, VMware Workstation (vmmouse absolute pointer), real PCs.
