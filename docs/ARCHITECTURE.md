# NTOS architecture (v0)

## Goals
- One 1.44 MB floppy image (`build/ntos.img`, 1,474,560 bytes) boots on legacy
  BIOS **and** UEFI machines, from floppy or USB stick (raw image written as-is).
- After boot, everything runs from RAM; the boot medium is never touched again.
- x86_64, SMP, in-kernel compositor, classy simple GUI.

## Floppy image layout (FAT12)
Standard 1.44 MB geometry: 2880 sectors × 512 B, 80 cyl × 2 heads × 18 spt.

| Region | Sectors | Contents |
|---|---|---|
| 0 | 1 | Boot sector: FAT12 BPB + BIOS stage 1 (`boot/bios/stage1.asm`) |
| 1–63 | 63 | Reserved sectors: BIOS stage 2 (`boot/bios/stage2.asm`, ≤ 31.5 KiB) |
| FAT×2, root dir, data | rest | FAT12 filesystem |

BPB: `BytesPerSector=512, SectorsPerCluster=1, ReservedSectors=64, NumFATs=2,
RootEntries=224, TotalSectors=2880, Media=0xF0, SectorsPerFAT=9, SPT=18, Heads=2`.

Files in the filesystem:

| Path | Purpose |
|---|---|
| `/NTOS.SYS` | Kernel, ELF64, stored NTLZ-compressed (see below) |
| `/RAMDISK.IMG` | NTRD archive of apps, fonts, icons, certs (`include/ntos/ramdisk.h`), stored NTLZ-compressed |
| `/EFI/BOOT/BOOTX64.EFI` | UEFI loader |

Built by `tools/mkfloppy.py` (pure Python, no mtools).

## Boot flow
**BIOS:** stage 1 (512 B) loads the 63 reserved sectors (stage 2) to 0x8000 via
INT 13h and jumps. Stage 2 (16-bit → 32-bit → 64-bit): enable A20, read E820
map, pick a VBE 2.0+ linear framebuffer mode (prefer 1024×768×32, fall back to
800×600×32), parse FAT12 and load NTOS.SYS + RAMDISK.IMG via INT 13h, find the
ACPI RSDP, build page tables, enter long mode, load ELF PT_LOAD segments, fill
`struct ntos_bootinfo`, jump to the kernel entry.

**UEFI:** BOOTX64.EFI uses GOP (framebuffer), Simple File System (read
NTOS.SYS + RAMDISK.IMG from the same volume), the ACPI config table (RSDP),
GetMemoryMap → ExitBootServices, builds the same page tables, fills the same
`struct ntos_bootinfo`, and jumps (calling the kernel through a `sysv_abi`
function pointer).

Both loaders produce an identical machine state; see `include/ntos/bootinfo.h`.

## Kernel
- Linked at `0xFFFFFFFF80000000` (-2 GiB, `-mcmodel=kernel`), loaded at 1 MiB physical.
- Early: own GDT/IDT/TSS, own page tables with a direct map of all physical
  memory at `0xFFFF800000000000`, physical frame allocator from the bootinfo
  memory map, kernel heap.
- ACPI (MADT) → LAPIC/IOAPIC, HPET or LAPIC timer, SMP bring-up of all APs.
- Preemptive scheduler, per-CPU run queues, threads + processes, `syscall`/`sysret`.
- VFS: `/` = writable RAM filesystem, `/sys` = read-only NTRD ramdisk.
- Built-in drivers registered with `NTOS_DRIVER()` (`include/ntos/driver.h`).
- In-kernel compositor + window manager (`include/ntos/gfx.h`).
- TCP/IP stack in-kernel (`net/`), NICs via `include/ntos/netdev.h`.
- Audio mixer in-kernel, devices via `include/ntos/audio.h`.

## Userspace
- Static ELF64 apps at 0x400000, `syscall` ABI in `include/ntos/syscall.h`.
- `lib/`: mini libc + syscall wrappers. `gui/`: toolkit drawing into window surfaces.
- TLS (BearSSL) is a userspace library linked into apps that need HTTPS.

## Directory map
```
boot/bios/   BIOS stage1 + stage2 (NASM)
boot/uefi/   UEFI loader (C, PE/COFF)
kernel/      kernel core; kernel/arch/x86_64 for CPU-specific code
include/ntos frozen shared interfaces (coordinator-owned)
lib/         freestanding mini libc (string, printf, malloc, ...)
drivers/     display, input, storage, net, audio drivers
net/         TCP/IP stack (in-kernel)
tls/         TLS client wrapper over BearSSL + trust store (userspace lib)
http/        HTTP/1.1 client with SSE streaming (userspace lib)
assets/      brand assets (see docs/BRAND.md)
gui/         toolkit, fonts, theme (gui/theme.h = only place for colors)
apps/        user programs (shell, editor, image viewer, claude, ...)
host/        Windows hosted builds + tests of portable code
tools/       mkfloppy.py, mkramdisk.py, qemutest.py, toolchain.py
third_party/ vendored permissive-license code
```

## Size budget (compressed, on floppy)
| Part | Budget |
|---|---|
| Boot sector + stage 2 + FAT overhead | 40 KB |
| BOOTX64.EFI | 30 KB |
| Kernel incl. drivers, net stack, compositor | 350 KB |
| Apps + libs (incl. TLS) | 350 KB |
| Fonts, icons, wallpaper, certs | 250 KB |
| Headroom | ~400 KB |

Compression: NTOS.SYS and RAMDISK.IMG are stored on the floppy as NTLZ files, a
24-byte header plus a raw LZMA1 stream (format in `lib/lzma.h`, packer
`tools/ntlz.py`). Both loaders unpack them with `lib/lzma.c` (our own small
decoder) before anything else happens, so the kernel and the boot protocol
see exactly the uncompressed files; a file without the NTLZ magic is used
as it is. The ramdisk is compressed as one solid stream with an 8 MiB
dictionary, which makes the code every statically linked app repeats
(widgets, fonts, TLS) nearly free on the floppy: 601 KB -> 166 KB at the
time this was added, kernel 263 KB -> 111 KB.
