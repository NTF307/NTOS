/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Kernel-internal interfaces. Drivers only use <ntos/driver.h>. */
#ifndef NTOS_KERNEL_H
#define NTOS_KERNEL_H

#include <ntos/types.h>
#include <ntos/bootinfo.h>
#include <ntos/driver.h>
#include <kprintf.h>
#include <string.h>
#include <stdarg.h>
#include "arch/x86_64/arch.h"

#define PAGE_SIZE  4096ull
#define PAGE_SHIFT 12
#define MIB (1024ull * 1024)
#define GIB (1024ull * MIB)

/* ---- virtual address space layout ---------------------------------------- */
#define DIRECT_MAP_BASE 0xFFFF800000000000ull   /* all RAM, phys + base          */
#define MMIO_VA_BASE    0xFFFFC00000000000ull   /* mmio_map() region (512 GiB)   */
#define MMIO_VA_SIZE    (512ull * GIB)
#define KSTACK_VA_BASE  0xFFFFE00000000000ull   /* kernel stacks with guard pages */
#define KSTACK_SLOT     (32ull * 1024)          /* guard page + 28 KiB stack      */
#define KSTACK_SLOTS    4096
#define KSTACK_SIZE     (KSTACK_SLOT - PAGE_SIZE)

#define P2V(p) ((void *)((uint64_t)(p) + DIRECT_MAP_BASE))
#define V2P(v) ((paddr_t)((uint64_t)(v) - DIRECT_MAP_BASE))

#define NTOS_NOINLINE __attribute__((noinline))
#define MAX_CPUS 64

