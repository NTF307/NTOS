/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Physical frame allocator.
 *
 * Design choice: a flat bitmap (1 bit per 4 KiB frame, 1 = used) rather than a
 * buddy allocator. Why: the kernel's main contiguous-memory consumers are DMA
 * buffers and ring descriptors, which need physically contiguous runs with an
 * arbitrary alignment and an upper address limit (e.g. below 4 GiB for 32-bit
 * DMA devices). A first-fit bitmap scan serves all of that directly, costs only
 * 32 KiB per GiB of RAM, has no per-frame metadata to initialise (boot is
 * fast) and can be built from the bootinfo map before any allocator exists.
 * Single-frame allocation is O(words) with a rotating hint, which is plenty for
 * this system. Coalescing is implicit.
 *
 * Everything below 1 MiB is never handed out: it holds the BIOS data area, the
 * AP trampoline page and legacy device windows. */
#include "kernel.h"

static uint64_t *bm;                 /* virtual after pmm_use_direct_map(), physical before */
static uint64_t bm_phys;
static uint64_t nframes, nwords;
static uint64_t total_pages, free_cnt, hint;
static uint64_t reserved_cnt;           /* free frames promised to reserved RAM drives (pmm_reserve) */
static ntos_spinlock pmm_lock = SPINLOCK_INIT;
static int bm_virtual;

#define LOW_RESERVED_FRAMES (MIB / PAGE_SIZE)

static inline int tst(uint64_t f) { return (bm[f >> 6] >> (f & 63)) & 1; }
static inline void setb(uint64_t f) { bm[f >> 6] |= 1ull << (f & 63); }
static inline void clrb(uint64_t f) { bm[f >> 6] &= ~(1ull << (f & 63)); }

static int is_ram(uint32_t t)
{
    return t == NTOS_MEM_USABLE || t == NTOS_MEM_LOADER || t == NTOS_MEM_BOOTDATA ||
           t == NTOS_MEM_KERNEL || t == NTOS_MEM_ACPI_RECLAIM;
}

uint64_t pmm_ram_top(void) { return nframes * PAGE_SIZE; }
uint64_t pmm_total_pages(void) { return total_pages; }
uint64_t pmm_free_pages(void) { return free_cnt; }
uint64_t pmm_reserved_pages(void) { return reserved_cnt; }

static void free_range_nolock(uint64_t first, uint64_t count)
{
    for (uint64_t f = first; f < first + count && f < nframes; f++) {
        if (f < LOW_RESERVED_FRAMES) continue;
        if (tst(f)) { clrb(f); free_cnt++; }
    }
}

void pmm_init(const struct ntos_mem_region *map, uint32_t n)
{
    uint64_t top = 0;
    for (uint32_t i = 0; i < n; i++)
        if (is_ram(map[i].type) && map[i].base + map[i].length > top) top = map[i].base + map[i].length;
    nframes = top / PAGE_SIZE;
    nwords = (nframes + 63) / 64;
    uint64_t bytes = NTOS_ALIGN_UP(nwords * 8, PAGE_SIZE);

    /* place the bitmap at the start of a big enough USABLE region below 4 GiB
     * (the loader's identity map covers it) */
    bm_phys = 0;
    for (uint32_t i = 0; i < n && !bm_phys; i++) {
        if (map[i].type != NTOS_MEM_USABLE) continue;
        uint64_t b = NTOS_ALIGN_UP(map[i].base < MIB ? MIB : map[i].base, PAGE_SIZE);
        uint64_t e = map[i].base + map[i].length;
        if (e > 4 * GIB) e = 4 * GIB;
        if (e > b && e - b >= bytes) bm_phys = b;
    }
    if (!bm_phys) panic("pmm: no room for the frame bitmap (%llu bytes)", (unsigned long long)bytes);
    bm = (uint64_t *)(uintptr_t)bm_phys;
    memset(bm, 0xFF, nwords * 8);                     /* everything used */

    for (uint32_t i = 0; i < n; i++) {
        if (map[i].type != NTOS_MEM_USABLE) continue;
        uint64_t b = NTOS_ALIGN_UP(map[i].base, PAGE_SIZE) / PAGE_SIZE;
        uint64_t e = (map[i].base + map[i].length) / PAGE_SIZE;
        free_range_nolock(b, e > b ? e - b : 0);
    }
    /* bitmap itself stays used */
    for (uint64_t f = bm_phys / PAGE_SIZE; f < (bm_phys + bytes) / PAGE_SIZE; f++)
        if (!tst(f)) { setb(f); free_cnt--; }

    /* total counts every RAM frame we know about, whatever its current owner */
    total_pages = 0;
    for (uint32_t i = 0; i < n; i++)
        if (is_ram(map[i].type)) total_pages += map[i].length / PAGE_SIZE;
}

void pmm_use_direct_map(void)
{
    bm = (uint64_t *)P2V(bm_phys);
    bm_virtual = 1;
}

