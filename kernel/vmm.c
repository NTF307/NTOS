/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Virtual memory: kernel page tables, address spaces, kernel stacks, MMIO.
 *
 * Layout (PML4 slots): 256.. direct map of RAM (2 MiB pages, NX), 384 mmio_map
 * region, 448 kernel stacks (guard page below each), 511 kernel image at -2 GiB
 * mapped with 4 KiB pages: text R+X, rodata R+NX, data/bss RW+NX. The kernel
 * half of the PML4 is fully populated at boot so every user address space can
 * share it by copying the 256 upper entries.
 *
 * TLB policy: unmapping kernel VAs is lazy. Freed ranges are quarantined with a
 * flush-generation number; every CPU does a full TLB flush on its next timer
 * tick when the generation moved, and a range is only reused once every CPU
 * has flushed. No shootdown IPIs, hence no IPI/spinlock deadlocks.
 * User address-space unmaps will need real shootdowns (later milestone). */
#include "kernel.h"

extern char __text_start[], __text_end[], __rodata_start[], __rodata_end[], __data_start[], __data_end[],
            __kernel_start[], __kernel_end[];

#define PTE_P   (1ull << 0)
#define PTE_RW  (1ull << 1)
#define PTE_US  (1ull << 2)
#define PTE_PWT (1ull << 3)
#define PTE_PCD (1ull << 4)
#define PTE_PS  (1ull << 7)
#define PTE_PAT (1ull << 7)          /* 4 KiB entries */
#define PTE_NX  (1ull << 63)
#define PTE_ADDR 0x000FFFFFFFFFF000ull

struct aspace kernel_as;
static int early = 1;                /* tables reached by identity until the CR3 switch */
static uint64_t g_flush_gen = 1;

static inline uint64_t *tp(uint64_t phys) { return early ? (uint64_t *)(uintptr_t)phys : (uint64_t *)P2V(phys); }

static uint64_t pt_alloc(void)
{
    paddr_t p = early ? pmm_alloc_below(4 * GIB) : pmm_alloc();
    if (!p) panic("vmm: out of memory for page tables");
    memset(tp(p), 0, PAGE_SIZE);
    return p;
}

static uint64_t pte_flags(uint32_t f)
{
    uint64_t p = PTE_P;
    if (f & VM_W) p |= PTE_RW;
    if (!(f & VM_X)) p |= PTE_NX;
    if (f & VM_USER) p |= PTE_US;
    if (f & VM_UC) p |= PTE_PCD | PTE_PWT;       /* PAT index 3 = UC */
    else if (f & VM_WC) p |= PTE_PAT;            /* PAT index 4 = WC (reprogrammed) */
    return p;
}

/* Returns the entry for `va` at `level` (1 = PT, 2 = PD), creating tables on the
 * way when `create`. Splits 2 MiB mappings when going below level 2. */
static uint64_t *walk(struct aspace *as, uint64_t va, int level, int create)
{
    uint64_t *tab = tp(as->cr3);
    for (int l = 4; l > level; l--) {
        unsigned idx = (va >> (12 + 9 * (l - 1))) & 511;
        uint64_t e = tab[idx];
        if (!(e & PTE_P)) {
            if (!create) return 0;
            uint64_t np = pt_alloc();
            e = np | PTE_P | PTE_RW | (va < DIRECT_MAP_BASE ? PTE_US : 0);
            tab[idx] = e;
        } else if (l == 2 && (e & PTE_PS)) {
            if (!create) return 0;
            /* split a 2 MiB page into 512 x 4 KiB with identical attributes */
            uint64_t np = pt_alloc();
            uint64_t *pt = tp(np);
            uint64_t base = e & 0x000FFFFFFFE00000ull;
            uint64_t attr = e & (PTE_RW | PTE_US | PTE_PWT | PTE_PCD | PTE_NX | 0x60);
            for (unsigned i = 0; i < 512; i++) pt[i] = (base + i * PAGE_SIZE) | PTE_P | attr;
            e = np | PTE_P | PTE_RW | (e & PTE_US);
            tab[idx] = e;
        }
        tab = tp(e & PTE_ADDR);
    }
    return &tab[(va >> (12 + 9 * (level - 1))) & 511];
}

