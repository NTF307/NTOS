/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* BIOS stage2, 64-bit half. Entered from stage2.asm in long mode (identity map
 * of 4 GiB, flat segments) with rdi -> struct bios_params. Real-mode work
 * (A20, E820, VBE, FAT12 + INT 13h) has already happened; the kernel ELF and
 * RAMDISK.IMG sit in high memory. */
#include "../common/boot.h"
#include <string.h>

struct bios_params {            /* layout shared with stage2.asm (PARAMS) */
    uint32_t drive;
    uint32_t e820_addr, e820_count;
    uint32_t vbe_ok;            /* 1: mode set, modeinfo valid */
    uint32_t modeinfo_addr;
    uint32_t pitch;             /* from VBE 4F06, 0 if unknown */
    uint32_t kernel_addr, kernel_size;
    uint32_t ramdisk_addr, ramdisk_size;
    uint32_t cmdline_addr, cmdline_size;
};

struct e820 { uint64_t base, len; uint32_t type, attr; };

struct __attribute__((packed)) vbe_mode {
    uint16_t attr; uint8_t wina, winb; uint16_t gran, winsize, sega, segb; uint32_t farptr;
    uint16_t pitch, xres, yres; uint8_t xch, ych, planes, bpp, banks, model, banksize, pages, res1;
    uint8_t rsize, rpos, gsize, gpos, bsize, bpos, xsize, xpos, dcmi;
    uint32_t lfb;
};

/* fixed physical layout (see stage2.asm header) */
#define BOOTINFO_ADDR 0x30000
#define MMAP_ADDR     0x31000
#define MMAP_MAX      ((0x34000 - 0x31000) / sizeof(struct ntos_mem_region))
#define PT_POOL       0x40000
#define PT_PAGES      32
#define STACK_TOP     0x80000
#define CMDLINE_ADDR  0x30800
#define KERNEL_PHYS   0x100000ull

static NTOS_NORETURN void die(const char *msg)
{
    dbg_puts("stage2: "); dbg_puts(msg); dbg_puts("\n");
    for (;;) __asm__ volatile("cli; hlt");
}

static int rsdp_ok(const uint8_t *p)
{
    if (memcmp(p, "RSD PTR ", 8)) return 0;
    uint8_t s = 0;
    for (int i = 0; i < 20; i++) s = (uint8_t)(s + p[i]);
    if (s) return 0;
    if (p[15] >= 2) {
        uint32_t len = *(const uint32_t *)(p + 20);
        if (len < 36 || len > 4096) return 0;
        s = 0;
        for (uint32_t i = 0; i < len; i++) s = (uint8_t)(s + p[i]);
        if (s) return 0;
    }
    return 1;
}

static uint64_t find_rsdp(void)
{
    uint32_t ebda = (uint32_t)(*(const volatile uint16_t *)0x40E) << 4;
    if (ebda >= 0x80000 && ebda < 0xA0000)
        for (uint32_t a = ebda; a < ebda + 1024; a += 16)
            if (rsdp_ok((const uint8_t *)(uintptr_t)a)) return a;
    for (uint32_t a = 0xE0000; a < 0x100000; a += 16)
        if (rsdp_ok((const uint8_t *)(uintptr_t)a)) return a;
    return 0;
}

extern char __bss_start[], __bss_end[];

