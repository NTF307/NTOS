/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* AP bring-up: INIT-SIPI-SIPI with a real-mode trampoline copied to a page
 * below 1 MiB (AP_TRAMP_PHYS; the frame allocator never hands out memory below
 * 1 MiB, so the page is reserved by construction). Each AP gets its own GDT/TSS,
 * kernel stack and per-CPU data (reached through GS base). */
#include "kernel.h"

static void ap_entry(struct cpu *c)
{
    vmm_ap_init();
    write_cr3(kernel_as.cr3);              /* leave the trampoline's low identity map */
    gdt_init_cpu(c);
    idt_load();
    apic_init_local();
    apic_timer_start();
    kprintf("NTOS: cpu %u online\n", c->id);
    sched_start_cpu_idle(c);
}

static int tramp_page_ok(void)
{
    for (uint32_t i = 0; i < g_mmap_count; i++) {
        uint64_t b = g_mmap[i].base, e = b + g_mmap[i].length;
        if (b < AP_TRAMP_PHYS + PAGE_SIZE && e > AP_TRAMP_PHYS) {
            uint32_t t = g_mmap[i].type;
            if (t != NTOS_MEM_USABLE && t != NTOS_MEM_LOADER) return 0;
        }
    }
    return 1;
}

void smp_init(void)
{
    uint32_t bsp = g_cpus[0]->apic_id;
    if (g_acpi.ncpus <= 1) {
        kprintf("NTOS: smp ok cpus=%u\n", g_ncpus_online);
        return;
    }
    size_t tsize = (size_t)((uint8_t *)ap_tramp_end - (uint8_t *)ap_tramp_start);
    if (!tramp_page_ok() || tsize > AP_DATA_OFF) {
        kprintf("NTOS: smp: no usable trampoline page, staying on 1 cpu\n");
        kprintf("NTOS: smp ok cpus=%u\n", g_ncpus_online);
        return;
    }
    uint8_t *dst = P2V(AP_TRAMP_PHYS);
    memcpy(dst, ap_tramp_start, tsize);
    volatile struct ap_data *d = (volatile struct ap_data *)(dst + AP_DATA_OFF);
    d->cr3 = vmm_ap_boot_cr3();
    d->entry = (uint64_t)ap_entry;

    uint32_t next_id = 1;
    for (uint32_t i = 0; i < g_acpi.ncpus; i++) {
        uint32_t apic = g_acpi.cpus[i].apic_id;
        if (apic == bsp) continue;
        if (next_id >= MAX_CPUS) break;
        struct cpu *c = cpu_alloc(next_id, apic);
        void *stack = kstack_alloc();
        if (!stack) panic("smp: no kernel stack for cpu %u", next_id);
        d->stack = (uint64_t)stack;
        d->arg = (uint64_t)c;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);

        apic_send_init(apic);
        udelay(10000);
        apic_send_sipi(apic, AP_TRAMP_PHYS >> 12);
        udelay(200);
        apic_send_sipi(apic, AP_TRAMP_PHYS >> 12);

        uint64_t deadline = time_ms() + 1000;
        while (!__atomic_load_n(&c->online, __ATOMIC_ACQUIRE) && time_ms() < deadline) cpu_relax();
        if (!c->online) {
            kprintf("NTOS: cpu %u (apic %u) failed to start\n", next_id, apic);
            g_cpus[next_id] = 0;
            continue;
        }
        next_id++;
    }
    kprintf("NTOS: smp ok cpus=%u\n", g_ncpus_online);
}