/* ---- spinlocks: raw (no IRQ handling) and IRQ-safe (driver.h) ----------- */
#define SPINLOCK_INIT { 0, 0 }
static inline void raw_lock(volatile uint32_t *l)
{
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(l, __ATOMIC_RELAXED)) cpu_relax();
}
static inline void raw_unlock(volatile uint32_t *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

/* ---- logging / panic ------------------------------------------------------ */
void kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void serial_init(void);
void serial_putc(char c);
size_t klog_read(uint64_t *pos, char *out, size_t max, int *lost);   /* the kernel log ring: bytes from absolute position *pos (clamped to what is kept) */
void klog_prepend(const char *s, size_t n);                           /* the loader's log, before the first kernel line */
uint64_t klog_total_bytes(void);                                      /* bytes ever written to the log */
void serial_write_raw(const char *s);          /* no locking: panic path */
NTOS_NORETURN void panic(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
NTOS_NORETURN void panic_regs(const struct regs *r, const char *what);
void kernel_halt_forever(void);
extern volatile int g_panicking;

/* ---- boot information ----------------------------------------------------- */
extern struct ntos_bootinfo g_bi;                      /* copy */
extern struct ntos_mem_region g_mmap[];                /* copy */
extern uint32_t g_mmap_count;
extern char g_cmdline[256];
int  cmdline_has(const char *word);                    /* "panictest" or "panictest=1" */
const char *cmdline_get(const char *key);              /* value after key=, or NULL */

/* ---- pmm.c ----------------------------------------------------------------- */
void     pmm_init(const struct ntos_mem_region *map, uint32_t n);
void     pmm_use_direct_map(void);
paddr_t  pmm_alloc(void);                              /* one frame, 0 on failure */
paddr_t  pmm_alloc_zeroed(void);
paddr_t  pmm_alloc_below(uint64_t limit);              /* frame below `limit` */
paddr_t  pmm_alloc_contig(size_t pages, size_t align_pages, uint64_t limit);
void     pmm_free(paddr_t p, size_t pages);
void     pmm_reclaim_loader(const struct ntos_mem_region *map, uint32_t n);
uint64_t pmm_total_pages(void);
uint64_t pmm_free_pages(void);
/* Reservations: frames promised to reserved RAM drives. Ordinary allocations never take them. */
int      pmm_reserve(uint64_t pages, uint64_t keep_free);  /* 0, or -ENOMEM if free-reserved < pages+keep_free */
void     pmm_unreserve(uint64_t pages);
paddr_t  pmm_alloc_reserved(void);                     /* zeroed frame taken out of the reservation */
void     pmm_free_reserved(paddr_t p);                  /* frees it and puts it back into the reservation */
uint64_t pmm_reserved_pages(void);
uint64_t pmm_ram_top(void);

/* ---- vmm.c ----------------------------------------------------------------- */
#define VM_W      0x01
#define VM_X      0x02
#define VM_USER   0x04
#define VM_UC     0x08     /* uncached (MMIO)            */
#define VM_WC     0x10     /* write-combining (framebuffer) */
struct aspace { uint64_t cr3; ntos_spinlock lock; uint64_t pages; /* user pages mapped (Task manager) */ };
extern struct aspace kernel_as;
extern uint64_t g_pt_flags_nx;
struct vmm_boot { uint64_t cr3; };
/* Builds the kernel page tables and switches to them, then runs `next` on a new
 * kernel stack. Never returns. */
NTOS_NORETURN void vmm_init_and_switch(void (*next)(void));
int      vmm_map(struct aspace *as, uint64_t va, paddr_t pa, uint32_t flags);
int      vmm_map_range(struct aspace *as, uint64_t va, paddr_t pa, size_t size, uint32_t flags);
int      vmm_unmap(struct aspace *as, uint64_t va);                /* local flush only; user ASes: call vmm_shootdown after */
void     vmm_shootdown(struct aspace *as, uint64_t va, size_t pages);   /* thread context, no locks held */
void     vmm_shootdown_ipi(void);                                  /* VEC_IPI_TLB handler */
paddr_t  vmm_translate(struct aspace *as, uint64_t va);            /* 0 if unmapped */
struct aspace *vmm_create_user_as(void);
void     vmm_destroy_user_as(struct aspace *as);
void     vmm_switch(struct aspace *as);
void     vmm_flush_all_later(void);                                /* bump TLB epoch */
uint64_t vmm_flush_gen(void);
void     vmm_tlb_tick(void);                                       /* per-CPU, from timer */
uint64_t vmm_min_flush_gen(void);
void    *kstack_alloc(void);                                       /* returns top of stack */
void     kstack_free(void *top);
void     vmm_ap_init(void);
void    *mmio_map_wc(paddr_t phys, size_t size);                                        /* PAT/EFER/CR0 on an AP */
uint64_t vmm_ap_boot_cr3(void);                                    /* low identity PML4 for the trampoline */

/* ---- heap.c ------------------------------------------------------------------ */
void  heap_init(void);
void *dma_alloc(size_t size, size_t align, paddr_t *phys);
void  dma_free(void *virt, size_t size);

/* ---- fb.c -------------------------------------------------------------------- */
void fb_init(const struct ntos_framebuffer *fb);
void fb_splash(const char *text);
void fb_panic_begin(void);
void fb_panic_line(const char *s);
int  fb_ready(void);
int  fb_size(uint32_t *w, uint32_t *h);                 /* 0 if there is no framebuffer */
void fb_fill_rgb(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb);
void fb_cell(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *cov, uint32_t fg, uint32_t bg);
void fb_blit(const uint32_t *src, uint32_t stride_px, int32_t x, int32_t y, int32_t w, int32_t h);
void fb_set_update(void (*fn)(int32_t x, int32_t y, int32_t w, int32_t h));   /* display driver: called after each blit */
void serial_write_nolog(const char *s, size_t n);          /* same, not recorded in the klog ring (user program output) */
void serial_write(const char *s, size_t n);             /* locked, for console mirroring */

/* ---- gdt/idt/trap -------------------------------------------------------------- */
struct cpu;
void gdt_init_cpu(struct cpu *c);
void idt_init(void);
void idt_load(void);
void trap_dispatch(struct regs *r);       /* called from entry.asm */
extern void *isr_stub_table[256];

/* ---- ACPI ------------------------------------------------------------------------ */
struct acpi_cpu { uint32_t apic_id; uint32_t uid; uint8_t enabled; };
struct acpi_ioapic { uint8_t id; uint32_t addr; uint32_t gsi_base; };
struct acpi_iso { uint8_t bus, source; uint32_t gsi; uint16_t flags; };
struct acpi_mcfg { uint64_t base; uint16_t seg; uint8_t bus_start, bus_end; };
#define ACPI_MAX_IOAPIC 8
#define ACPI_MAX_ISO 32
#define ACPI_MAX_MCFG 4
struct acpi_info {
    int      ok;
    uint64_t lapic_addr;
    struct acpi_cpu cpus[MAX_CPUS];  uint32_t ncpus;
    struct acpi_ioapic ioapics[ACPI_MAX_IOAPIC]; uint32_t nioapics;
    struct acpi_iso iso[ACPI_MAX_ISO]; uint32_t niso;
    struct acpi_mcfg mcfg[ACPI_MAX_MCFG]; uint32_t nmcfg;
    uint64_t hpet_addr;
    int      have_fadt;
    uint32_t pic_compat;
};
extern struct acpi_info g_acpi;
void  acpi_init(void);
void *acpi_map(paddr_t p, size_t len);

/* ---- APIC / IRQs ---------------------------------------------------------------------- */
void     apic_init_bsp(void);
void     apic_init_local(void);               /* every CPU */
uint32_t apic_id(void);
uint32_t apic_id_early(void);                 /* from CPUID, before the APIC is mapped */
void     apic_eoi(void);
void     apic_send_ipi(uint32_t dest_apic, uint32_t vector);
void     apic_send_ipi_all_but_self(uint32_t vector);
void     apic_send_init(uint32_t dest_apic);
void     apic_send_sipi(uint32_t dest_apic, uint8_t page);
void     apic_timer_start(void);              /* periodic tick on this CPU */
void     apic_calibrate(void);                /* BSP: LAPIC timer + TSC */
void     ioapic_init(void);
int      ioapic_route(uint32_t gsi, uint8_t vector, int level, int active_low, uint32_t dest_apic);
void     ioapic_mask(uint32_t gsi, int mask);
int      isa_irq_to_gsi(uint8_t irq, int *level, int *active_low);
int      irq_alloc_vector(void);
int      irq_attach(uint8_t vector, ntos_irq_handler h, void *ctx);
void     irq_detach(uint8_t vector, ntos_irq_handler h, void *ctx);
void     irq_dispatch(struct regs *r);
/* route a legacy ISA IRQ (MADT overrides applied) to `h` on the BSP */
int      irq_register_gsi(uint32_t gsi, int level, int active_low, ntos_irq_handler h, void *ctx);
int      irq_register_isa(uint8_t irq, ntos_irq_handler h, void *ctx);

/* ---- time ---------------------------------------------------------------------------------- */
void     time_init(void);
void     time_tick(void);                      /* BSP timer tick bookkeeping */
extern uint64_t g_tsc_khz;
extern uint32_t g_lapic_ticks_per_ms;

/* ---- scheduler -------------------------------------------------------------------------------- */
struct proc;
enum { TS_RUNNING = 1, TS_READY, TS_BLOCKED, TS_SLEEPING, TS_DEAD };
struct thread {
    uint64_t rsp;                  /* must be first (ctx_switch) */
    struct thread *next;           /* run queue / free list link */
    struct thread *wnext;          /* wait queue link */
    struct thread *snext;          /* sleep list link */
    volatile int state, on_cpu;
    struct cpu *cpu;               /* home CPU (run queue it lives on) */
    int id, slice;
    uint64_t wake_ms;
    void *kstack_top;
    void (*fn)(void *);
    void *arg;
    char name[16];
    struct proc *proc;             /* owning process (user threads), else NULL */
    struct thread *pnext;          /* process thread list */
    int tw, timed_out;             /* in an interruptible (timed) wait / the wait timed out */
    struct cpu *sleep_cpu;         /* whose sleepers list holds a timed waiter */
    uint8_t fpu[512] __attribute__((aligned(16)));   /* FXSAVE area, user threads only */
};
struct cpu {
    struct cpu *self;              /* gs:0 */
    uint64_t kstack_top;           /* gs:8  syscall entry stack (current thread's kstack) */
    uint64_t user_rsp;             /* gs:16 scratch for the syscall entry */
    uint64_t cur_cr3;              /* address space loaded on this CPU (TLB shootdowns) */
    volatile uint32_t sd_pending;  /* TLB shootdown requested */
    uint32_t id, apic_id;
    volatile uint32_t online;
    struct thread *cur, *idle, *prev;
    volatile uint32_t rq_lock;
    struct thread *rq_head, *rq_tail;
    uint32_t rq_len;
    struct thread *sleepers;
    volatile int need_resched;
    uint64_t ticks, flush_gen;
    uint64_t idle_ticks;           /* ticks spent in the idle thread (Task manager: CPU use) */
    struct tss64 tss;
    uint64_t gdt[8];
    uint8_t *ist_stack[4];
};
extern struct cpu *g_cpus[MAX_CPUS];
extern uint32_t g_ncpus_online, g_ncpus;
static inline struct cpu *cpu_self(void)
{
    struct cpu *c;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(c));
    return c;
}
static inline struct thread *current(void) { return cpu_self()->cur; }

struct waitq { ntos_spinlock lock; struct thread *head, *tail; };
#define WAITQ_INIT { SPINLOCK_INIT, 0, 0 }
struct mutex { struct waitq wq; struct thread *owner; };
#define MUTEX_INIT { WAITQ_INIT, 0 }

void sched_init_bsp(void);                    /* turns the running context into thread "main" */
void sched_start_cpu_idle(struct cpu *c);     /* AP: become idle thread, never returns */
struct thread *thread_create(const char *name, void (*fn)(void *), void *arg);
struct thread *thread_create_proc(const char *name, void (*fn)(void *), void *arg, struct proc *p);
uint64_t proc_cr3(struct proc *p);
void proc_thread_reaped(struct proc *p);
void proc_thread_link(struct proc *p, struct thread *t);
void proc_thread_unlink(struct thread *t);       /* proc.c, from the scheduler when a user thread is freed */
NTOS_NORETURN void thread_exit(void);
void schedule(void);
void yield(void);
void sched_tick(void);                        /* timer interrupt on every CPU */
void waitq_wait(struct waitq *wq);            /* hold wq->lock; blocks, returns with lock held */
void waitq_wake_one(struct waitq *wq);        /* hold wq->lock */
void waitq_wake_all(struct waitq *wq);
/* Interruptible wait: hold wq->lock; ms == 0 waits forever. Returns with the lock held: 1 = timed out, 0 = woken
 * by waitq_wake_* or by thread_interrupt() (callers re-check their condition and whether the process died). */
int  waitq_wait_timeout(struct waitq *wq, uint64_t ms);
void thread_interrupt(struct thread *t);      /* wakes a thread blocked in waitq_wait_timeout */
void mutex_lock(struct mutex *m);
void mutex_unlock(struct mutex *m);
void thread_wake(struct thread *t);
void workq_init(void);
extern void ctx_switch(uint64_t *old_rsp, uint64_t new_rsp);
extern void thread_start_asm(void);
NTOS_NORETURN void switch_stack_call(void *stack_top, void (*fn)(void));

/* ---- SMP --------------------------------------------------------------------------------------- */
void smp_init(void);
struct cpu *cpu_alloc(uint32_t id, uint32_t apic);
extern void ap_tramp_start(void), ap_tramp_end(void);
#define AP_TRAMP_PHYS   0x8000
#define AP_DATA_OFF     0x800
struct ap_data { uint64_t cr3, stack, entry, arg; };

/* ---- PCI --------------------------------------------------------------------------------------- */
void pci_init(void);
struct ntos_dev_info;
int  pci_dev_list(struct ntos_dev_info *out, int max);   /* SYS_DEV_LIST: PCI part */
int  usb_dev_list(struct ntos_dev_info *out, int max);   /* SYS_DEV_LIST: USB part (kernel/usb/usb.c) */
extern uint32_t g_pci_count;

/* ---- user mode: see proc.h / vfs.h / input.h / console.h ---------------------------------- */
extern uint8_t g_smap;
extern uint64_t g_cr4_hard;
void arch_user_init_cpu(void);                /* EFER.SCE, STAR/LSTAR/FMASK, SSE enable */

/* ---- self tests / misc ---------------------------------------------------------------------------- */
void sched_selftest(void);
void irq_selftest(void);
void panic_test(const char *kind);

#endif
