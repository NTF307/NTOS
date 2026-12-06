/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS boot protocol: the contract between BOTH loaders (BIOS stage2, UEFI
 * BOOTX64.EFI) and the kernel. FROZEN interface: changes go through the
 * coordinator and bump NTOS_BOOTINFO_VERSION.
 *
 * Machine state at kernel entry (both loaders guarantee):
 *   - x86_64 long mode, CPL0, interrupts disabled (IF=0), NMIs may occur
 *   - paging on; page tables provided by the loader map:
 *       * identity map of physical 0 .. 4 GiB (2 MiB pages)
 *       * identity map of the framebuffer, wherever it lives
 *       * kernel image at NTOS_KERNEL_VMA -> its physical load address
 *     The kernel builds and loads its own page tables early; loader tables
 *     live in memory marked NTOS_MEM_LOADER and may be reclaimed afterwards.
 *   - a valid loader GDT with a 64-bit code segment (kernel reloads its own)
 *   - rsp: 16-byte aligned, at least 64 KiB of stack, in NTOS_MEM_LOADER memory
 *   - entry is the ELF e_entry, called with the System V AMD64 ABI:
 *         void kernel_entry(struct ntos_bootinfo *bi);   (rdi = bi)
 *     bi and everything it points to is identity-mapped and lives in
 *     NTOS_MEM_LOADER or NTOS_MEM_BOOTDATA memory.
 *   - UEFI: ExitBootServices() has already been called.
 */
#ifndef NTOS_BOOTINFO_H
#define NTOS_BOOTINFO_H

#include <ntos/types.h>

#define NTOS_BOOTINFO_MAGIC   0x534F544E544F4F42ull   /* "BOOTNTOS" */
#define NTOS_BOOTINFO_VERSION 3

#define NTOS_KERNEL_VMA       0xFFFFFFFF80000000ull   /* kernel linked here (-2 GiB) */
#define NTOS_KERNEL_PHYS      0x0000000000100000ull   /* preferred physical load (1 MiB) */

enum ntos_boot_source {
    NTOS_BOOT_BIOS = 1,
    NTOS_BOOT_UEFI = 2,
};

enum ntos_mem_type {
    NTOS_MEM_USABLE      = 1,  /* free RAM */
    NTOS_MEM_RESERVED    = 2,  /* never touch */
    NTOS_MEM_ACPI_RECLAIM= 3,  /* usable after ACPI tables are parsed */
    NTOS_MEM_ACPI_NVS    = 4,
    NTOS_MEM_BAD         = 5,
    NTOS_MEM_LOADER      = 6,  /* loader code/stack/page tables: reclaimable after boot */
    NTOS_MEM_KERNEL      = 7,  /* kernel image (all ELF PT_LOAD segments) */
    NTOS_MEM_BOOTDATA    = 8,  /* bootinfo, memory map, ramdisk: kernel frees when done */
    NTOS_MEM_FRAMEBUFFER = 9,
};

struct ntos_mem_region {
    uint64_t base;
    uint64_t length;
    uint32_t type;      /* enum ntos_mem_type */
    uint32_t reserved;
} NTOS_PACKED;

/* Linear framebuffer. Pixels are 32 bpp unless bpp says otherwise. */
struct ntos_framebuffer {
    uint64_t phys_addr;    /* 0 = no framebuffer (text/serial only) */
    uint32_t width;
    uint32_t height;
    uint32_t pitch;        /* bytes per scanline */
    uint8_t  bpp;          /* bits per pixel: 32 expected, 24/16 possible */
    uint8_t  red_pos,   red_size;
    uint8_t  green_pos, green_size;
    uint8_t  blue_pos,  blue_size;
    uint8_t  reserved;
} NTOS_PACKED;

struct ntos_bootinfo {
    uint64_t magic;              /* NTOS_BOOTINFO_MAGIC */
    uint32_t version;            /* NTOS_BOOTINFO_VERSION */
    uint32_t boot_source;        /* enum ntos_boot_source */

    uint64_t kernel_phys_base;   /* where the kernel image was actually loaded */
    uint64_t kernel_phys_size;

    uint64_t mmap_addr;          /* -> struct ntos_mem_region[mmap_count] */
    uint32_t mmap_count;         /* sorted by base, non-overlapping */
    uint32_t reserved0;

    struct ntos_framebuffer fb;

    uint64_t rsdp_addr;          /* ACPI RSDP physical address, 0 if not found */

    uint64_t ramdisk_addr;       /* RAMDISK.IMG contents (NTRD archive), 0 if none */
    uint64_t ramdisk_size;

    uint64_t cmdline_addr;       /* NUL-terminated ASCII, 0 if none */

    uint8_t  boot_drive;         /* BIOS drive number (DL), 0 under UEFI */
    uint8_t  boot_media;         /* v2: NTOS_BOOTMEDIA_*: what the loader read the boot volume from */
    uint8_t  boot_part;          /* v2: MBR slot 0..3 / GPT index when known; 0xFF = whole disk (superfloppy), 0xFE = unknown */
    uint8_t  reserved1[5];

    /* v2: identity of the FAT volume the loader read NTOS.SYS from (kernel matches it to find /disk).
     * vol_serial/vol_label come from the FAT boot sector (BPB); all zero/blank if unknown. */
    uint64_t boot_lba_start;     /* first sector of that volume on its disk (BPB hidden sectors under BIOS), 0 if unknown */
    uint32_t vol_serial;         /* BPB volume ID */
    char     vol_label[11];      /* BPB volume label, space padded, no NUL */
    uint8_t  reserved2;

    /* v3: what the loader itself printed to the serial port (stage2 / UEFI loader lines), so the kernel log starts there.
     * bootlog_addr -> ASCII text, '
' line ends, not NUL-terminated, in NTOS_MEM_BOOTDATA memory; 0 = none.
     * The kernel ignores it unless it lies inside a BOOTDATA region of the memory map, and uses at most 2048 bytes. */
    uint64_t bootlog_addr;
    uint32_t bootlog_len;
    uint32_t reserved3;
} NTOS_PACKED;

#define NTOS_BOOTLOG_MAX 2048

#define NTOS_BOOTMEDIA_UNKNOWN  0
#define NTOS_BOOTMEDIA_FLOPPY   1    /* BIOS drive < 0x80 */
#define NTOS_BOOTMEDIA_BIOSDISK 2    /* BIOS drive >= 0x80 (hard disk, USB stick) */
#define NTOS_BOOTMEDIA_UEFI     3    /* UEFI block device */

#endif
