# Driver roadmap

Goal: NTOS runs on a typical PC or laptop **without adding hardware**. Phase 1 is everything that can be
built and tested in QEMU 11 / VMware; phase 2 needs the owner's real machines (boot with `log=disk`, bring
`/disk/LOG.TXT` back). Sizes are LZMA-compressed estimates on the floppy (~975 KB free at the start).
"Firmware" means a closed vendor blob: add-on disk only (CLAUDE.md exception, see amd-driver.md).

## Have today

| Area | Supported |
|---|---|
| Ethernet | Intel 82540/82545 (e1000), 82574L (e1000e); Realtek RTL8139, RTL8169/8168/8161/8136; virtio-net |
| Sound | Intel HD Audio (any controller, generic codec path), AC'97 (Intel ICH) |
| Storage | ATA/IDE (PIO), AHCI/SATA, floppy (82077) |
| USB | xHCI + hubs (5 tiers), HID boot keyboard/mouse, Intel PCH port routing |
| Input | PS/2 keyboard + mouse, VMware absolute mouse, USB HID boot protocol |
| Display | UEFI GOP / VESA framebuffer, fixed 1024x768 (800x600 fallback) |
| Power | ACPI power off / restart |

## Phase 1: emulator-testable (in progress)

| Driver | QEMU device used for tests | Size | Owner | Status |
|---|---|---|---|---|
| Write-behind for slow media (floppy saves) | floppy | ~1 KB | ntos-51 | assigned |
| USB mass storage (BOT + SCSI) | `usb-storage` on `qemu-xhci` | ~12 KB | ntos-51 | assigned |
| Boot log to disk (`log=disk`) | any disk | ~1 KB | ntos-51 | assigned |
| NVMe | `nvme` | ~8 KB | ntos-51 | after USB storage |
| ATAPI CD-ROM (read-only ISO9660) | `ide-cd` | ~6 KB | ntos-51 | after NVMe |
| Native resolution at boot (EDID: VBE 4F15h, UEFI EDID protocol, `res=WxH`) | `VGA` / VMware | ~2 KB | ntos-f1 | in progress |
| Bochs/QEMU display (live mode change) | `VGA`, `bochs-display` | ~1 KB | ntos-f1 | next |
| VMware SVGA II (live mode, fit window, HW cursor) | `vmware-svga`, VMware Workstation | ~6 KB | ntos-f1 | next |
| Settings > Display: pick a resolution | (all of the above) | ~2 KB | ntos-f1 | next |
| Intel I210/I211 (igb family) | `igb` | ~4 KB | ntos-f1 | next |
| USB HID report parser (tablets, media keys, gaming mice) | `usb-tablet`, VMware USB | ~5 KB | ntos-e1 | after browser forms |
| USB Audio Class 1 (headsets, DACs) | `usb-audio` | ~8 KB | ntos-e1 | after HID parser |
| USB CDC-ECM/NCM Ethernet (many USB-C docks, RTL8153 in ECM mode) | `usb-net` | ~5 KB | ntos-e1 | after USB audio |
| EHCI (USB 2.0 on 2008-2013 PCs) | `usb-ehci`, `ich9-usb-ehci1` | ~10 KB | ntos-e1 | later |
| UHCI / OHCI (USB 1.1, pre-2008) | `ich9-usb-uhci1`, `pci-ohci` | ~8 KB each | ntos-e1 | later |
| HDA microphone input + jack detection | `hda-duplex` | ~4 KB | open | later |
| virtio-gpu 2D (live mode change in QEMU/KVM guests) | `virtio-vga` | ~3 KB | ntos-f1 | done |
| virtio-sound (playback, QEMU/KVM guests) | `virtio-sound-pci` | ~2 KB | ntos-f1 | done |

Phase 1 total: ~100 KB.

## Phase 2: needs a real PC (owner tests)

Before starting, the owner lists the hardware from Windows Device Manager (network adapters, sound, storage
controllers, mice and touchpads, display adapters) so only chips that are actually present get done.

| Driver | Found in | Size | Notes |
|---|---|---|---|
| Intel I219 / I217 / I218 | most Intel desktops + laptops since 2013 | ~4 KB | e1000e-like; PCH-specific init |
| Intel I225 / I226 (2.5 GbE) | desktop boards since 2020 | ~8 KB | new driver (igc) |
| Realtek RTL8125 (2.5 GbE), Killer E3000 | gaming boards since 2019 | ~6 KB | close to RTL8168 |
| Killer E2xxx (Atheros) | gaming laptops/boards | ~8 KB | |
| Broadcom NetXtreme (tg3) | Dell/HP/Lenovo business PCs | ~12 KB | |
| Realtek USB RTL8152/8153 (vendor mode) | USB-C docks, ultrabooks | ~6 KB | ECM mode covered in phase 1 |
| HDA codec fixes (Realtek ALC, Conexant, Cirrus) + HDMI/DP audio | onboard audio, monitors | ~10 KB | per-board quirks |
| SD card readers (SDHCI, Realtek RTS5xxx), eMMC | laptops | ~8-12 KB | |
| I2C-HID touchpads + touchscreens | most laptops since 2015 | ~20 KB | needs ACPI device enumeration |
| ACPI interpreter: power button, battery, AC, lid | laptops | ~40 KB | big; then S3 sleep (+10 KB, very hard) |
| Laptop backlight, special keys | laptops | ~5-8 KB | ACPI / Intel registers |
| CPU frequency, temperatures | all | ~5 KB | |
| Webcam (USB Video Class) | laptops | ~10 KB | VMware can pass a webcam through |
| Intel display control (live mode change on real PCs) | Intel iGPUs | ~30 KB | Haiku `intel_extreme` (MIT) as reference |
| VRAM drive (AMD/NVIDIA cards) | discrete GPUs | ~3 KB | no firmware needed |

## Add-on disks (firmware)

| Add-on | Contents | Notes |
|---|---|---|
| AMD-Driver | AMD GPU firmware + loader | see `amd-driver.md` |
| Wi-Fi (later) | Intel AX2xx / Realtek / MediaTek firmware + driver; WPA2/WPA3 (~25 KB shared, BearSSL) | ~85 KB code + 1-2 MB firmware per family |
| Bluetooth (later) | USB BT firmware + stack | 50 KB+ |
| Intel SOF audio DSP (later) | laptop DSP firmware | laptops with no plain HDA |

## Not planned

GPU acceleration/compute on real GPUs (see amd-driver.md), CUDA (proprietary, impossible), printers,
fingerprint readers.
