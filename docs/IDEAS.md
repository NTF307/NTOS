# Ideas and feature notes

Every feature talked about, so it can be picked up later. Newest decisions at the top of each section.
Status: **done** (on main), **doing** (someone is on it), **planned** (agreed, not started), **idea** (discussed,
not decided), **no** (decided against, with the reason). Detailed plans live in `docs/design/`.

## Releases
- **done** 0.5.0 tagged (`v0.5.0`); version lives in `include/ntos/version.h`, history in `CHANGELOG.md`.
- **idea** GitHub Release page with `ntos.img` attached for each tag.
- **idea** CI: build the image and run the host tests on every push.
- **planned** 0.6.0 when forms, floppy support and the add-on disk land.

## Browser
- **done** 1.1: `file://`, session cookies, debounced resize re-layout, position:relative (block), anchors.
- **done** 1.2: SameSite cookies, @media re-evaluated on resize, inline position:relative.
- **doing** 2.0 forms (ntos-e1, in review): inputs, textarea, checkbox/radio/select, GET/POST, DuckDuckGo HTML
  as start page.
- **planned** JavaScript size test: QuickJS-ng (MIT) built freestanding, report size + RAM; then decide main
  floppy vs add-on. Expect simple scripts only; big sites (Google, YouTube, Gmail) will still not work.
- **idea** More CSS: grid, better floats, @media range syntax and height queries.
- **idea** SameSite on top-level cross-site navigation; a public suffix list for the site heuristic.
- **idea** File inputs in forms; select popup with more than 8 rows.
- **no** "Full HTML5 + CSS + JS" (every major site): far beyond a floppy-sized browser.

## Display
- **done** Native resolution at boot from EDID, `res=WxH` override, 1920x1200 cap keeping the aspect.
- **done** Live mode change: Bochs/QEMU DISPI driver, compositor + wm resize, SYS_DISPLAY_MODES/SET;
  Settings > Display mode picker saved to `/config/display.conf`, re-applied by the desktop at boot.
- **planned** VMware SVGA II driver (live modes, hardware cursor) (ntos-f1, next).
- **idea** "Keep this resolution?" with a 15 s automatic revert (matters once real-PC drivers can switch modes).
- **idea** UEFI: OVMF does not publish EDID to loaders, real firmware usually does; check on the owner's PCs.
- **idea** VMware "fit guest to window" (needs the VMware tools RPC protocol).
- **idea** UI scaling 1.5x/2x for high-DPI screens.
- **idea** SIMD (SSE2/AVX2) for compositing, image/video decoding and fonts: 2-4x faster drawing.
- **idea** virtio-gpu driver.
- **idea** Intel display control on real PCs (~30 KB; Haiku `intel_extreme`, MIT, as reference).
- **idea** VRAM drive: spare memory of AMD/NVIDIA cards as a RAM drive (~3 KB, no firmware).
- **idea** Intel blitter (2D on the GPU) and hand-written Intel compute kernels: showpieces, low value.
- **no** CUDA (proprietary, impossible); full GPU stacks (5-25 MB per vendor).

## Add-on disks
- **planned** Add-on format (`ADDONS/` folder, compressed packages + manifest) and Settings > Add-ons to install
  into RAM or `/disk`. NTOS runs from RAM, so the boot floppy can be swapped for an add-on floppy after boot.
- **planned** AMD-Driver add-on: AMD GPU firmware + loader (`docs/design/amd-driver.md`; waiting for the GPU model).
- **idea** Wi-Fi add-on, Bluetooth add-on, Intel SOF audio add-on (all need vendor firmware).
- **idea** Extras that may not fit the main floppy: full font set, demo videos, more apps.

## Drivers
Full list, sizes and owners: `docs/design/drivers.md` (phase 1 emulator-testable, phase 2 real PC).

## Storage and persistence
- **done** /disk + /config write-through (ATA, AHCI, floppy), Claude API key saved with /config.
- **doing** Write-behind for slow media, USB mass storage, `log=disk` boot log, then NVMe, ATAPI CD (ntos-51).
- **idea** Save /home and RAM drives to disk, not only /config.
- **idea** A journal so power cuts cannot tear FAT12 entries at all.

## Networking
- **done** Settings > Network (DHCP / manual), `ifconfig dhcp|static`, network.conf applied at boot.
- **idea** Avoid the brief DHCP request at boot when a static address is saved (kernel could read the config).
- **idea** vmxnet3 driver (VMware's fast virtual NIC).

## Input
- **done** Bigger input queues (typed paste from VMware).
- **planned** USB HID report parser (ntos-e1).
- **idea** Check VMware typed paste again with the bigger queues (owner to test).

## Apps
Candidates discussed (sizes are compressed estimates):
- **idea** Terminal app in a window (shell + ANSI colours), ~10-15 KB.
- **idea** Task manager (processes, CPU, memory, kill), ~10 KB.
- **idea** Calculator, clock/calendar, notes, paint, ~5-20 KB each.
- **idea** Screenshots (PrtSc -> PNG), ~5 KB.
- **idea** ZIP/GZIP extract in Files (inflate exists), ~10 KB.
- **idea** Music player: MP3 + OGG, ~30-50 KB.
- **idea** MPEG-1 video, ~30-40 KB (was on hold).
- **idea** PDF viewer (text + images), ~60-100 KB.
- **idea** Games: minesweeper, solitaire, snake, falling blocks, ~5-15 KB each.
- **idea** Desktop wallpapers, ~20-60 KB.
- **idea** More fonts (bold/italic families, monospace, wider Unicode), ~50-150 KB.
- **idea** Package-free app installer from /disk, ~5 KB.

## System / power
- **idea** ACPI interpreter: power button, battery, AC, lid; then sleep (S3).
- **idea** CPU frequency and temperatures.

## Owner to test on real hardware
- Front-panel USB mouse with hub support (if it fails: board/CPU model).
- VMware typed paste with the bigger input queues.
- Device Manager list (network, sound, storage, touchpad, display) to choose phase 2 drivers.
- AMD GPU model for AMD-Driver.
