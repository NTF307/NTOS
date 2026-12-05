/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Preemptive round-robin scheduler for kernel threads, per-CPU run queues.
 *
 * Rules that keep it simple and correct:
 *  - A thread lives on its "home" CPU's run queue (t->cpu). Wake-ups enqueue
 *    there (IPI if that CPU is idle). Only an idle CPU migrates work, by taking
 *    a READY, !on_cpu thread from another queue with a trylock.
 *  - schedule() runs with IRQs off and holds the local rq lock across the
 *    context switch; the *next* thread releases it in sched_finish_switch().
 *  - t->on_cpu is set while a thread's stack may still be in use, cleared in
 *    finish_switch(); stealing and stack freeing respect it.
 *  - Wait queues are monitors: the waitq lock protects the condition. */
#include "kernel.h"
#include "proc.h"

struct cpu *g_cpus[MAX_CPUS];
uint32_t g_ncpus_online, g_ncpus;
static volatile int next_tid = 1;
#define SLICE_TICKS 10

static inline int try_lock(volatile uint32_t *l) { return !__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE); }

struct cpu *cpu_alloc(uint32_t id, uint32_t apic)
{
    struct cpu *c = kzalloc(sizeof *c);
    if (!c) panic("cpu_alloc: out of memory");
    c->self = c; c->id = id; c->apic_id = apic;
    g_cpus[id] = c;
    if (id >= g_ncpus) g_ncpus = id + 1;
    return c;
}

static void rq_push(struct cpu *c, struct thread *t)
{
    t->next = 0;
    if (c->rq_tail) c->rq_tail->next = t; else c->rq_head = t;
    c->rq_tail = t;
    c->rq_len++;
}

static struct thread *rq_pop(struct cpu *c)
{
    struct thread *t = c->rq_head;
    if (!t) return 0;
    c->rq_head = t->next;
    if (!c->rq_head) c->rq_tail = 0;
    t->next = 0;
    c->rq_len--;
    return t;
}

/* take a READY thread that is not mid-switch from a busy CPU */
static struct thread *steal(struct cpu *me)
{
    for (uint32_t i = 0; i < g_ncpus; i++) {
        struct cpu *v = g_cpus[i];
        if (!v || v == me || !v->online || !v->rq_head) continue;
        if (!try_lock(&v->rq_lock)) continue;
        struct thread *prev = 0;
        for (struct thread *t = v->rq_head; t; prev = t, t = t->next) {
            if (t->state == TS_READY && !t->on_cpu) {
                if (prev) prev->next = t->next; else v->rq_head = t->next;
                if (v->rq_tail == t) v->rq_tail = prev;
                v->rq_len--;
                t->next = 0;
                raw_unlock(&v->rq_lock);
                return t;
            }
        }
        raw_unlock(&v->rq_lock);
    }
    return 0;
}

static void reap(struct thread *t)
{
    struct proc *pr = t->proc;
    if (pr) proc_thread_unlink(t);
    kstack_free(t->kstack_top);
    kfree(t);
    if (pr) proc_thread_reaped(pr);
}

static inline void fpu_save(struct thread *t) { __asm__ volatile("fxsave %0" : "=m"(t->fpu) :: "memory"); }
static inline void fpu_load(struct thread *t) { __asm__ volatile("fxrstor %0" :: "m"(t->fpu) : "memory"); }

static void finish_switch(void)
{
    struct cpu *c = cpu_self();
    struct thread *p = c->prev, *dead = 0;
    c->prev = 0;
    if (p) {
        p->on_cpu = 0;
        if (p->state == TS_DEAD) dead = p;
    }
    if (c->cur->proc) fpu_load(c->cur);
    raw_unlock(&c->rq_lock);
    if (dead) reap(dead);                     /* after the unlock: reaping may take other locks */
}

void sched_finish_new(void)
{
    finish_switch();
    __asm__ volatile("sti");
}