__attribute__((section(".text.entry")))
void bios_boot_main(struct bios_params *p)
{
    memset(__bss_start, 0, (size_t)(__bss_end - __bss_start));
    dbg_init();
    dbg_puts("NTOS stage2: long mode\n");

    struct kimg k;
    if (!p->kernel_size) die("NTOS.SYS missing");
    if (elf_probe((void *)(uintptr_t)p->kernel_addr, p->kernel_size, &k) < 0) die("bad kernel ELF");
    if (k.span > 0xE00000) die("kernel too large");

    /* raw memory map */
    bm_reset();
    const struct e820 *e = (const struct e820 *)(uintptr_t)p->e820_addr;
    for (uint32_t i = 0; i < p->e820_count; i++) {
        uint32_t t = e[i].type == 1 ? NTOS_MEM_USABLE : e[i].type == 3 ? NTOS_MEM_ACPI_RECLAIM
                   : e[i].type == 4 ? NTOS_MEM_ACPI_NVS : e[i].type == 5 ? NTOS_MEM_BAD : NTOS_MEM_RESERVED;
        if (bm_add(e[i].base, e[i].len, t)) die("too many E820 entries");
    }
    struct ntos_mem_region *mm = (struct ntos_mem_region *)MMAP_ADDR;
    uint32_t n = bm_normalize(mm, MMAP_MAX);
    if (!n) die("no memory map");
    if (!bm_range_usable(mm, n, KERNEL_PHYS, k.span)) die("1 MiB kernel area not usable RAM");
    if (!bm_range_usable(mm, n, 0x1000000, 0x400000)) die("less than 20 MiB of RAM");

    /* load kernel (staged at 16 MiB) to 1 MiB */
    elf_load((void *)(uintptr_t)p->kernel_addr, p->kernel_size, &k, KERNEL_PHYS);

    /* framebuffer */
    struct ntos_bootinfo *bi = (struct ntos_bootinfo *)BOOTINFO_ADDR;
    memset(bi, 0, sizeof *bi);
    uint64_t fb_lo = 0, fb_hi = 0;
    if (p->vbe_ok) {
        const struct vbe_mode *m = (const struct vbe_mode *)(uintptr_t)p->modeinfo_addr;
        bi->fb.phys_addr = m->lfb;
        bi->fb.width = m->xres; bi->fb.height = m->yres;
        bi->fb.pitch = p->pitch ? p->pitch : m->pitch;
        bi->fb.bpp = m->bpp;
        bi->fb.red_pos = m->rpos;   bi->fb.red_size = m->rsize;
        bi->fb.green_pos = m->gpos; bi->fb.green_size = m->gsize;
        bi->fb.blue_pos = m->bpos;  bi->fb.blue_size = m->bsize;
        fb_lo = bi->fb.phys_addr; fb_hi = fb_lo + (uint64_t)bi->fb.pitch * bi->fb.height;
    }

    /* final map: firmware map + our regions */
    bm_add(0x0000, 0x1000, NTOS_MEM_RESERVED);                 /* IVT/BDA page */
    bm_add(0x1000, 0x30000 - 0x1000, NTOS_MEM_LOADER);         /* stage1/2, buffers, raw E820 */
    bm_add(0x30000, 0x4000, NTOS_MEM_BOOTDATA);                /* bootinfo + memory map */
    bm_add(0x34000, 0x80000 - 0x34000, NTOS_MEM_LOADER);       /* page tables, bss, stack */
    bm_add(KERNEL_PHYS, k.span, NTOS_MEM_KERNEL);
    bm_add(p->kernel_addr, NTOS_ALIGN_UP(p->kernel_size, 4096), NTOS_MEM_LOADER);   /* ELF staging */
    if (p->ramdisk_size) bm_add(p->ramdisk_addr, NTOS_ALIGN_UP(p->ramdisk_size, 4096), NTOS_MEM_BOOTDATA);
    if (fb_hi) bm_add(fb_lo, fb_hi - fb_lo, NTOS_MEM_FRAMEBUFFER);
    n = bm_normalize(mm, MMAP_MAX);
    if (!n) die("memory map overflow");

    bi->magic = NTOS_BOOTINFO_MAGIC;
    bi->version = NTOS_BOOTINFO_VERSION;
    bi->boot_source = NTOS_BOOT_BIOS;
    bi->kernel_phys_base = KERNEL_PHYS;
    bi->kernel_phys_size = k.span;
    bi->mmap_addr = MMAP_ADDR;
    bi->mmap_count = n;
    bi->rsdp_addr = find_rsdp();
    bi->ramdisk_addr = p->ramdisk_size ? p->ramdisk_addr : 0;
    bi->ramdisk_size = p->ramdisk_size;
    bi->boot_drive = (uint8_t)p->drive;
    if (p->cmdline_size) {                         /* CMDLINE.TXT -> NUL-terminated ASCII in BOOTDATA */
        char *dst = (char *)CMDLINE_ADDR;
        const char *src = (const char *)(uintptr_t)p->cmdline_addr;
        uint32_t n = p->cmdline_size < 1000 ? p->cmdline_size : 1000, i = 0;
        for (; i < n && src[i] && src[i] != '\r' && src[i] != '\n'; i++) dst[i] = src[i];
        dst[i] = 0;
        bi->cmdline_addr = CMDLINE_ADDR;
    }

    struct ptctx pc;
    pt_init(&pc, (void *)PT_POOL, PT_PAGES);
    if (pt_build(&pc, &k, KERNEL_PHYS, fb_lo, fb_hi, 0, 0)) die("page table pool exhausted");

    dbg_puts("stage2: jumping to kernel entry "); dbg_hex(k.entry); dbg_puts("\n");
    boot_jump((uint64_t)(uintptr_t)pc.pml4, k.entry, bi, STACK_TOP);
}
