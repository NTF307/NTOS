/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "boot.h"
#include <string.h>

/* ======================= debug serial ====================================== */
static inline void outb(uint16_t p, uint8_t v) { __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(p)); }
static inline uint8_t inb(uint16_t p) { uint8_t v; __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }

void dbg_init(void)
{
    outb(0x3F9, 0); outb(0x3FB, 0x80); outb(0x3F8, 1); outb(0x3F9, 0);
    outb(0x3FB, 3); outb(0x3FA, 0xC7); outb(0x3FC, 3);
}
/* everything printed through dbg_* is also kept (without the CRs) for the kernel log: bootinfo.bootlog_* */
static char g_blog[NTOS_BOOTLOG_MAX];
static uint32_t g_blen;

uint32_t dbg_log_copy(void *dst, uint32_t cap)
{
    uint32_t n = g_blen < cap ? g_blen : cap;
    memcpy(dst, g_blog, n);
    return n;
}

static void dbg_putc(char c)
{
    if (c != '\r' && g_blen < sizeof g_blog) g_blog[g_blen++] = c;
    for (unsigned i = 0; i < 100000 && !(inb(0x3FD) & 0x20); i++) {}
    outb(0x3F8, (uint8_t)c);
}
void dbg_puts(const char *s) { for (; *s; s++) { if (*s == '\n') dbg_putc('\r'); dbg_putc(*s); } }
void dbg_hex(uint64_t v)
{
    static const char d[] = "0123456789abcdef";
    dbg_puts("0x");
    for (int i = 60; i >= 0; i -= 4) dbg_putc(d[(v >> i) & 15]);
}

/* ======================= memory map ======================================== */
struct bm_ent { uint64_t base, end; uint32_t type; };
static struct bm_ent  g_ent[BM_MAX_ENT];
static uint32_t       g_nent;
static uint64_t       g_bound[2 * BM_MAX_ENT];

static int prio(uint32_t type)
{
    switch (type) {
    case NTOS_MEM_USABLE:       return 1;
    case NTOS_MEM_LOADER:       return 2;
    case NTOS_MEM_BOOTDATA:     return 3;
    case NTOS_MEM_KERNEL:       return 4;
    case NTOS_MEM_ACPI_RECLAIM: return 5;
    case NTOS_MEM_ACPI_NVS:     return 6;
    case NTOS_MEM_RESERVED:     return 7;
    case NTOS_MEM_FRAMEBUFFER:  return 8;
    case NTOS_MEM_BAD:          return 9;
    default:                    return 7;
    }
}

void bm_reset(void) { g_nent = 0; }

int bm_add(uint64_t base, uint64_t len, uint32_t type)
{
    if (!len) return 0;
    uint64_t end = base + len;
    if (end < base) end = ~0ull;
    if (g_nent && g_ent[g_nent - 1].type == type && g_ent[g_nent - 1].end == base) {
        g_ent[g_nent - 1].end = end;           /* cheap coalescing of adjacent runs */
        return 0;
    }
    if (g_nent >= BM_MAX_ENT) return -1;
    g_ent[g_nent].base = base; g_ent[g_nent].end = end; g_ent[g_nent].type = type;
    g_nent++;
    return 0;
}

uint32_t bm_normalize(struct ntos_mem_region *out, uint32_t max)
{
    uint32_t nb = 0;
    for (uint32_t i = 0; i < g_nent; i++) { g_bound[nb++] = g_ent[i].base; g_bound[nb++] = g_ent[i].end; }
    /* shell sort */
    for (uint32_t gap = nb / 2; gap; gap /= 2)
        for (uint32_t i = gap; i < nb; i++) {
            uint64_t v = g_bound[i]; uint32_t j = i;
            for (; j >= gap && g_bound[j - gap] > v; j -= gap) g_bound[j] = g_bound[j - gap];
            g_bound[j] = v;
        }
    uint32_t n = 0;
    for (uint32_t b = 0; b + 1 < nb; b++) {
        uint64_t lo = g_bound[b], hi = g_bound[b + 1];
        if (lo == hi) continue;
        int best = 0; uint32_t bt = 0;
        for (uint32_t i = 0; i < g_nent; i++)
            if (g_ent[i].base <= lo && g_ent[i].end >= hi && prio(g_ent[i].type) > best) {
                best = prio(g_ent[i].type); bt = g_ent[i].type;
            }
        if (!best) continue;                    /* hole: not described -> not usable */
        if (n && out[n - 1].type == bt && out[n - 1].base + out[n - 1].length == lo) {
            out[n - 1].length += hi - lo;
            continue;
        }
        if (n >= max) return 0;
        out[n].base = lo; out[n].length = hi - lo; out[n].type = bt; out[n].reserved = 0;
        n++;
    }
    return n;
}

