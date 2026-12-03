/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Time base. time_ms()/udelay() run off the TSC calibrated against HPET/PIT;
 * this assumes a constant-rate, CPU-synchronised TSC (true on every x86_64
 * machine from the last ~15 years and in QEMU). The periodic tick (1 kHz LAPIC
 * timer) drives preemption and sleeping. */
#include "kernel.h"

uint64_t g_tsc_khz;
uint32_t g_lapic_ticks_per_ms;
static uint64_t tsc0;
static volatile uint64_t g_ticks;

void time_init(void) { tsc0 = rdtsc(); }

void time_tick(void)
{
    struct cpu *c = cpu_self();
    c->ticks++;
    if (c->id == 0) g_ticks++;
}

uint64_t time_ms(void)
{
    if (!g_tsc_khz) return 0;
    return (rdtsc() - tsc0) / g_tsc_khz;
}

void udelay(uint32_t us)
{
    if (!g_tsc_khz) {
        for (volatile uint64_t i = 0; i < (uint64_t)us * 100; i++) cpu_relax();
        return;
    }
    uint64_t end = rdtsc() + (uint64_t)us * g_tsc_khz / 1000;
    while ((int64_t)(rdtsc() - end) < 0) cpu_relax();
}
