/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Power off and restart.
 *
 * Off: ACPI S5. The sleep type values come from the \_S5 package in the DSDT; there is no AML interpreter, only a
 * scan for `Name (_S5_, Package () { a, b, ... })` (the package is constants on every PC firmware). SCI_EN is
 * switched on through SMI_CMD only if it is clear, then SLP_TYP | SLP_EN go to PM1a_CNT (and PM1b_CNT).
 * Restart: the FADT reset register, then the chipset reset port 0xCF9, then the keyboard controller pulse, then a
 * triple fault. Each step gets a moment to work before the next one is tried. Compiled with NTOS_POWER_HOSTED
 * only the AML scan is built, for the unit tests on Windows. */
#ifdef NTOS_POWER_HOSTED
#include <string.h>
#else
#include "kernel.h"
#include <ntos/syscall.h>
#endif
#include "power.h"

int acpi_find_s5(const uint8_t *aml, size_t len, uint8_t *typa, uint8_t *typb)
{
    if (!aml || len < 10) return -1;
    for (size_t i = 1; i + 4 <= len; i++) {
        if (memcmp(aml + i, "_S5_", 4)) continue;
        if (!(aml[i - 1] == 0x08 || (aml[i - 1] == 0x5C && i >= 2 && aml[i - 2] == 0x08))) continue;   /* NameOp [RootChar] */
        size_t p = i + 4;
        if (p >= len || aml[p] != 0x12) continue;                                                      /* PackageOp */
        p++;
        if (p >= len) continue;
        p += 1 + (aml[p] >> 6);                                                                        /* PkgLength */
        if (p >= len || aml[p] < 2) continue;                                                          /* NumElements */
        p++;
        uint8_t v[2];
        int ok = 1;
        for (int k = 0; k < 2 && ok; k++) {
            if (p >= len) { ok = 0; break; }
            switch (aml[p]) {
            case 0x00: v[k] = 0; p += 1; break;                                                        /* ZeroOp */
            case 0x01: v[k] = 1; p += 1; break;                                                        /* OneOp */
            case 0x0A: if (p + 1 >= len) { ok = 0; break; } v[k] = aml[p + 1]; p += 2; break;          /* BytePrefix */
            case 0x0B: if (p + 2 >= len) { ok = 0; break; } v[k] = aml[p + 1]; if (aml[p + 2]) ok = 0; p += 3; break;   /* WordPrefix */
            default: ok = 0; break;
            }
            if (ok && v[k] > 7) ok = 0;
        }
        if (!ok) continue;
        *typa = v[0]; *typb = v[1];
        return 0;
    }
    return -1;
}

#ifndef NTOS_POWER_HOSTED
#include "arch/x86_64/arch.h"
#include "vfs.h"

void udelay(uint32_t us);

static void delay_ms(uint32_t ms) { while (ms--) udelay(1000); }

static uint64_t save_flags_cli(void)
{
    uint64_t f;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(f) :: "memory");
    return f;
}

static void restore_flags(uint64_t f) { if (f & 0x200) __asm__ volatile("sti" ::: "memory"); }

/* ---- generic address access ---- */
static volatile uint8_t *gas_mem(const struct acpi_gas *g) { return mmio_map((paddr_t)g->addr, 8); }

static uint16_t pm1_read(const struct acpi_gas *g)
{
    if (!g->addr) return 0;
    if (g->space == 1) return inw((uint16_t)g->addr);
    volatile uint8_t *m = gas_mem(g);
    return m ? *(volatile uint16_t *)m : 0;
}

static void pm1_write(const struct acpi_gas *g, uint16_t v)
{
    if (!g->addr) return;
    if (g->space == 1) { outw((uint16_t)g->addr, v); return; }
    volatile uint8_t *m = gas_mem(g);
    if (m) *(volatile uint16_t *)m = v;
}

static void gas_write8(const struct acpi_gas *g, uint8_t v)
{
    if (g->space == 1) outb((uint16_t)g->addr, v);
    else if (g->space == 0) { volatile uint8_t *m = gas_mem(g); if (m) *m = v; }
    else if (g->space == 2) {                                       /* PCI config, bus 0: device<<32 | function<<16 | offset */
        uint32_t dev = (uint32_t)(g->addr >> 32) & 0x1F, fn = (uint32_t)(g->addr >> 16) & 7, off = (uint32_t)g->addr & 0xFC;
        outl(0xCF8, 0x80000000u | dev << 11 | fn << 8 | off);
        outb((uint16_t)(0xCFC + (g->addr & 3)), v);
    }
}

