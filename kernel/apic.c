/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Local APIC (xAPIC MMIO or x2APIC MSRs), I/O APIC, legacy PIC shutdown,
 * LAPIC-timer/TSC calibration (HPET if present, else PIT), IRQ vector table. */
#include "kernel.h"

#define LAPIC_ID    0x20
#define LAPIC_TPR   0x80
#define LAPIC_EOI   0xB0
#define LAPIC_SVR   0xF0
#define LAPIC_ICR_LO 0x300
#define LAPIC_ICR_HI 0x310
#define LAPIC_LVT_TIMER 0x320
#define LAPIC_LVT_LINT0 0x350
#define LAPIC_LVT_LINT1 0x360
#define LAPIC_LVT_ERROR 0x370
#define LAPIC_TIMER_INIT 0x380
#define LAPIC_TIMER_CUR  0x390
#define LAPIC_TIMER_DIV  0x3E0

#define LVT_MASKED   (1u << 16)
#define LVT_PERIODIC (1u << 17)

static volatile uint8_t *lapic;
static int x2apic;

static uint32_t lread(uint32_t reg)
{
    if (x2apic) return (uint32_t)rdmsr(0x800 + (reg >> 4));
    return *(volatile uint32_t *)(lapic + reg);
}
static void lwrite(uint32_t reg, uint32_t v)
{
    if (x2apic) wrmsr(0x800 + (reg >> 4), v);
    else *(volatile uint32_t *)(lapic + reg) = v;
}

uint32_t apic_id_early(void)
{
    uint32_t a, b, c, d;
    cpuid(0, 0, &a, &b, &c, &d);
    if (a >= 0xB) {
        cpuid(0xB, 0, &a, &b, &c, &d);
        if (b) return d;
    }
    cpuid(1, 0, &a, &b, &c, &d);
    return b >> 24;
}

uint32_t apic_id(void)
{
    return x2apic ? lread(LAPIC_ID) : lread(LAPIC_ID) >> 24;
}

void apic_eoi(void) { lwrite(LAPIC_EOI, 0); }

static void pic_disable(void)
{
    outb(0x20, 0x11); outb(0xA0, 0x11);       /* remap away from exception vectors, then mask all */
    outb(0x21, 0x20); outb(0xA1, 0x28);
    outb(0x21, 4);    outb(0xA1, 2);
    outb(0x21, 1);    outb(0xA1, 1);
    outb(0x21, 0xFF); outb(0xA1, 0xFF);
}

void apic_init_local(void)
{
    uint64_t base = rdmsr(MSR_APIC_BASE);
    if (!(base & (1ull << 11))) wrmsr(MSR_APIC_BASE, base | (1ull << 11));
    lwrite(LAPIC_TPR, 0);
    lwrite(LAPIC_SVR, 0x100 | VEC_SPURIOUS);
    lwrite(LAPIC_LVT_TIMER, LVT_MASKED);
    lwrite(LAPIC_LVT_LINT0, LVT_MASKED);
    lwrite(LAPIC_LVT_LINT1, cpu_self()->id == 0 ? 0x400 : LVT_MASKED);   /* NMI on the BSP */
    lwrite(LAPIC_LVT_ERROR, LVT_MASKED);
}

void apic_init_bsp(void)
{
    uint64_t base = rdmsr(MSR_APIC_BASE);
    x2apic = (base & (1ull << 10)) != 0;
    if (!x2apic) {
        lapic = mmio_map((base & ~0xFFFull) ? (base & ~0xFFFull) : g_acpi.lapic_addr, 0x1000);
        if (!lapic) panic("apic: cannot map local APIC");
    }
    pic_disable();
    apic_init_local();
    g_cpus[0]->apic_id = apic_id();
}

static void icr_send(uint32_t dest, uint32_t lo)
{
    if (x2apic) {
        wrmsr(0x830, ((uint64_t)dest << 32) | lo);
        return;
    }
    while (lread(LAPIC_ICR_LO) & (1u << 12)) cpu_relax();
    lwrite(LAPIC_ICR_HI, dest << 24);
    lwrite(LAPIC_ICR_LO, lo);
}

void apic_send_ipi(uint32_t dest, uint32_t vector) { icr_send(dest, vector | (1u << 14)); }
void apic_send_ipi_all_but_self(uint32_t vector) { icr_send(0, vector | (1u << 14) | (3u << 18)); }
void apic_send_init(uint32_t dest) { icr_send(dest, 0x4500); }
void apic_send_sipi(uint32_t dest, uint8_t page) { icr_send(dest, 0x4600 | page); }

/* ---- calibration ----------------------------------------------------------------- */
static volatile uint8_t *hpet;