void schedule(void)
{
    uint64_t fl = irq_save();
    struct cpu *c = cpu_self();
    raw_lock(&c->rq_lock);
    struct thread *prev = c->cur;
    if (prev->state == TS_RUNNING && prev != c->idle) {
        prev->state = TS_READY;
        rq_push(c, prev);
    }
    struct thread *next = rq_pop(c);
    if (!next) {
        raw_unlock(&c->rq_lock);
        next = steal(c);                      /* idle CPU: look for work elsewhere */
        raw_lock(&c->rq_lock);
        if (next) next->cpu = c;
        else next = rq_pop(c);
        if (!next) next = c->idle;
    }
    next->state = TS_RUNNING;
    next->on_cpu = 1;
    if (next == prev) {
        raw_unlock(&c->rq_lock);
        irq_restore(fl);
        return;
    }
    c->prev = prev;
    c->cur = next;
    c->tss.rsp[0] = (uint64_t)next->kstack_top;
    c->kstack_top = (uint64_t)next->kstack_top;
    if (prev->proc) fpu_save(prev);
    {   /* every thread runs in its own address space; kernel threads in the kernel's (never a stale user one) */
        uint64_t want = next->proc ? proc_cr3(next->proc) : kernel_as.cr3;
        if (want != c->cur_cr3) {
            c->cur_cr3 = want;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            write_cr3(want);
        }
    }
    ctx_switch(&prev->rsp, next->rsp);
    finish_switch();                          /* now running as `next`, on whatever CPU switched to us */
    irq_restore(fl);
}

void yield(void) { schedule(); }

void sched_tick(void)
{
    struct cpu *c = cpu_self();
    if (!c->cur) return;
    if (c->sleepers) {
        uint64_t now = time_ms();
        raw_lock(&c->rq_lock);
        struct thread **pp = &c->sleepers;
        while (*pp) {
            struct thread *t = *pp;
            if (t->wake_ms <= now) {
                *pp = t->snext;
                t->snext = 0;
                if (t->state == TS_SLEEPING || (t->state == TS_BLOCKED && t->tw)) {
                    if (t->state == TS_BLOCKED) t->timed_out = 1;      /* timed waiter still blocked: timeout */
                    t->state = TS_READY;
                    rq_push(c, t);
                }                                                       /* else: already woken, just unlink */
            } else {
                pp = &t->snext;
            }
        }
        raw_unlock(&c->rq_lock);
    }
    if (c->cur == c->idle) { c->idle_ticks++; schedule(); return; }
    if (c->cur->proc) __atomic_fetch_add(&c->cur->proc->cpu_ticks, 1, __ATOMIC_RELAXED);
    if (--c->cur->slice <= 0) {
        c->cur->slice = SLICE_TICKS;
        schedule();
    }
}

void sleep_ms(uint64_t ms)
{
    if (!ms) { yield(); return; }
    uint64_t fl = irq_save();
    struct cpu *c = cpu_self();
    struct thread *t = c->cur;
    raw_lock(&c->rq_lock);
    t->wake_ms = time_ms() + ms;
    t->state = TS_SLEEPING;
    t->snext = c->sleepers;
    c->sleepers = t;
    raw_unlock(&c->rq_lock);
    schedule();
    irq_restore(fl);
}

void thread_wake(struct thread *t)
{
    struct cpu *home = t->cpu, *me = cpu_self();
    uint64_t fl = irq_save();
    raw_lock(&home->rq_lock);
    int woke = 0;
    if (t->state == TS_BLOCKED) {
        t->state = TS_READY;
        rq_push(home, t);
        woke = 1;
    }
    int home_idle = home->cur == home->idle;
    raw_unlock(&home->rq_lock);
    if (woke && home != me && home_idle) apic_send_ipi(home->apic_id, VEC_IPI_RESCHED);
    irq_restore(fl);
}

/* ---- thread creation -------------------------------------------------------------------- */
static void prepare_stack(struct thread *t, void (*fn)(void *), void *arg)
{
    uint64_t *sp = (uint64_t *)((uint64_t)t->kstack_top - 72);
    sp[0] = 0; sp[1] = 0;                  /* r15 r14 */
    sp[2] = (uint64_t)arg;                 /* r13 */
    sp[3] = (uint64_t)fn;                  /* r12 */
    sp[4] = 0; sp[5] = 0;                  /* rbx rbp */
    sp[6] = (uint64_t)thread_start_asm;    /* ret target */
    t->rsp = (uint64_t)sp;
}