/* Frees all LOADER memory (call once the loader page tables/stack are dead). */
void pmm_reclaim_loader(const struct ntos_mem_region *map, uint32_t n)
{
    spin_lock(&pmm_lock);
    for (uint32_t i = 0; i < n; i++) {
        if (map[i].type != NTOS_MEM_LOADER) continue;
        uint64_t b = NTOS_ALIGN_UP(map[i].base, PAGE_SIZE) / PAGE_SIZE;
        uint64_t e = (map[i].base + map[i].length) / PAGE_SIZE;
        if (e > b) free_range_nolock(b, e - b);
    }
    spin_unlock(&pmm_lock);
}

/* first-fit search for `count` free frames, `align` frames aligned, end <= limit */
static uint64_t find_run(uint64_t count, uint64_t align, uint64_t limit_frame, uint64_t start)
{
    if (align < 1) align = 1;
    uint64_t f = (start + align - 1) & ~(align - 1);
    if (f < LOW_RESERVED_FRAMES) f = (LOW_RESERVED_FRAMES + align - 1) & ~(align - 1);
    while (f + count <= limit_frame) {
        /* skip fully used words quickly */
        if (count == 1 && (f & 63) == 0 && bm[f >> 6] == ~0ull) { f += 64; continue; }
        uint64_t k = 0;
        while (k < count && !tst(f + k)) k++;
        if (k == count) return f;
        f = ((f + k + 1) + align - 1) & ~(align - 1);
    }
    return ~0ull;
}

static paddr_t alloc_locked(uint64_t count, uint64_t align, uint64_t limit)
{
    uint64_t lim = nframes;
    if (limit && limit / PAGE_SIZE < lim) lim = limit / PAGE_SIZE;
    uint64_t f = ~0ull;
    if (count == 1 && align <= 1) {
        f = find_run(1, 1, lim, hint);
        if (f == ~0ull) f = find_run(1, 1, lim, 0);
    } else {
        f = find_run(count, align, lim, 0);
    }
    if (f == ~0ull) return 0;
    if (free_cnt < count + reserved_cnt) return 0;   /* would eat into a drive's reservation */
    for (uint64_t i = 0; i < count; i++) setb(f + i);
    free_cnt -= count;
    if (count == 1) hint = f + 1;
    return f * PAGE_SIZE;
}

paddr_t pmm_alloc_contig(size_t pages, size_t align_pages, uint64_t limit)
{
    spin_lock(&pmm_lock);
    paddr_t p = alloc_locked(pages, align_pages, limit);
    spin_unlock(&pmm_lock);
    return p;
}

paddr_t pmm_alloc(void) { return pmm_alloc_contig(1, 1, 0); }
paddr_t pmm_alloc_below(uint64_t limit) { return pmm_alloc_contig(1, 1, limit); }

paddr_t pmm_alloc_zeroed(void)
{
    paddr_t p = pmm_alloc();
    if (p) memset(bm_virtual ? P2V(p) : (void *)(uintptr_t)p, 0, PAGE_SIZE);
    return p;
}

static void free_locked(paddr_t p, size_t pages)
{
    uint64_t f = p / PAGE_SIZE;
    for (size_t i = 0; i < pages; i++) {
        if (f + i >= nframes) panic("pmm_free: frame %llx out of range", (unsigned long long)(f + i));
        if (!tst(f + i)) panic("pmm_free: double free of frame %llx", (unsigned long long)(f + i));
        clrb(f + i);
        free_cnt++;
    }
    if (f < hint) hint = f;
}

void pmm_free(paddr_t p, size_t pages)
{
    spin_lock(&pmm_lock);
    free_locked(p, pages);
    spin_unlock(&pmm_lock);
}

/* ---- reservations (RAM drives created with "reserve now") ------------------------------- */
int pmm_reserve(uint64_t pages, uint64_t keep_free)
{
    spin_lock(&pmm_lock);
    int ok = free_cnt >= reserved_cnt + pages + keep_free;
    if (ok) reserved_cnt += pages;
    spin_unlock(&pmm_lock);
    return ok ? 0 : -NTOS_ENOMEM;
}

void pmm_unreserve(uint64_t pages)
{
    spin_lock(&pmm_lock);
    reserved_cnt = pages > reserved_cnt ? 0 : reserved_cnt - pages;
    spin_unlock(&pmm_lock);
}

paddr_t pmm_alloc_reserved(void)
{
    spin_lock(&pmm_lock);
    paddr_t p = 0;
    if (reserved_cnt) {
        reserved_cnt--;                    /* the frame stops being "promised" and becomes used */
        p = alloc_locked(1, 1, 0);
        if (!p) reserved_cnt++;
    }
    spin_unlock(&pmm_lock);
    if (p) memset(bm_virtual ? P2V(p) : (void *)(uintptr_t)p, 0, PAGE_SIZE);
    return p;
}

void pmm_free_reserved(paddr_t p)
{
    spin_lock(&pmm_lock);
    free_locked(p, 1);
    reserved_cnt++;
    spin_unlock(&pmm_lock);
}