static void ref_wait_20ms(void)
{
    if (g_acpi.hpet_addr && !hpet) {
        hpet = mmio_map(g_acpi.hpet_addr, 0x400);
        if (hpet) *(volatile uint64_t *)(hpet + 0x10) |= 1;          /* enable main counter */
    }
    if (hpet) {
        uint64_t period_fs = *(volatile uint64_t *)hpet >> 32;
        if (period_fs) {
            uint64_t need = 20000000000000ull / period_fs;
            uint64_t start = *(volatile uint64_t *)(hpet + 0xF0);
            while (*(volatile uint64_t *)(hpet + 0xF0) - start < need) cpu_relax();
            return;
        }
    }
    outb(0x61, (uint8_t)((inb(0x61) & 0xFC) | 0x01));               /* gate on, speaker off */
    outb(0x43, 0xB0);                                               /* ch2, lo/hi, mode 0 */
    outb(0x42, 23863 & 0xFF);
    outb(0x42, 23863 >> 8);
    outb(0x61, (uint8_t)(inb(0x61) & 0xFE));
    outb(0x61, (uint8_t)(inb(0x61) | 0x01));                        /* restart count */
    while (!(inb(0x61) & 0x20)) cpu_relax();
}

void apic_calibrate(void)
{
    lwrite(LAPIC_TIMER_DIV, 0x3);                                   /* divide by 16 */
    lwrite(LAPIC_LVT_TIMER, LVT_MASKED | VEC_TIMER);
    lwrite(LAPIC_TIMER_INIT, 0xFFFFFFFFu);
    uint64_t t0 = rdtsc();
    ref_wait_20ms();
    uint64_t t1 = rdtsc();
    uint32_t cur = lread(LAPIC_TIMER_CUR);
    lwrite(LAPIC_TIMER_INIT, 0);
    g_lapic_ticks_per_ms = (0xFFFFFFFFu - cur) / 20;
    g_tsc_khz = (t1 - t0) / 20;
    if (!g_lapic_ticks_per_ms || !g_tsc_khz) panic("apic: calibration failed (lapic=%u tsc=%llu)", g_lapic_ticks_per_ms,
                                                    (unsigned long long)g_tsc_khz);
    time_init();
}

void apic_timer_start(void)
{
    lwrite(LAPIC_TIMER_DIV, 0x3);
    lwrite(LAPIC_LVT_TIMER, VEC_TIMER | LVT_PERIODIC);
    lwrite(LAPIC_TIMER_INIT, g_lapic_ticks_per_ms);                 /* 1000 Hz tick */
}

/* ---- I/O APIC ------------------------------------------------------------------------- */
static struct { volatile uint32_t *regs; uint32_t gsi_base, count; } ioapic[ACPI_MAX_IOAPIC];
static uint32_t nio;

static uint32_t io_read(unsigned i, uint32_t reg) { ioapic[i].regs[0] = reg; return ioapic[i].regs[4]; }
static void io_write(unsigned i, uint32_t reg, uint32_t v) { ioapic[i].regs[0] = reg; ioapic[i].regs[4] = v; }

void ioapic_init(void)
{
    nio = 0;
    for (uint32_t i = 0; i < g_acpi.nioapics; i++) {
        volatile uint32_t *r = mmio_map(g_acpi.ioapics[i].addr, 0x20);
        if (!r) continue;
        ioapic[nio].regs = r;
        ioapic[nio].gsi_base = g_acpi.ioapics[i].gsi_base;
        ioapic[nio].count = ((io_read(nio, 1) >> 16) & 0xFF) + 1;
        for (uint32_t p = 0; p < ioapic[nio].count; p++) io_write(nio, 0x10 + 2 * p, LVT_MASKED);
        nio++;
    }
}

static int find_io(uint32_t gsi)
{
    for (uint32_t i = 0; i < nio; i++)
        if (gsi >= ioapic[i].gsi_base && gsi < ioapic[i].gsi_base + ioapic[i].count) return (int)i;
    return -1;
}

int ioapic_route(uint32_t gsi, uint8_t vector, int level, int active_low, uint32_t dest)
{
    int i = find_io(gsi);
    if (i < 0) return -NTOS_ENOENT;
    uint32_t pin = gsi - ioapic[i].gsi_base;
    io_write((unsigned)i, 0x11 + 2 * pin, dest << 24);
    io_write((unsigned)i, 0x10 + 2 * pin, vector | (level ? 1u << 15 : 0) | (active_low ? 1u << 13 : 0));
    return 0;
}

void ioapic_mask(uint32_t gsi, int mask)
{
    int i = find_io(gsi);
    if (i < 0) return;
    uint32_t reg = 0x10 + 2 * (gsi - ioapic[i].gsi_base);
    uint32_t v = io_read((unsigned)i, reg);
    io_write((unsigned)i, reg, mask ? v | LVT_MASKED : v & ~LVT_MASKED);
}

