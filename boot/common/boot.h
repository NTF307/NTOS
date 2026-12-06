/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Code shared by the BIOS stage2 (64-bit part) and the UEFI loader. */
#ifndef NTOS_BOOT_COMMON_H
#define NTOS_BOOT_COMMON_H

#include <ntos/bootinfo.h>

/* ---- memory map ---------------------------------------------------------
 * Add raw regions (firmware map + our own overlays) in any order, then
 * bm_normalize() produces a sorted, non-overlapping, coalesced map.
 * Where regions overlap the higher-priority type wins:
 *   BAD > FRAMEBUFFER > RESERVED > NVS > ACPI_RECLAIM > KERNEL > BOOTDATA > LOADER > USABLE
 * so loader overlays only ever carve up USABLE/LOADER memory.  */
#define BM_MAX_ENT 1024

void     bm_reset(void);
int      bm_add(uint64_t base, uint64_t len, uint32_t type);        /* 0 ok, -1 full */
uint32_t bm_normalize(struct ntos_mem_region *out, uint32_t max);    /* returns count */
/* Is [base, base+len) entirely NTOS_MEM_USABLE in the normalized map `m`? */
int      bm_range_usable(const struct ntos_mem_region *m, uint32_t n, uint64_t base, uint64_t len);

/* ---- ELF64 kernel image ------------------------------------------------- */
struct kimg {
    uint64_t entry;        /* e_entry (virtual) */
    uint64_t vmin, vmax;   /* virtual range covered by PT_LOAD (page aligned) */
    uint64_t pmin, pmax;   /* link-time physical range (page aligned) */
    uint64_t span;         /* pmax - pmin: bytes of physical memory needed */
};
/* Validates the file and fills *k. Returns 0 or a negative error. All PT_LOADs
 * must share one constant (vaddr - paddr) offset. */
int elf_probe(const void *file, uint64_t size, struct kimg *k);
/* Copies the PT_LOAD segments so that link-time pmin lands at phys_base; zeroes bss. */
int elf_load(const void *file, uint64_t size, const struct kimg *k, uint64_t phys_base);

/* ---- page tables --------------------------------------------------------- */
struct ptctx {
    uint8_t *pool;         /* physical == virtual (identity) */
    uint32_t used, cap;    /* in 4 KiB pages */
    uint64_t *pml4;
};
int  pt_init(struct ptctx *c, void *pool, uint32_t pages);
int  pt_map_2m(struct ptctx *c, uint64_t virt, uint64_t phys);
int  pt_map_4k(struct ptctx *c, uint64_t virt, uint64_t phys);
/* identity 0..4 GiB (2 MiB pages) + identity range [lo,hi) (e.g. framebuffer) if beyond 4 GiB
 * + kernel [vmin,vmax) -> phys_base. */
int  pt_build(struct ptctx *c, const struct kimg *k, uint64_t phys_base,
              uint64_t extra_lo, uint64_t extra_hi, uint64_t extra2_lo, uint64_t extra2_hi);

/* ---- hand-off ------------------------------------------------------------ */
NTOS_NORETURN void boot_jump(uint64_t cr3, uint64_t entry, struct ntos_bootinfo *bi, uint64_t stack_top);

/* ---- tiny debug output on COM1 (loaders only; the kernel reinitialises it) */
void dbg_init(void);
void dbg_puts(const char *s);
uint32_t dbg_log_copy(void *dst, uint32_t cap);   /* what dbg_* printed so far (LF line ends), up to cap bytes -> bytes copied */
void dbg_hex(uint64_t v);

#endif