#define SCI_EN  0x0001u
#define SLP_EN  0x2000u
#define SLP_TYP 0x1C00u

/* Returns only if the machine did not power off. */
static int power_off(void)
{
    const struct acpi_fadt_info *f = acpi_fadt();
    if (!f->valid || !f->pm1a.addr) { kprintf("NTOS: power: no usable FADT (valid=%d pm1a=%llx)\r\n", f->valid, (unsigned long long)f->pm1a.addr); return -NTOS_EIO; }
    size_t dl = 0;
    const uint8_t *d = acpi_dsdt(&dl);
    uint8_t ta = 0, tb = 0;
    if (!d || dl <= 36 || acpi_find_s5(d + 36, dl - 36, &ta, &tb)) { kprintf("NTOS: power: no \\_S5 object in the DSDT\r\n"); return -NTOS_EIO; }
    kprintf("NTOS: power: S5 SLP_TYP %u/%u PM1a=%llx PM1b=%llx\r\n", ta, tb, (unsigned long long)f->pm1a.addr, (unsigned long long)f->pm1b.addr);
    uint64_t fl = save_flags_cli();
    int sci = (pm1_read(&f->pm1a) & SCI_EN) != 0;
    if (!sci && f->smi_cmd && f->acpi_enable) {
        outb((uint16_t)f->smi_cmd, f->acpi_enable);                 /* hand the hardware to the OS; never wait long for it */
        for (int i = 0; i < 300 && !sci; i++) { udelay(1000); sci = (pm1_read(&f->pm1a) & SCI_EN) != 0; }
    }
    /* stop the other CPUs (they would keep running while the platform goes down); from here the log is lock-free */
    if (g_ncpus_online > 1) apic_send_ipi_all_but_self(VEC_IPI_PANIC);
    delay_ms(5);
    uint16_t a = (uint16_t)((pm1_read(&f->pm1a) & ~(SLP_TYP | SLP_EN)) | (uint16_t)(ta << 10));
    uint16_t b = (uint16_t)((pm1_read(&f->pm1b) & ~(SLP_TYP | SLP_EN)) | (uint16_t)(tb << 10));
    pm1_write(&f->pm1a, a);
    pm1_write(&f->pm1b, b);
    pm1_write(&f->pm1a, (uint16_t)(a | SLP_EN));
    pm1_write(&f->pm1b, (uint16_t)(b | SLP_EN));
    delay_ms(1000);
    serial_write_raw("NTOS: power: S5 did not power the machine off (SCI_EN ");
    serial_write_raw(sci ? "set" : "clear");
    serial_write_raw(")\r\n");
    restore_flags(fl);
    return -NTOS_EIO;
}

static void kbc_wait(void)
{
    for (int i = 0; i < 0x10000 && (inb(0x64) & 2); i++) udelay(1);
}

static NTOS_NORETURN void power_restart(void)
{
    const struct acpi_fadt_info *f = acpi_fadt();
    save_flags_cli();
    if (g_ncpus_online > 1) apic_send_ipi_all_but_self(VEC_IPI_PANIC);
    delay_ms(5);
    if (f->valid && (f->flags & (1u << 10)) && f->reset.addr) {
        serial_write_raw("NTOS: power: reset via the FADT reset register\r\n");
        gas_write8(&f->reset, f->reset_value);
        delay_ms(250);
    }
    serial_write_raw("NTOS: power: reset via port 0xCF9\r\n");
    outb(0xCF9, 0x02);
    udelay(50);
    outb(0xCF9, 0x06);
    delay_ms(250);
    serial_write_raw("NTOS: power: reset via the keyboard controller\r\n");
    kbc_wait();
    outb(0x64, 0xFE);
    delay_ms(250);
    serial_write_raw("NTOS: power: reset by triple fault\r\n");
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) empty = { 0, 0 };
    __asm__ volatile("lidt %0; ud2" :: "m"(empty));
    cpu_halt_forever();
}

int64_t power_syscall(struct proc *p, uint64_t action)
{
    (void)p;
    if (action != NTOS_POWER_OFF && action != NTOS_POWER_RESTART) return -NTOS_EINVAL;
    kprintf("NTOS: power: %s requested\r\n", action == NTOS_POWER_OFF ? "off" : "restart");
    vfs_sync();                                   /* disk volumes: everything written and marked clean before the power goes */
    if (action == NTOS_POWER_RESTART) power_restart();
    return power_off();
}
#endif