int vmm_map(struct aspace *as, uint64_t va, paddr_t pa, uint32_t flags)
{
    uint64_t *e = walk(as, va, 1, 1);
    if (!e) return -NTOS_ENOMEM;
    if (as != &kernel_as && !(*e & PTE_P)) __atomic_fetch_add(&as->pages, 1, __ATOMIC_RELAXED);
    *e = (pa & PTE_ADDR) | pte_flags(flags);
    if (!early && as->cr3 == read_cr3()) invlpg(va);
    return 0;
}

int vmm_map_range(struct aspace *as, uint64_t va, paddr_t pa, size_t size, uint32_t flags)
{
    for (size_t off = 0; off < size; off += PAGE_SIZE) {
        int r = vmm_map(as, va + off, pa + off, flags);
        if (r) return r;
    }
    return 0;
}

int vmm_unmap(struct aspace *as, uint64_t va)
{
    uint64_t *e = walk(as, va, 1, 0);
    if (!e || !(*e & PTE_P)) return -NTOS_ENOENT;
    *e = 0;
    if (as != &kernel_as) __atomic_fetch_sub(&as->pages, 1, __ATOMIC_RELAXED);
    invlpg(va);
    return 0;
}

paddr_t vmm_translate(struct aspace *as, uint64_t va)
{
    uint64_t *tab = tp(as->cr3);
    for (int l = 4; l >= 1; l--) {
        uint64_t e = tab[(va >> (12 + 9 * (l - 1))) & 511];
        if (!(e & PTE_P)) return 0;
        if (l == 2 && (e & PTE_PS)) return (e & 0x000FFFFFFFE00000ull) | (va & 0x1FFFFF);
        if (l == 1) return (e & PTE_ADDR) | (va & 0xFFF);
        tab = tp(e & PTE_ADDR);
    }
    return 0;
}

static void map_2m(uint64_t va, uint64_t pa, uint64_t flags)
{
    uint64_t *e = walk(&kernel_as, va, 2, 1);
    *e = (pa & 0x000FFFFFFFE00000ull) | PTE_P | PTE_PS | flags;
}

/* Changes the attributes of an existing 4 KiB (splitting if needed) mapping. */
static void set_flags(uint64_t va, uint64_t flags)
{
    uint64_t *e = walk(&kernel_as, va, 1, 1);
    *e = (*e & PTE_ADDR) | PTE_P | flags;
}

void vmm_flush_all_later(void) { __atomic_add_fetch(&g_flush_gen, 1, __ATOMIC_SEQ_CST); }
uint64_t vmm_flush_gen(void) { return __atomic_load_n(&g_flush_gen, __ATOMIC_SEQ_CST); }

uint64_t vmm_min_flush_gen(void)
{
    uint64_t m = ~0ull;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = g_cpus[i];
        if (c && c->online && c->flush_gen < m) m = c->flush_gen;
    }
    return m;
}

void vmm_tlb_tick(void)
{
    struct cpu *c = cpu_self();
    uint64_t g = vmm_flush_gen();
    if (c->flush_gen != g) {
        flush_tlb_local();
        c->flush_gen = g;
    }
}

/* ---- early bring-up --------------------------------------------------------- */
static void (*g_after)(void);

static void after_switch(void)
{
    early = 0;
    pmm_use_direct_map();
    g_after();
    panic("kernel main returned");
}

extern void vmm_switch_asm(uint64_t cr3, void *stack_top, void (*fn)(void));

