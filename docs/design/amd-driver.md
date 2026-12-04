# AMD-Driver add-on: design notes (not started)

Status: idea, parked. Decided so far: it ships as a **separate add-on disk named "AMD-Driver"**, never on the
main NTOS floppy; the firmware is never committed (CLAUDE.md, third-party exception).

## Why an add-on

Since GCN (2012) an AMD GPU runs nothing but its video BIOS until the OS loads microcode into its internal
processors: the command processor (PFP/ME/CE, MEC for compute), SDMA copy engines, RLC and SMU (power), and on
Vega/RDNA the PSP security processor, which checks and loads the rest. Without it there is no command
submission at all: no 2D, 3D, compute or even GPU memory copies. The microcode exists only as binaries in
linux-firmware (`amdgpu/*.bin`) under AMD's license: redistribution allowed unmodified, no source, no reverse
engineering. That is not one of the permissive licenses NTOS accepts, so it can only go on a separate disk.

What needs **no** firmware (and may live on the main floppy): the firmware framebuffer (works today), native
resolution via EDID at boot, and a **VRAM drive** (map the VRAM BAR the video BIOS already initialised; 256 MiB
reachable, all of it with Resizable BAR).

## Packaging

- `tools/mkaddon_amd.py`: downloads the needed files from linux-firmware at a pinned commit, checks SHA-256
  hashes, packs them with `LICENSE.amdgpu` and the NTOS driver module into the add-on image.
- One GPU family is about 0.5-3 MB of firmware: likely a USB stick image, or split over several floppies.
- Needs first: the add-on format + Settings > Add-ons, floppy/USB loading after boot (FDC driver done in persist
  stage 5; USB mass storage next), and `log=disk` (boot log to /disk/LOG.TXT) for real-hardware testing, since
  QEMU and VMware cannot emulate an AMD GPU.

## Scope ladder (each step needs the one before)

1. VRAM drive (no firmware; could ship on the main floppy).
2. Firmware load (PSP on Vega/RDNA, direct on older GCN) + SDMA copy engine: GPU-side memory copies,
   fast screen updates.
3. Command processor ring: 2D fill / blit.
4. Simple compute: fixed, hand-written GPU kernels (no shader compiler).

Recommended v1: steps 1 + 2 on the one GPU family the owner has.

## Open questions for the owner

- Which AMD GPU(s)? (RDNA 3 = RX 7000, RDNA 2 = RX 6000 / Ryzen 6000+ iGPU / Steam Deck, RDNA 1 = RX 5000,
  GCN/Vega = RX 400/500, Vega, Ryzen 2000-5000 iGPU.) Older GCN is the easiest start.
- v1 scope (default: VRAM drive + SDMA).

## References (read, do not copy GPL code)

- Haiku `radeon_hd` driver (MIT) for AtomBIOS display bring-up.
- Linux amdgpu (GPL-2.0 / MIT mixed) and AMD's register headers (MIT) for firmware load order: headers may be
  vendored if MIT, driver code may not.
