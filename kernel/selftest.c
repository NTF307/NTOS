/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Boot-time self tests (scheduler, mutex, sleep, thread churn, work queue)
 * and the deliberate-fault test selected by the "panictest=" command line. */
#include "kernel.h"

#define NL "\n"
#define NT 8
#define ITERS 4000
#define CHURN 64

static struct mutex mtx = MUTEX_INIT;
static uint64_t counter;
static volatile uint32_t done, cpumask, churn_done, work_done;

static void worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < ITERS; i++) {
        mutex_lock(&mtx);
        counter++;
        mutex_unlock(&mtx);
        if ((i & 127) == 0) {
            __atomic_fetch_or(&cpumask, 1u << cpu_self()->id, __ATOMIC_SEQ_CST);
            yield();
        }
    }
    __atomic_add_fetch(&done, 1, __ATOMIC_SEQ_CST);
}

static void short_lived(void *arg) { (void)arg; __atomic_add_fetch(&churn_done, 1, __ATOMIC_SEQ_CST); }
static void work_fn(void *arg) { (void)arg; __atomic_add_fetch(&work_done, 1, __ATOMIC_SEQ_CST); }

static int wait_for(volatile uint32_t *v, uint32_t want, uint64_t ms)
{
    uint64_t end = time_ms() + ms;
    while (__atomic_load_n(v, __ATOMIC_SEQ_CST) < want && time_ms() < end) sleep_ms(1);
    return __atomic_load_n(v, __ATOMIC_SEQ_CST) >= want;
}

void sched_selftest(void)
{
    int ok = 1;

    for (int i = 0; i < NT; i++) thread_create("worker", worker, (void *)(uintptr_t)i);
    if (!wait_for(&done, NT, 30000)) { kprintf("NTOS: sched: only %u/%u workers finished\n", done, NT); ok = 0; }
    if (counter != (uint64_t)NT * ITERS) {
        kprintf("NTOS: sched: counter=%llu expected %llu\n", (unsigned long long)counter, (unsigned long long)NT * ITERS);
        ok = 0;
    }

    uint64_t t0 = time_ms();
    sleep_ms(50);
    uint64_t dt = time_ms() - t0;
    if (dt < 50 || dt > 150) { kprintf("NTOS: sched: sleep(50) took %llu ms\n", (unsigned long long)dt); ok = 0; }

    for (int i = 0; i < CHURN; i++) thread_create("churn", short_lived, 0);   /* exercises stack alloc/free */
    if (!wait_for(&churn_done, CHURN, 10000)) { kprintf("NTOS: sched: churn %u/%u\n", churn_done, CHURN); ok = 0; }

    for (int i = 0; i < 10; i++) work_queue(work_fn, 0);
    if (!wait_for(&work_done, 10, 5000)) { kprintf("NTOS: sched: workqueue %u/10\n", work_done); ok = 0; }

    kprintf("NTOS: sched stats: workers ran on %u cpu(s), sleep(50)=%llu ms\n", (unsigned)__builtin_popcount(cpumask),
            (unsigned long long)dt);
    kprintf(ok ? "NTOS: sched ok\n" : "NTOS: sched FAIL\n");
}

void panic_test(const char *kind)
{
    kprintf("NTOS: panictest: triggering %s\n", kind);
    if (!strcmp(kind, "div0")) {
        volatile int z = 0;
        volatile int r = 1 / z;
        (void)r;
    } else if (!strcmp(kind, "wx")) {         /* write to kernel text: must fault (W^X) */
        *(volatile uint8_t *)(uintptr_t)panic_test = 0;
    } else if (!strcmp(kind, "nx")) {         /* execute from .data: must fault (NX) */
        static uint8_t code[16] = { 0xC3 };
        ((void (*)(void))(uintptr_t)code)();
    } else if (!strcmp(kind, "panic")) {
        panic("deliberate panic() test");
    } else {
        *(volatile int *)0 = 1;               /* null dereference -> page fault */
    }
    kprintf("NTOS: panictest: fault did not happen\n");
}

/* ---- IOAPIC + MADT override routing: PIT channel 0 (ISA IRQ0, usually GSI 2 on QEMU) ---- */
static volatile uint32_t pit_ticks;
static void pit_irq(void *ctx) { (void)ctx; __atomic_add_fetch(&pit_ticks, 1, __ATOMIC_SEQ_CST); }

void irq_selftest(void)
{
    int level, low;
    int gsi = isa_irq_to_gsi(0, &level, &low);
    if (!g_acpi.nioapics) { kprintf("NTOS: irq: no IOAPIC, skipped" NL); return; }
    if (irq_register_isa(0, pit_irq, 0)) { kprintf("NTOS: irq FAIL (route)" NL); return; }
    outb(0x43, 0x34);                         /* ch0, lo/hi, mode 2 (rate generator) */
    outb(0x40, 11932 & 0xFF);                 /* ~100 Hz */
    outb(0x40, 11932 >> 8);
    sleep_ms(100);
    ioapic_mask((uint32_t)gsi, 1);
    uint32_t n = pit_ticks;
    kprintf(n >= 5 ? "NTOS: irq ok isa0->gsi%d ticks=%u" NL : "NTOS: irq FAIL isa0->gsi%d ticks=%u" NL, gsi, n);
}