/* ISA IRQ -> GSI, polarity and trigger, applying MADT interrupt source overrides. */
int isa_irq_to_gsi(uint8_t irq, int *level, int *active_low)
{
    *level = 0; *active_low = 0;
    for (uint32_t i = 0; i < g_acpi.niso; i++) {
        if (g_acpi.iso[i].bus != 0 || g_acpi.iso[i].source != irq) continue;
        uint16_t f = g_acpi.iso[i].flags;
        *active_low = (f & 3) == 3;
        *level = ((f >> 2) & 3) == 3;
        return (int)g_acpi.iso[i].gsi;
    }
    return irq;
}

/* ---- IRQ vector table ---------------------------------------------------------------------- */
#define SLOT_MAX 4
static struct { ntos_irq_handler h[SLOT_MAX]; void *ctx[SLOT_MAX]; } slots[256];
static int gsi_vec[256];
static uint8_t next_vec = VEC_IRQ_FIRST;
static ntos_spinlock irq_lock = SPINLOCK_INIT;

int irq_alloc_vector(void)
{
    spin_lock(&irq_lock);
    for (int tries = 0; tries <= VEC_IRQ_LAST - VEC_IRQ_FIRST; tries++) {
        uint8_t v = next_vec;
        next_vec = next_vec >= VEC_IRQ_LAST ? VEC_IRQ_FIRST : next_vec + 1;
        if (!slots[v].h[0]) { slots[v].h[0] = (ntos_irq_handler)1; spin_unlock(&irq_lock); return v; }   /* reserved */
    }
    spin_unlock(&irq_lock);
    return -NTOS_ENOSPC;
}

int irq_attach(uint8_t v, ntos_irq_handler h, void *ctx)
{
    spin_lock(&irq_lock);
    for (int i = 0; i < SLOT_MAX; i++) {
        if (!slots[v].h[i] || slots[v].h[i] == (ntos_irq_handler)1) {
            slots[v].ctx[i] = ctx;
            slots[v].h[i] = h;
            spin_unlock(&irq_lock);
            return 0;
        }
    }
    spin_unlock(&irq_lock);
    return -NTOS_ENOSPC;
}

void irq_detach(uint8_t v, ntos_irq_handler h, void *ctx)
{
    spin_lock(&irq_lock);
    for (int i = 0; i < SLOT_MAX; i++)
        if (slots[v].h[i] == h && slots[v].ctx[i] == ctx) { slots[v].h[i] = 0; slots[v].ctx[i] = 0; }
    spin_unlock(&irq_lock);
}

/* attach to a GSI, routing it (to the BSP) on first use; shared GSIs share one vector */
static int attach_gsi(uint32_t gsi, int level, int low, ntos_irq_handler h, void *ctx)
{
    if (gsi >= 256) return -NTOS_EINVAL;
    if (!gsi_vec[gsi]) {
        int v = irq_alloc_vector();
        if (v < 0) return v;
        int r = ioapic_route(gsi, (uint8_t)v, level, low, g_cpus[0]->apic_id);
        if (r) return r;
        gsi_vec[gsi] = v;
    }
    return irq_attach((uint8_t)gsi_vec[gsi], h, ctx);
}

int irq_register_gsi(uint32_t gsi, int level, int low, ntos_irq_handler h, void *ctx)
{
    return attach_gsi(gsi, level, low, h, ctx);
}

int irq_register_isa(uint8_t irq, ntos_irq_handler h, void *ctx)
{
    int level, low;
    int gsi = isa_irq_to_gsi(irq, &level, &low);
    return attach_gsi((uint32_t)gsi, level, low, h, ctx);
}

void irq_dispatch(struct regs *r)
{
    unsigned v = (unsigned)r->vector;
    switch (v) {
    case VEC_TIMER:
        apic_eoi();                       /* EOI first: sched_tick may switch away for a long time */
        time_tick();
        vmm_tlb_tick();
        sched_tick();
        return;
    case VEC_IPI_RESCHED:
        apic_eoi();
        schedule();
        return;
    case VEC_IPI_TLB:
        apic_eoi();
        vmm_shootdown_ipi();
        return;
    case VEC_IPI_PANIC:
        cpu_halt_forever();
    case VEC_SPURIOUS:
        return;
    }
    int handled = 0;
    for (int i = 0; i < SLOT_MAX; i++) {
        ntos_irq_handler h = slots[v].h[i];
        if (h && h != (ntos_irq_handler)1) { h(slots[v].ctx[i]); handled = 1; }
    }
    if (!handled && v < 256) kprintf("NTOS: unhandled interrupt vector %u\n", v);
    apic_eoi();
}