NTOS_NORETURN void vmm_init_and_switch(void (*next)(void))
{
    g_after = next;
    kernel_as.cr3 = pt_alloc();

    /* direct map of every RAM-like region + the first MiB (BIOS areas) */
    map_2m(DIRECT_MAP_BASE, 0, PTE_RW | PTE_NX);
    for (uint64_t a = 0; a < 2 * MIB; a += 2 * MIB) map_2m(DIRECT_MAP_BASE + a, a, PTE_RW | PTE_NX);
    for (uint32_t i = 0; i < g_mmap_count; i++) {
        uint32_t t = g_mmap[i].type;
        if (t != NTOS_MEM_USABLE && t != NTOS_MEM_LOADER && t != NTOS_MEM_BOOTDATA && t != NTOS_MEM_KERNEL &&
            t != NTOS_MEM_ACPI_RECLAIM && t != NTOS_MEM_ACPI_NVS)
            continue;
        uint64_t b = NTOS_ALIGN_DOWN(g_mmap[i].base, 2 * MIB), e = NTOS_ALIGN_UP(g_mmap[i].base + g_mmap[i].length, 2 * MIB);
        for (uint64_t a = b; a < e; a += 2 * MIB) map_2m(DIRECT_MAP_BASE + a, a, PTE_RW | PTE_NX);
    }

    /* kernel image, W^X */
    uint64_t kphys = g_bi.kernel_phys_base;
    for (uint64_t v = (uint64_t)__kernel_start; v < (uint64_t)__kernel_end; v += PAGE_SIZE) {
        uint32_t f = 0;
        if (v >= (uint64_t)__text_start && v < (uint64_t)__text_end) f = VM_X;
        else if (v >= (uint64_t)__data_start) f = VM_W;
        vmm_map(&kernel_as, v, kphys + (v - (uint64_t)__kernel_start), f);
    }
    /* the direct-map alias of the image must not be a writable/executable back door */
    for (uint64_t v = (uint64_t)__kernel_start; v < (uint64_t)__data_start; v += PAGE_SIZE)
        set_flags(DIRECT_MAP_BASE + kphys + (v - (uint64_t)__kernel_start), PTE_NX);

    /* populate every kernel-half PML4 slot we will ever use, so that user PML4s can share them */
    uint64_t *pml4 = tp(kernel_as.cr3);
    for (unsigned i = 256; i < 512; i++) {
        if (i == 384 || i == 448) {
            if (!(pml4[i] & PTE_P)) pml4[i] = pt_alloc() | PTE_P | PTE_RW;
        }
    }

    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_NXE);
    wrmsr(MSR_PAT, 0x0007040100070406ull);       /* WB WT UC- UC WC WT UC- UC */
    write_cr0(read_cr0() | CR0_WP);

    void *top = kstack_alloc();
    vmm_switch_asm(kernel_as.cr3, top, after_switch);
    __builtin_unreachable();
}

void vmm_ap_init(void)
{
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_NXE);
    wrmsr(MSR_PAT, 0x0007040100070406ull);
    write_cr0(read_cr0() | CR0_WP);
}

uint64_t vmm_ap_boot_cr3(void)
{
    static uint64_t cr3;
    if (cr3) return cr3;
    uint64_t pml4p = pmm_alloc_below(4 * GIB), pdpt = pmm_alloc_below(4 * GIB), pd = pmm_alloc_below(4 * GIB);
    if (!pml4p || !pdpt || !pd) panic("smp: no low memory for AP boot tables");
    uint64_t *pml4 = P2V(pml4p), *pdp = P2V(pdpt), *pdd = P2V(pd);
    memset(pml4, 0, PAGE_SIZE); memset(pdp, 0, PAGE_SIZE); memset(pdd, 0, PAGE_SIZE);
    uint64_t *k = P2V(kernel_as.cr3);
    for (unsigned i = 256; i < 512; i++) pml4[i] = k[i];
    pml4[0] = pdpt | PTE_P | PTE_RW;
    pdp[0] = pd | PTE_P | PTE_RW;
    for (unsigned i = 0; i < 512; i++) pdd[i] = ((uint64_t)i << 21) | PTE_P | PTE_RW | PTE_PS;
    cr3 = pml4p;
    return cr3;
}

/* ---- user address spaces ----------------------------------------------------------- */
struct aspace *vmm_create_user_as(void)
{
    struct aspace *as = kzalloc(sizeof *as);
    if (!as) return 0;
    paddr_t p = pmm_alloc_zeroed();
    if (!p) { kfree(as); return 0; }
    as->cr3 = p;
    uint64_t *k = P2V(kernel_as.cr3), *u = P2V(p);
    for (unsigned i = 256; i < 512; i++) u[i] = k[i];
    return as;
}

