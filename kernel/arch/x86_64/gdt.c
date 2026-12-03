/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Per-CPU GDT + TSS (IST stacks for #DF / NMI / #MC), and the shared IDT. */
#include "../../kernel.h"

struct __attribute__((packed)) dtr { uint16_t limit; uint64_t base; };
struct __attribute__((packed)) idt_entry { uint16_t off0, sel; uint8_t ist, type; uint16_t off1; uint32_t off2, zero; };

static struct idt_entry idt[256] __attribute__((aligned(16)));

#define IST_STACK_SIZE (2 * PAGE_SIZE)

void gdt_init_cpu(struct cpu *c)
{
    for (int i = 1; i <= 3; i++) {
        if (!c->ist_stack[i]) {
            paddr_t p = pmm_alloc_contig(IST_STACK_SIZE / PAGE_SIZE, 1, 0);
            if (!p) panic("gdt: no memory for IST stacks");
            c->ist_stack[i] = P2V(p);
        }
        c->tss.ist[i - 1] = (uint64_t)c->ist_stack[i] + IST_STACK_SIZE;
    }
    c->tss.iomap_base = sizeof c->tss;

    c->gdt[0] = 0;
    c->gdt[1] = 0x00AF9A000000FFFFull;     /* 0x08 kernel code (64-bit) */
    c->gdt[2] = 0x00CF92000000FFFFull;     /* 0x10 kernel data */
    c->gdt[3] = 0x00CFFA000000FFFFull;     /* 0x18 user code32 (unused, STAR layout) */
    c->gdt[4] = 0x00CFF2000000FFFFull;     /* 0x20 user data */
    c->gdt[5] = 0x00AFFA000000FFFFull;     /* 0x28 user code (64-bit) */
    uint64_t base = (uint64_t)&c->tss, lim = sizeof c->tss - 1;
    c->gdt[6] = (lim & 0xFFFF) | ((base & 0xFFFFFF) << 16) | (0x89ull << 40) | (((lim >> 16) & 0xF) << 48) |
                (((base >> 24) & 0xFF) << 56);
    c->gdt[7] = base >> 32;

    struct dtr d = { sizeof c->gdt - 1, (uint64_t)c->gdt };
    __asm__ volatile(
        "lgdt %0\n\t"
        "pushq %1\n\t"
        "leaq 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n"
        "1:\n\t"
        "mov %2, %%ax\n\t"
        "mov %%ax, %%ds\n\t"
        "mov %%ax, %%es\n\t"
        "mov %%ax, %%ss\n\t"
        "xor %%eax, %%eax\n\t"
        "mov %%ax, %%fs\n\t"
        "mov %%ax, %%gs\n\t"
        :: "m"(d), "i"((long)SEL_KCODE), "i"((short)SEL_KDATA) : "rax", "memory");
    __asm__ volatile("ltr %0" :: "r"((uint16_t)SEL_TSS));
    wrmsr(MSR_GS_BASE, (uint64_t)c);      /* kernel GS while in the kernel; swapgs swaps in KGS (= user GS, 0) */
    wrmsr(MSR_KGS_BASE, 0);
    arch_user_init_cpu();
}

extern void syscall_entry(void);
uint8_t g_smap;                                    /* uaccess_copy brackets its access with stac/clac */
uint64_t g_cr4_hard;                               /* which of SMEP/SMAP/UMIP are on (reported at boot) */

/* syscall/sysret + SSE for user code (kernel code itself is built -mgeneral-regs-only). */
void arch_user_init_cpu(void)
{
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_SCE);
    wrmsr(MSR_STAR, ((uint64_t)SEL_UCODE32 << 48) | ((uint64_t)SEL_KCODE << 32));
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    wrmsr(MSR_FMASK, 0x200 | 0x100 | 0x400 | 0x4000 | 0x40000);      /* IF TF DF NT AC */
    write_cr0((read_cr0() & ~CR0_EM & ~CR0_TS) | CR0_MP);
    uint64_t cr4 = read_cr4() | CR4_OSFXSR | CR4_OSXMMEXCPT;
    uint32_t a, b, c, d;
    cpuid(0, 0, &a, &b, &c, &d);
    if (a >= 7) {                                   /* hardening, when the CPU has it */
        cpuid(7, 0, &a, &b, &c, &d);
        if (b & (1u << 7)) cr4 |= CR4_SMEP;
        if (b & (1u << 20)) { cr4 |= CR4_SMAP; g_smap = 1; }
        if (c & (1u << 2)) cr4 |= CR4_UMIP;
    }
    write_cr4(cr4);
    g_cr4_hard = cr4 & (CR4_SMEP | CR4_SMAP | CR4_UMIP);
}

static void set_gate(int v, void *handler, int ist)
{
    uint64_t a = (uint64_t)handler;
    idt[v].off0 = (uint16_t)a; idt[v].sel = SEL_KCODE; idt[v].ist = (uint8_t)ist; idt[v].type = 0x8E;
    idt[v].off1 = (uint16_t)(a >> 16); idt[v].off2 = (uint32_t)(a >> 32); idt[v].zero = 0;
}

void idt_init(void)
{
    for (int v = 0; v < 256; v++) {
        int ist = v == 8 ? IST_DF : v == 2 ? IST_NMI : v == 18 ? IST_MC : 0;
        set_gate(v, isr_stub_table[v], ist);
    }
}

void idt_load(void)
{
    struct dtr d = { sizeof idt - 1, (uint64_t)idt };
    __asm__ volatile("lidt %0" :: "m"(d));
}