int bm_range_usable(const struct ntos_mem_region *m, uint32_t n, uint64_t base, uint64_t len)
{
    for (uint32_t i = 0; i < n; i++)
        if (m[i].base <= base && base + len <= m[i].base + m[i].length)
            return m[i].type == NTOS_MEM_USABLE;
    return 0;
}

/* ======================= ELF64 ============================================= */
struct ehdr {
    uint8_t  ident[16]; uint16_t type, machine; uint32_t version;
    uint64_t entry, phoff, shoff; uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct phdr { uint32_t type, flags; uint64_t offset, vaddr, paddr, filesz, memsz, align; };

#define PT_LOAD 1

int elf_probe(const void *file, uint64_t size, struct kimg *k)
{
    const struct ehdr *e = file;
    if (size < sizeof *e || memcmp(e->ident, "\177ELF", 4) != 0) return -1;
    if (e->ident[4] != 2 || e->ident[5] != 1 || e->machine != 62) return -2;   /* ELF64 LE x86-64 */
    if (e->phentsize != sizeof(struct phdr) || e->phoff + (uint64_t)e->phnum * sizeof(struct phdr) > size) return -3;
    const struct phdr *ph = (const struct phdr *)((const uint8_t *)file + e->phoff);
    uint64_t vmin = ~0ull, vmax = 0, pmin = ~0ull, pmax = 0, off = 0;
    int have = 0;
    for (unsigned i = 0; i < e->phnum; i++) {
        if (ph[i].type != PT_LOAD || !ph[i].memsz) continue;
        if (ph[i].offset + ph[i].filesz > size || ph[i].filesz > ph[i].memsz) return -4;
        uint64_t o = ph[i].vaddr - ph[i].paddr;
        if (have && o != off) return -5;
        off = o; have = 1;
        if (ph[i].vaddr < vmin) vmin = ph[i].vaddr;
        if (ph[i].vaddr + ph[i].memsz > vmax) vmax = ph[i].vaddr + ph[i].memsz;
        if (ph[i].paddr < pmin) pmin = ph[i].paddr;
        if (ph[i].paddr + ph[i].memsz > pmax) pmax = ph[i].paddr + ph[i].memsz;
    }
    if (!have) return -6;
    k->entry = e->entry;
    k->vmin = NTOS_ALIGN_DOWN(vmin, 4096);  k->vmax = NTOS_ALIGN_UP(vmax, 4096);
    k->pmin = NTOS_ALIGN_DOWN(pmin, 4096);  k->pmax = NTOS_ALIGN_UP(pmax, 4096);
    k->span = k->pmax - k->pmin;
    return 0;
}

int elf_load(const void *file, uint64_t size, const struct kimg *k, uint64_t phys_base)
{
    (void)size;
    const struct ehdr *e = file;
    const struct phdr *ph = (const struct phdr *)((const uint8_t *)file + e->phoff);
    for (unsigned i = 0; i < e->phnum; i++) {
        if (ph[i].type != PT_LOAD || !ph[i].memsz) continue;
        uint8_t *dst = (uint8_t *)(uintptr_t)(phys_base + (ph[i].paddr - k->pmin));
        memcpy(dst, (const uint8_t *)file + ph[i].offset, ph[i].filesz);
        memset(dst + ph[i].filesz, 0, ph[i].memsz - ph[i].filesz);
    }
    return 0;
}

/* ======================= page tables ======================================= */
#define PTE_P  1ull
#define PTE_RW 2ull
#define PTE_PS 0x80ull

int pt_init(struct ptctx *c, void *pool, uint32_t pages)
{
    c->pool = pool; c->cap = pages; c->used = 0;
    memset(pool, 0, (size_t)pages * 4096);
    c->pml4 = (uint64_t *)pool; c->used = 1;
    return 0;
}

static uint64_t *pt_next(struct ptctx *c, uint64_t *tab, unsigned idx)
{
    if (!(tab[idx] & PTE_P)) {
        if (c->used >= c->cap) return 0;
        uint8_t *page = c->pool + (uint64_t)c->used++ * 4096;   /* pool pre-zeroed */
        tab[idx] = (uint64_t)(uintptr_t)page | PTE_P | PTE_RW;
    }
    if (tab[idx] & PTE_PS) return 0;
    return (uint64_t *)(uintptr_t)(tab[idx] & 0x000FFFFFFFFFF000ull);
}

static uint64_t *pt_walk_to_pd(struct ptctx *c, uint64_t virt)
{
    uint64_t *pdpt = pt_next(c, c->pml4, (virt >> 39) & 511); if (!pdpt) return 0;
    return pt_next(c, pdpt, (virt >> 30) & 511);
}

int pt_map_2m(struct ptctx *c, uint64_t virt, uint64_t phys)
{
    uint64_t *pd = pt_walk_to_pd(c, virt); if (!pd) return -1;
    pd[(virt >> 21) & 511] = (phys & ~0x1FFFFFull) | PTE_P | PTE_RW | PTE_PS;
    return 0;
}

int pt_map_4k(struct ptctx *c, uint64_t virt, uint64_t phys)
{
    uint64_t *pd = pt_walk_to_pd(c, virt); if (!pd) return -1;
    uint64_t *pt = pt_next(c, pd, (virt >> 21) & 511); if (!pt) return -1;
    pt[(virt >> 12) & 511] = (phys & ~0xFFFull) | PTE_P | PTE_RW;
    return 0;
}

int pt_build(struct ptctx *c, const struct kimg *k, uint64_t phys_base,
             uint64_t lo1, uint64_t hi1, uint64_t lo2, uint64_t hi2)
{
    for (uint64_t a = 0; a < (4ull << 30); a += 1ull << 21)
        if (pt_map_2m(c, a, a)) return -1;
    uint64_t rng[2][2] = { { lo1, hi1 }, { lo2, hi2 } };
    for (int r = 0; r < 2; r++) {
        if (rng[r][1] <= rng[r][0]) continue;
        uint64_t a = NTOS_ALIGN_DOWN(rng[r][0], 1ull << 21), e = NTOS_ALIGN_UP(rng[r][1], 1ull << 21);
        for (; a < e; a += 1ull << 21)
            if (a >= (4ull << 30) && pt_map_2m(c, a, a)) return -1;
    }
    for (uint64_t off = 0; k->vmin + off < k->vmax; off += 4096)
        if (pt_map_4k(c, k->vmin + off, phys_base + off)) return -1;
    return 0;
}

/* ======================= hand-off ========================================== */
static const uint64_t g_gdt[3] = {
    0,
    0x00AF9A000000FFFFull,    /* 0x08: 64-bit code, DPL0 */
    0x00CF92000000FFFFull,    /* 0x10: data */
};
struct __attribute__((packed)) gdtr { uint16_t limit; uint64_t base; };

NTOS_NORETURN void boot_jump(uint64_t cr3, uint64_t entry, struct ntos_bootinfo *bi, uint64_t stack_top)
{
    static struct gdtr gp;
    gp.limit = sizeof g_gdt - 1;
    gp.base = (uint64_t)(uintptr_t)g_gdt;
    __asm__ volatile(
        "cli\n\t"
        "cld\n\t"
        "lgdt (%[gp])\n\t"
        "mov %[cr3], %%cr3\n\t"
        "pushq $0x08\n\t"
        "leaq 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n"
        "1:\n\t"
        "mov $0x10, %%eax\n\t"
        "mov %%eax, %%ds\n\t"
        "mov %%eax, %%es\n\t"
        "mov %%eax, %%ss\n\t"
        "xor %%eax, %%eax\n\t"
        "mov %%eax, %%fs\n\t"
        "mov %%eax, %%gs\n\t"
        "mov %[stk], %%rsp\n\t"
        "xor %%ebp, %%ebp\n\t"
        "jmp *%[entry]\n\t"
        :
        : [gp] "r"(&gp), [cr3] "r"(cr3), [stk] "r"(stack_top), [entry] "r"(entry), "D"(bi)
        : "rax", "memory");
    __builtin_unreachable();
}