static void free_tables(uint64_t tabp, int level)
{
    uint64_t *t = P2V(tabp);
    for (unsigned i = 0; i < 512; i++) {
        if (!(t[i] & PTE_P)) continue;
        if (level > 1 && !(t[i] & PTE_PS)) free_tables(t[i] & PTE_ADDR, level - 1);
        else if (level == 1) pmm_free(t[i] & PTE_ADDR, 1);       /* user pages are owned by their address space */
    }
    pmm_free(tabp, 1);
}

/* frees the user half of a dead address space: every mapped user frame and all its page tables.
 * No CPU may have it loaded (the scheduler never leaves a stale user CR3 behind). */
void vmm_destroy_user_as(struct aspace *as)
{
    uint64_t *u = P2V(as->cr3);
    for (unsigned i = 0; i < 256; i++)
        if (u[i] & PTE_P) free_tables(u[i] & PTE_ADDR, 3);
    pmm_free(as->cr3, 1);
    kfree(as);
}

/* ---- TLB shootdown for user address spaces (kernel mappings use the lazy epoch scheme above) ---- */
static struct mutex sd_mx = MUTEX_INIT;
static volatile uint64_t sd_cr3, sd_va;
static volatile size_t sd_pages;

static void sd_flush(uint64_t cr3, uint64_t va, size_t pages)
{
    if (read_cr3() != cr3) return;                 /* not loaded here: its entries die at the next CR3 load */
    if (pages > 32) flush_tlb_local();
    else for (size_t i = 0; i < pages; i++) invlpg(va + i * PAGE_SIZE);
}

void vmm_shootdown_ipi(void)
{
    struct cpu *c = cpu_self();
    if (c->sd_pending) {
        sd_flush(sd_cr3, sd_va, sd_pages);
        __atomic_store_n(&c->sd_pending, 0, __ATOMIC_RELEASE);
    }
}

/* Call after clearing PTEs of `as` and before freeing the frames: every CPU that is running `as`
 * flushes the range. One initiator at a time (sleeping mutex); targets answer from IRQ context. */
void vmm_shootdown(struct aspace *as, uint64_t va, size_t pages)
{
    mutex_lock(&sd_mx);
    uint64_t fl = irq_save();
    struct cpu *me = cpu_self();
    sd_cr3 = as->cr3; sd_va = va; sd_pages = pages;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t targets[MAX_CPUS], n = 0;
    for (uint32_t i = 0; i < g_ncpus; i++) {
        struct cpu *c = g_cpus[i];
        if (!c || c == me || !c->online) continue;
        if (__atomic_load_n(&c->cur_cr3, __ATOMIC_SEQ_CST) != as->cr3) continue;
        __atomic_store_n(&c->sd_pending, 1, __ATOMIC_SEQ_CST);
        apic_send_ipi(c->apic_id, VEC_IPI_TLB);
        targets[n++] = i;
    }
    sd_flush(as->cr3, va, pages);
    uint64_t deadline = time_ms() + 1000;
    for (uint32_t i = 0; i < n; i++)
        while (__atomic_load_n(&g_cpus[targets[i]]->sd_pending, __ATOMIC_ACQUIRE)) {
            if (time_ms() > deadline) panic("TLB shootdown timed out (cpu %u)", targets[i]);
            cpu_relax();
        }
    irq_restore(fl);
    mutex_unlock(&sd_mx);
}

void vmm_switch(struct aspace *as) { write_cr3(as ? as->cr3 : kernel_as.cr3); }

/* ---- kernel stacks ---------------------------------------------------------------------- */
static uint8_t slot_state[KSTACK_SLOTS];       /* 0 free, 1 used, 2 quarantined */
static uint64_t slot_gen[KSTACK_SLOTS];
static ntos_spinlock kstack_lock = SPINLOCK_INIT;