static struct thread *thread_alloc(const char *name, void (*fn)(void *), void *arg, struct proc *pr)
{
    struct thread *t = kzalloc(sizeof *t);
    if (!t) return 0;
    t->kstack_top = kstack_alloc();
    if (!t->kstack_top) { kfree(t); return 0; }
    t->id = __atomic_fetch_add(&next_tid, 1, __ATOMIC_SEQ_CST);
    t->slice = SLICE_TICKS;
    strcpy(t->name, "");
    for (int i = 0; i < 15 && name[i]; i++) { t->name[i] = name[i]; t->name[i + 1] = 0; }
    t->fn = fn; t->arg = arg;
    t->proc = pr;
    if (pr) proc_thread_link(pr, t);
    if (pr) { uint16_t *fcw = (uint16_t *)t->fpu; *fcw = 0x37F; *(uint32_t *)(t->fpu + 24) = 0x1F80; }
    prepare_stack(t, fn, arg);
    return t;
}

struct thread *thread_create(const char *name, void (*fn)(void *), void *arg)
{
    return thread_create_proc(name, fn, arg, 0);
}

struct thread *thread_create_proc(const char *name, void (*fn)(void *), void *arg, struct proc *pr)
{
    struct thread *t = thread_alloc(name, fn, arg, pr);
    if (!t) return 0;
    uint64_t fl = irq_save();
    struct cpu *best = 0;
    for (uint32_t i = 0; i < g_ncpus; i++) {          /* least loaded online CPU */
        struct cpu *c = g_cpus[i];
        if (!c || !c->online) continue;
        uint32_t load = c->rq_len + (c->cur != c->idle);
        if (!best || load < best->rq_len + (best->cur != best->idle)) best = c;
    }
    if (!best) best = cpu_self();
    raw_lock(&best->rq_lock);
    t->cpu = best;
    t->state = TS_READY;
    rq_push(best, t);
    int idle = best->cur == best->idle;
    raw_unlock(&best->rq_lock);
    if (best != cpu_self() && idle) apic_send_ipi(best->apic_id, VEC_IPI_RESCHED);
    irq_restore(fl);
    return t;
}

NTOS_NORETURN void thread_exit(void)
{
    irq_save();
    current()->state = TS_DEAD;
    schedule();
    panic("dead thread %s resumed", current()->name);
}

static void idle_fn(void *arg)
{
    (void)arg;
    for (;;) {
        __asm__ volatile("sti; hlt");
        schedule();                            /* a thread woken by the interrupt that ended the hlt runs now, not at the next timer tick */
    }
}

/* BSP: the running boot context becomes thread "main"; a separate idle thread is made. */
void sched_init_bsp(void)
{
    struct cpu *c = cpu_self();
    struct thread *m = kzalloc(sizeof *m);
    strcpy(m->name, "main");
    m->id = __atomic_fetch_add(&next_tid, 1, __ATOMIC_SEQ_CST);
    m->state = TS_RUNNING; m->on_cpu = 1; m->cpu = c; m->slice = SLICE_TICKS;
    m->kstack_top = 0;                                  /* boot stack, never freed */
    c->cur = m;
    struct thread *idle = thread_alloc("idle0", idle_fn, 0, 0);
    idle->cpu = c;
    c->idle = idle;
    c->online = 1;
    c->cur_cr3 = kernel_as.cr3;
    c->flush_gen = vmm_flush_gen();
    g_ncpus_online = 1;
}

/* AP: this very context (its boot stack) becomes the idle thread. */
void sched_start_cpu_idle(struct cpu *c)
{
    struct thread *idle = kzalloc(sizeof *idle);
    char nm[16];
    ksnprintf(nm, sizeof nm, "idle%u", c->id);
    strcpy(idle->name, nm);
    idle->id = __atomic_fetch_add(&next_tid, 1, __ATOMIC_SEQ_CST);
    idle->state = TS_RUNNING; idle->on_cpu = 1; idle->cpu = c;
    c->idle = idle; c->cur = idle;
    c->cur_cr3 = kernel_as.cr3;
    c->flush_gen = vmm_flush_gen();
    __atomic_store_n(&c->online, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_ncpus_online, 1, __ATOMIC_SEQ_CST);
    for (;;) {
        __asm__ volatile("sti; hlt");
        schedule();                            /* a thread woken by the interrupt that ended the hlt runs now, not at the next timer tick */
    }
}

