/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Exception dispatch, panic path (serial + framebuffer): register dump and
 * stack trace. The panic path takes no locks and allocates nothing. */
#include "../../proc.h"

volatile int g_panicking;
int logdisk_panic(void);                                   /* kernel/logdisk.c */

static const char *const exc_name[32] = {
    "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range", "invalid opcode",
    "device not available", "double fault", "coprocessor overrun", "invalid TSS", "segment not present",
    "stack fault", "general protection fault", "page fault", "reserved", "x87 FP exception",
    "alignment check", "machine check", "SIMD FP exception", "virtualization exception",
    "control protection", "reserved", "reserved", "reserved", "reserved", "reserved", "reserved",
    "hypervisor injection", "VMM communication", "security exception", "reserved",
};

static void line_both(const char *fmt, ...)
{
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    serial_write_raw(buf);
    serial_write_raw("\n");
    fb_panic_line(buf);
}

static int kernel_addr_ok(uint64_t a)
{
    if (a < 0xFFFF800000000000ull) return 0;
    return vmm_translate(&kernel_as, a) != 0;
}

static void backtrace(uint64_t rip, uint64_t rbp)
{
    line_both("stack trace:");
    line_both("  #0 %016llx", (unsigned long long)rip);
    for (int i = 1; i < 16; i++) {
        if (!rbp || (rbp & 7) || !kernel_addr_ok(rbp) || !kernel_addr_ok(rbp + 8)) break;
        uint64_t ret = ((uint64_t *)rbp)[1];
        if (!ret) break;
        line_both("  #%d %016llx", i, (unsigned long long)ret);
        uint64_t next = ((uint64_t *)rbp)[0];
        if (next <= rbp) break;
        rbp = next;
    }
}

static NTOS_NORETURN void do_panic(const struct regs *r, const char *msg)
{
    __asm__ volatile("cli");
    if (__atomic_exchange_n(&g_panicking, 1, __ATOMIC_SEQ_CST)) cpu_halt_forever();
    if (g_ncpus_online > 1) apic_send_ipi_all_but_self(VEC_IPI_PANIC);

    fb_panic_begin();
    uint32_t cpuid = 0;
    struct cpu *c = 0;
    uint64_t gsb = rdmsr(MSR_GS_BASE);
    if (gsb >= 0xFFFF800000000000ull) { c = (struct cpu *)gsb; cpuid = c->id; }
    serial_write_raw("\n");
    line_both("NTOS: PANIC: %s", msg);
    line_both("cpu %u  thread %s", cpuid, (c && c->cur) ? c->cur->name : "?");
    if (r) {
        line_both("vector=%llu error=%llx cr2=%016llx", (unsigned long long)r->vector, (unsigned long long)r->error,
                  (unsigned long long)read_cr2());
        line_both("RIP=%016llx RSP=%016llx RFLAGS=%08llx", (unsigned long long)r->rip, (unsigned long long)r->rsp,
                  (unsigned long long)r->rflags);
        line_both("RAX=%016llx RBX=%016llx RCX=%016llx", (unsigned long long)r->rax, (unsigned long long)r->rbx,
                  (unsigned long long)r->rcx);
        line_both("RDX=%016llx RSI=%016llx RDI=%016llx", (unsigned long long)r->rdx, (unsigned long long)r->rsi,
                  (unsigned long long)r->rdi);
        line_both("RBP=%016llx R8 =%016llx R9 =%016llx", (unsigned long long)r->rbp, (unsigned long long)r->r8,
                  (unsigned long long)r->r9);
        line_both("R10=%016llx R11=%016llx R12=%016llx", (unsigned long long)r->r10, (unsigned long long)r->r11,
                  (unsigned long long)r->r12);
        line_both("R13=%016llx R14=%016llx R15=%016llx", (unsigned long long)r->r13, (unsigned long long)r->r14,
                  (unsigned long long)r->r15);
        line_both("CS=%llx SS=%llx CR3=%016llx", (unsigned long long)r->cs, (unsigned long long)r->ss,
                  (unsigned long long)read_cr3());
        backtrace(r->rip, r->rbp);
    } else {
        uint64_t rbp;
        __asm__ volatile("movq %%rbp, %0" : "=r"(rbp));
        backtrace((uint64_t)__builtin_return_address(0), rbp);
    }
    line_both("system halted");
    int saved = logdisk_panic();                        /* log=disk: the unflushed log tail goes into PANIC.LOG */
    if (saved > 0) line_both("log saved to disk (PANIC.LOG)");
    else if (saved < 0) line_both("log NOT saved: disk write failed");
    cpu_halt_forever();
}

NTOS_NORETURN void panic(const char *fmt, ...)
{
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    do_panic(0, buf);
}

NTOS_NORETURN void panic_regs(const struct regs *r, const char *what) { do_panic(r, what); }

void trap_dispatch(struct regs *r)
{
    if (r->vector >= 32) {
        irq_dispatch(r);
        if (r->cs & 3) proc_check_killed();           /* returning to a process that was killed */
        return;
    }
    if (r->vector == 2) {                       /* NMI: log, keep running */
        if (!g_panicking) kprintf("NTOS: NMI on cpu %u\n", cpu_self()->id);
        return;
    }
    if (r->vector == 14 && !(r->cs & 3) && r->rip == (uint64_t)uaccess_copy_insn) {
        r->rip = (uint64_t)uaccess_fixup;             /* kernel touched a bad user pointer: copy returns an error */
        return;
    }
    if (r->cs & 3) {                                  /* ring 3 misbehaved: kill the process, not the kernel */
        char w[48];
        if (r->vector == 14) ksnprintf(w, sizeof w, "page fault (%s%s)", (r->error & 2) ? "write" : "read",
                                       (r->error & 16) ? ", fetch" : "");
        else ksnprintf(w, sizeof w, "%s", exc_name[r->vector]);
        proc_user_fault(r, w);
    }
    char msg[120];
    if (r->vector == 14) {
        uint64_t e = r->error;
        ksnprintf(msg, sizeof msg, "page fault at %016llx (%s, %s%s%s)", (unsigned long long)read_cr2(),
                  (e & 1) ? "protection violation" : "page not present", (e & 2) ? "write" : "read",
                  (e & 4) ? ", user" : "", (e & 16) ? ", instruction fetch" : "");
    } else {
        ksnprintf(msg, sizeof msg, "%s (vector %u, error %llx)", exc_name[r->vector], (unsigned)r->vector,
                  (unsigned long long)r->error);
    }
    do_panic(r, msg);
}