void *kstack_alloc(void)
{
    spin_lock(&kstack_lock);
    uint64_t min = early ? ~0ull : vmm_min_flush_gen();
    int slot = -1;
    for (int i = 0; i < KSTACK_SLOTS; i++) {
        if (slot_state[i] == 0 || (slot_state[i] == 2 && slot_gen[i] <= min)) { slot = i; break; }
    }
    if (slot < 0) { spin_unlock(&kstack_lock); return 0; }
    slot_state[slot] = 1;
    spin_unlock(&kstack_lock);
    uint64_t base = KSTACK_VA_BASE + (uint64_t)slot * KSTACK_SLOT;
    for (uint64_t off = PAGE_SIZE; off < KSTACK_SLOT; off += PAGE_SIZE) {
        paddr_t p = pmm_alloc();
        if (!p) panic("kstack_alloc: out of memory");
        vmm_map(&kernel_as, base + off, p, VM_W);
    }
    return (void *)(base + KSTACK_SLOT);
}

void kstack_free(void *top)
{
    uint64_t base = (uint64_t)top - KSTACK_SLOT;
    int slot = (int)((base - KSTACK_VA_BASE) / KSTACK_SLOT);
    for (uint64_t off = PAGE_SIZE; off < KSTACK_SLOT; off += PAGE_SIZE) {
        paddr_t p = vmm_translate(&kernel_as, base + off);
        vmm_unmap(&kernel_as, base + off);
        if (p) pmm_free(p & ~0xFFFull, 1);
    }
    spin_lock(&kstack_lock);
    slot_state[slot] = 2;
    slot_gen[slot] = vmm_flush_gen() + 1;
    spin_unlock(&kstack_lock);
    vmm_flush_all_later();
}

/* ---- MMIO region ---------------------------------------------------------------------------- */
struct vrange { uint64_t va, size, gen; };
static struct vrange mmio_free[64];
static uint64_t mmio_bump = MMIO_VA_BASE;
static ntos_spinlock mmio_lock = SPINLOCK_INIT;

static void *mmio_map_flags(paddr_t phys, size_t size, uint32_t flags)
{
    uint64_t off = phys & 0xFFF;
    uint64_t span = NTOS_ALIGN_UP(off + size, PAGE_SIZE);
    uint64_t va = 0;
    spin_lock(&mmio_lock);
    uint64_t min = vmm_min_flush_gen();
    for (unsigned i = 0; i < 64 && !va; i++) {
        if (mmio_free[i].size >= span && mmio_free[i].gen <= min) {
            va = mmio_free[i].va;
            mmio_free[i].va += span;
            mmio_free[i].size -= span;
        }
    }
    if (!va) {
        if (mmio_bump + span > MMIO_VA_BASE + MMIO_VA_SIZE) { spin_unlock(&mmio_lock); return 0; }
        va = mmio_bump;
        mmio_bump += span;
    }
    spin_unlock(&mmio_lock);
    if (vmm_map_range(&kernel_as, va, phys & ~0xFFFull, span, flags | VM_W)) return 0;
    return (void *)(va + off);
}

void *mmio_map(paddr_t phys, size_t size) { return mmio_map_flags(phys, size, VM_UC); }
void *mmio_map_wc(paddr_t phys, size_t size) { return mmio_map_flags(phys, size, VM_WC); }

void mmio_unmap(void *virt, size_t size)
{
    uint64_t va = (uint64_t)virt & ~0xFFFull;
    uint64_t span = NTOS_ALIGN_UP(((uint64_t)virt & 0xFFF) + size, PAGE_SIZE);
    for (uint64_t o = 0; o < span; o += PAGE_SIZE) vmm_unmap(&kernel_as, va + o);
    spin_lock(&mmio_lock);
    for (unsigned i = 0; i < 64; i++) {
        if (mmio_free[i].size == 0) {
            mmio_free[i].va = va; mmio_free[i].size = span; mmio_free[i].gen = vmm_flush_gen() + 1;
            break;
        }
    }
    spin_unlock(&mmio_lock);
    vmm_flush_all_later();
}