/* ---- wait queues and mutexes ----------------------------------------------------------------- */
void waitq_wait(struct waitq *wq)
{
    struct thread *t = current();
    t->wnext = 0;
    if (wq->tail) wq->tail->wnext = t; else wq->head = t;
    wq->tail = t;
    t->state = TS_BLOCKED;
    spin_unlock(&wq->lock);
    schedule();
    spin_lock(&wq->lock);
}

void waitq_wake_one(struct waitq *wq)
{
    struct thread *t = wq->head;
    if (!t) return;
    wq->head = t->wnext;
    if (!wq->head) wq->tail = 0;
    t->wnext = 0;
    thread_wake(t);
}

void waitq_wake_all(struct waitq *wq)
{
    while (wq->head) waitq_wake_one(wq);
}

void mutex_lock(struct mutex *m)
{
    spin_lock(&m->wq.lock);
    while (m->owner) waitq_wait(&m->wq);
    m->owner = current();
    spin_unlock(&m->wq.lock);
}

void mutex_unlock(struct mutex *m)
{
    spin_lock(&m->wq.lock);
    m->owner = 0;
    waitq_wake_one(&m->wq);
    spin_unlock(&m->wq.lock);
}

/* ---- deferred work ----------------------------------------------------------------------------- */
struct work { struct work *next; void (*fn)(void *); void *arg; };
static struct waitq wq_work = WAITQ_INIT;
static struct work *work_head, *work_tail;

void work_queue(void (*fn)(void *), void *arg)
{
    struct work *w = kmalloc(sizeof *w);
    if (!w) return;
    w->next = 0; w->fn = fn; w->arg = arg;
    spin_lock(&wq_work.lock);
    if (work_tail) work_tail->next = w; else work_head = w;
    work_tail = w;
    waitq_wake_one(&wq_work);
    spin_unlock(&wq_work.lock);
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        spin_lock(&wq_work.lock);
        while (!work_head) waitq_wait(&wq_work);
        struct work *w = work_head;
        work_head = w->next;
        if (!work_head) work_tail = 0;
        spin_unlock(&wq_work.lock);
        w->fn(w->arg);
        kfree(w);
    }
}

void workq_init(void) { thread_create("kworker", worker, 0); }

/* ---- interruptible timed waits ------------------------------------------------------------------ */
int waitq_wait_timeout(struct waitq *wq, uint64_t ms)
{
    struct thread *t = current();
    struct cpu *c = cpu_self();
    t->wnext = 0;
    if (wq->tail) wq->tail->wnext = t; else wq->head = t;
    wq->tail = t;
    t->timed_out = 0;
    t->tw = 1;
    t->sleep_cpu = 0;
    raw_lock(&c->rq_lock);
    t->state = TS_BLOCKED;
    if (ms) {
        t->wake_ms = time_ms() + ms;
        t->snext = c->sleepers;
        c->sleepers = t;
        t->sleep_cpu = c;
    }
    raw_unlock(&c->rq_lock);
    spin_unlock(&wq->lock);
    schedule();
    spin_lock(&wq->lock);
    if (t->sleep_cpu) {                                   /* still on the sleepers list if a waker got here first */
        struct cpu *sc = t->sleep_cpu;
        raw_lock(&sc->rq_lock);
        for (struct thread **pp = &sc->sleepers; *pp; pp = &(*pp)->snext)
            if (*pp == t) { *pp = t->snext; break; }
        t->snext = 0;
        raw_unlock(&sc->rq_lock);
        t->sleep_cpu = 0;
    }
    for (struct thread **pp = &wq->head, *prev = 0; *pp; prev = *pp, pp = &(*pp)->wnext)     /* leave the wait queue if still on it */
        if (*pp == t) {
            *pp = t->wnext;
            if (wq->tail == t) wq->tail = prev;
            break;
        }
    t->wnext = 0;
    t->tw = 0;
    return t->timed_out;
}

void thread_interrupt(struct thread *t)
{
    uint64_t fl = irq_save();
    struct cpu *home = t->cpu, *me = cpu_self();
    raw_lock(&home->rq_lock);
    int woke = 0;
    if (t->state == TS_BLOCKED && t->tw) {
        t->state = TS_READY;
        rq_push(home, t);
        woke = 1;
    }
    int idle = home->cur == home->idle;
    raw_unlock(&home->rq_lock);
    if (woke && home != me && idle) apic_send_ipi(home->apic_id, VEC_IPI_RESCHED);
    irq_restore(fl);
}
