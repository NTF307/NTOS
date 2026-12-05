/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Processes and user threads: static ELF64 loader, user stacks, spawn/wait/kill,
 * mmap/munmap (with real TLB shootdowns), futexes, ring-3 fault handling.
 *
 * A process owns an address space, an fd table and a cwd. Its threads are
 * ordinary kernel threads (struct thread::proc) that enter ring 3 through the
 * interrupt-return path. When the last thread has been reaped by the scheduler
 * the process is torn down on a work-queue thread and becomes a zombie until
 * its parent waits for it (orphans free themselves). Dying is cooperative: a
 * process marked dead exits each of its threads at the next syscall return,
 * timer interrupt or blocking-loop check. */
#include "proc.h"
#include "brand.h"

struct proc *g_init;
volatile int g_user_ok;
static ntos_spinlock proc_lock = SPINLOCK_INIT;
static struct proc *procs;
static int next_pid = 1;
static struct waitq child_wq = WAITQ_INIT;

uint64_t proc_cr3(struct proc *p) { return p->as->cr3; }

/* ---- address-space helpers --------------------------------------------------------------------- */
static int as_write(struct aspace *as, uint64_t va, const void *src, size_t n)
{
    const uint8_t *s = src;
    while (n) {
        paddr_t pa = vmm_translate(as, va);
        if (!pa) return -NTOS_EFAULT;
        size_t c = PAGE_SIZE - (va & (PAGE_SIZE - 1));
        if (c > n) c = n;
        memcpy(P2V(pa), s, c);
        va += c; s += c; n -= c;
    }
    return 0;
}

static void as_unmap_free(struct aspace *as, uint64_t va, size_t pages)
{
    paddr_t frames[64];
    while (pages) {
        size_t n = 0;
        uint64_t first = va;
        while (pages && n < 64) {
            paddr_t pa = vmm_translate(as, va);
            if (pa && !vmm_unmap(as, va)) frames[n++] = pa & ~(PAGE_SIZE - 1);
            va += PAGE_SIZE;
            pages--;
        }
        if (n) {
            vmm_shootdown(as, first, (size_t)((va - first) / PAGE_SIZE));   /* before the frames can be reused */
            for (size_t i = 0; i < n; i++) pmm_free(frames[i], 1);
        }
    }
}

/* fresh zeroed pages at va.. (page aligned, nothing mapped there) */
static int as_map_new(struct aspace *as, uint64_t va, size_t pages, uint32_t flags)
{
    for (size_t i = 0; i < pages; i++) {
        paddr_t pa = pmm_alloc_zeroed();
        if (!pa || vmm_map(as, va + i * PAGE_SIZE, pa, flags | VM_USER)) {
            if (pa) pmm_free(pa, 1);
            as_unmap_free(as, va, i);
            return -NTOS_ENOMEM;
        }
    }
    return 0;
}

/* ---- ELF ------------------------------------------------------------------------------------------ */
struct elf64_hdr {
    uint8_t ident[16]; uint16_t type, machine; uint32_t version;
    uint64_t entry, phoff, shoff; uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} NTOS_PACKED;
struct elf64_phdr { uint32_t type, flags; uint64_t offset, vaddr, paddr, filesz, memsz, align; } NTOS_PACKED;

static int elf_load(struct aspace *as, const uint8_t *img, size_t size, uint64_t *entry)
{
    const struct elf64_hdr *h = (const void *)img;
    if (size < sizeof *h || memcmp(h->ident, "\x7f" "ELF", 4) || h->ident[4] != 2 || h->ident[5] != 1 ||
        h->type != 2 || h->machine != 62 || h->phentsize != sizeof(struct elf64_phdr) || h->phnum > 16 ||
        h->phoff > size || (uint64_t)h->phnum * sizeof(struct elf64_phdr) > size - h->phoff)
        return -NTOS_EINVAL;
    const struct elf64_phdr *ph = (const void *)(img + h->phoff);
    uint64_t stack_lo = NTOS_USER_TOP - (USER_STACK_PAGES + 1) * PAGE_SIZE;
    int loaded = 0;
    for (int i = 0; i < h->phnum; i++) {
        if (ph[i].type != 1) continue;                           /* PT_LOAD */
        uint64_t va = ph[i].vaddr, end = va + ph[i].memsz;
        if (ph[i].memsz == 0) continue;
        if (va < NTOS_USER_BASE || end < va || end > USER_MMAP_BASE || end > stack_lo || ph[i].filesz > ph[i].memsz ||
            ph[i].offset > size || ph[i].filesz > size - ph[i].offset)
            return -NTOS_EINVAL;
        if ((ph[i].flags & 2) && (ph[i].flags & 1)) return -NTOS_EINVAL;     /* W^X */
        uint64_t p0 = NTOS_ALIGN_DOWN(va, PAGE_SIZE), p1 = NTOS_ALIGN_UP(end, PAGE_SIZE);
        for (uint64_t a = p0; a < p1; a += PAGE_SIZE)
            if (vmm_translate(as, a)) return -NTOS_EINVAL;               /* segments must not share pages */
        uint32_t fl = ((ph[i].flags & 2) ? VM_W : 0) | ((ph[i].flags & 1) ? VM_X : 0);
        int r = as_map_new(as, p0, (size_t)((p1 - p0) / PAGE_SIZE), fl);
        if (r) return r;
        r = as_write(as, va, img + ph[i].offset, ph[i].filesz);
        if (r) return r;
        loaded++;
    }
    if (!loaded || h->entry < NTOS_USER_BASE || h->entry >= USER_MMAP_BASE) return -NTOS_EINVAL;
    *entry = h->entry;
    return 0;
}

/* ---- creation ---------------------------------------------------------------------------------------- */
static void user_entry(void *arg)
{
    struct regs r = *(struct regs *)arg;
    kfree(arg);
    enter_user(&r);
}

static struct regs *uregs_new(uint64_t rip, uint64_t rsp, uint64_t rdi, uint64_t rsi)
{
    struct regs *r = kzalloc(sizeof *r);
    if (!r) return 0;
    r->rip = rip; r->rsp = rsp; r->rdi = rdi; r->rsi = rsi;
    r->cs = SEL_USER_CS; r->ss = SEL_USER_SS; r->rflags = 0x202;
    return r;
}

/* argv/argc on the new stack; returns the initial rsp (ABI: rsp % 16 == 8, a zero return address on top) */
static int build_stack(struct aspace *as, const struct kargs *a, uint64_t *rsp_out, uint64_t *argv_out)
{
    uint64_t top = NTOS_USER_TOP;
    uint64_t strs[MAX_ARGS + 1];
    for (int i = a->argc - 1; i >= 0; i--) {
        size_t l = strlen(a->argv[i]) + 1;
        top -= l;
        strs[i] = top;
        int r = as_write(as, top, a->argv[i], l);
        if (r) return r;
    }
    top &= ~15ull;
    uint64_t arr = top - (uint64_t)(a->argc + 1) * 8;
    arr &= ~15ull;
    strs[a->argc] = 0;
    int r = as_write(as, arr, strs, (size_t)(a->argc + 1) * 8);
    if (r) return r;
    uint64_t sp = arr - 8, zero = 0;
    r = as_write(as, sp, &zero, 8);
    if (r) return r;
    *rsp_out = sp;
    *argv_out = arr;
    return 0;
}

static void list_remove_locked(struct proc *p)
{
    for (struct proc **pp = &procs; *pp; pp = &(*pp)->next)
        if (*pp == p) { *pp = p->next; return; }
}

static void proc_free_resources(struct proc *p)
{
    for (int i = 0; i < NFD; i++)
        if (p->fd[i]) { file_unref(p->fd[i]); p->fd[i] = 0; }
    if (p->as) { vmm_destroy_user_as(p->as); p->as = 0; }
}

int proc_spawn(struct proc *parent, const char *path, const struct kargs *args)
{
    return proc_spawn_ex(parent, path, args, 0);
}

/* over[i] (i < 3, may be NULL) replaces the child's fd i; each non-NULL entry is consumed (set to NULL) once
 * the child owns it, so the caller releases whatever is left after a failure. */
int proc_spawn_ex(struct proc *parent, const char *path, const struct kargs *args, struct file **over)
{
    size_t size;
    const char *cwd = parent ? parent->cwd : "/";
    uint8_t *img = vfs_read_all(cwd, path, &size);
    if (!img) return -NTOS_ENOENT;
    struct proc *p = kzalloc(sizeof *p);
    int r = -NTOS_ENOMEM;
    uint64_t entry = 0, rsp = 0, argv = 0;
    struct regs *ur = 0;
    if (!p) goto fail;
    p->as = vmm_create_user_as();
    if (!p->as) goto fail;
    r = elf_load(p->as, img, size, &entry);
    if (r) goto fail;
    kfree(img);
    img = 0;
    uint64_t stack_lo = NTOS_USER_TOP - USER_STACK_PAGES * PAGE_SIZE;
    r = as_map_new(p->as, stack_lo, USER_STACK_PAGES, VM_W);
    if (r) goto fail;
    r = build_stack(p->as, args, &rsp, &argv);
    if (r) goto fail;

    p->mmap_next = USER_MMAP_BASE;
    p->lock = (ntos_spinlock)SPINLOCK_INIT;
    if (parent) {
        spin_lock(&parent->lock);
        strcpy(p->cwd, parent->cwd);
        for (int i = 0; i < 3; i++)
            if (parent->fd[i]) { p->fd[i] = parent->fd[i]; file_ref(p->fd[i]); }
        spin_unlock(&parent->lock);
    } else {
        strcpy(p->cwd, "/");
        for (int i = 0; i < 3; i++) {
            struct file *f;
            if (vfs_open("/", "/dev/console", NTOS_O_READ | NTOS_O_WRITE, &f) == 0) p->fd[i] = f;
        }
    }
    if (over)
        for (int i = 0; i < 3; i++)
            if (over[i]) {
                if (p->fd[i]) file_unref(p->fd[i]);
                p->fd[i] = over[i];
                over[i] = 0;
            }
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    for (int i = 0; i < 15 && base[i]; i++) p->name[i] = base[i];
    {   char canon[PATH_LEN];                                    /* only the read-only /sys/bin/desktop is the shell */
        if (vfs_canon(cwd, path, canon, sizeof canon) == 0 && !strcmp(canon, "/sys/bin/desktop")) p->shell = 1;
    }
    p->state = PS_ALIVE;
    p->ppid = parent ? parent->pid : 0;
    p->nthreads = 1;
    ur = uregs_new(entry, rsp, (uint64_t)args->argc, argv);
    if (!ur) { r = -NTOS_ENOMEM; goto fail; }
    spin_lock(&proc_lock);
    p->pid = next_pid++;
    p->next = procs;
    procs = p;
    spin_unlock(&proc_lock);
    if (!parent && !g_init) g_init = p;
    if (!thread_create_proc(p->name, user_entry, ur, p)) {
        kfree(ur);
        proc_mark_dead(p, EXIT_KILL);
        proc_thread_reaped(p);                  /* tears it down; the caller just sees the error */
        return -NTOS_ENOMEM;
    }
    return p->pid;

fail:
    kfree(img);
    if (p) { proc_free_resources(p); kfree(p); }
    return r;
}

/* ---- death -------------------------------------------------------------------------------------------- */
void proc_thread_link(struct proc *p, struct thread *t)
{
    spin_lock(&p->lock);
    t->pnext = p->threads;
    p->threads = t;
    spin_unlock(&p->lock);
}

void proc_thread_unlink(struct thread *t)
{
    struct proc *p = t->proc;
    spin_lock(&p->lock);
    for (struct thread **pp = &p->threads; *pp; pp = &(*pp)->pnext)
        if (*pp == t) { *pp = t->pnext; break; }
    spin_unlock(&p->lock);
}

void proc_mark_dead(struct proc *p, int code)
{
    if (!__atomic_exchange_n(&p->killed, 1, __ATOMIC_SEQ_CST)) p->exit_code = code;
    spin_lock(&p->lock);                            /* kick every thread out of an interruptible wait */
    for (struct thread *t = p->threads; t; t = t->pnext) thread_interrupt(t);
    spin_unlock(&p->lock);
}

/* Blocks on wq (lock held) until woken, interrupted (kill) or the timeout. The slice is capped so that a
 * kill that races with going to sleep is noticed within 200 ms. */
int proc_wait_on(struct waitq *wq, uint64_t ms)
{
    if (!ms || ms > 200) ms = 200;
    return waitq_wait_timeout(wq, ms);
}

NTOS_NORETURN void proc_thread_exit(void) { thread_exit(); }

void proc_check_killed(void)
{
    struct proc *p = current()->proc;
    if (p && p->killed) thread_exit();
}

static void proc_teardown(void *arg)
{
    struct proc *p = arg;
    proc_fmap_release(p);
    gfx_proc_exit(p);                                            /* before the address space goes: surfaces are not ours to free */
    proc_free_resources(p);
    spin_lock(&proc_lock);
    for (struct proc *q = procs, *n; q; q = n) {                 /* children: reap zombies, orphan the rest */
        n = q->next;
        if (q->ppid != p->pid) continue;
        if (q->state == PS_ZOMBIE) { list_remove_locked(q); kfree(q); }
        else q->ppid = 0;
    }
    int orphan = p->ppid == 0;
    if (orphan) { list_remove_locked(p); kfree(p); }
    else p->state = PS_ZOMBIE;
    spin_unlock(&proc_lock);
    spin_lock(&child_wq.lock);                                   /* wake a parent blocked in proc_wait */
    waitq_wake_all(&child_wq);
    spin_unlock(&child_wq.lock);
}

/* scheduler, after a user thread's stack was freed (IRQs off, no scheduler lock held) */
void proc_thread_reaped(struct proc *p)
{
    if (__atomic_sub_fetch(&p->nthreads, 1, __ATOMIC_SEQ_CST) == 0) {
        if (p == g_init) kprintf("NTOS: init exited with status %d\n", p->exit_code);
        work_queue(proc_teardown, p);
    }
}

int proc_wait(struct proc *me, int pid, int *status) { return proc_wait_to(me, pid, status, -1); }

/* timeout_ms < 0: forever; returns 0 if it expires with the child still running */
int proc_wait_to(struct proc *me, int pid, int *status, int64_t timeout_ms)
{
    uint64_t t0 = time_ms();
    spin_lock(&child_wq.lock);
    for (;;) {
        int have_child = 0;
        spin_lock(&proc_lock);
        for (struct proc *q = procs; q; q = q->next) {
            if (q->ppid != me->pid || (pid > 0 && q->pid != pid)) continue;
            have_child = 1;
            if (q->state == PS_ZOMBIE) {
                int id = q->pid;
                *status = q->exit_code;
                list_remove_locked(q);
                spin_unlock(&proc_lock);
                spin_unlock(&child_wq.lock);
                kfree(q);
                return id;
            }
        }
        spin_unlock(&proc_lock);
        if (!have_child) { spin_unlock(&child_wq.lock); return -NTOS_ENOENT; }
        if (me->killed) { spin_unlock(&child_wq.lock); return -NTOS_EAGAIN; }
        uint64_t left = 0;
        if (timeout_ms >= 0) {
            uint64_t el = time_ms() - t0;
            if (el >= (uint64_t)timeout_ms) { spin_unlock(&child_wq.lock); return 0; }
            left = (uint64_t)timeout_ms - el;
        }
        proc_wait_on(&child_wq, left);
    }
}

/* SYS_PROC_LIST: idle time first, then every process (kernel copy; the caller copies it out) */
int proc_list(struct ntos_proc_info *out, int max)
{
    if (max < 1) return 0;
    memset(out, 0, (size_t)max * sizeof *out);
    uint64_t idle = 0;
    for (uint32_t i = 0; i < g_ncpus; i++) if (g_cpus[i]) idle += g_cpus[i]->idle_ticks;
    out[0].cpu_ms = idle; out[0].threads = g_ncpus_online;
    memcpy(out[0].name, "idle", 5);
    int n = 1;
    spin_lock(&proc_lock);
    for (struct proc *q = procs; q && n < max; q = q->next, n++) {
        struct ntos_proc_info *o = &out[n];
        o->pid = q->pid; o->ppid = q->ppid; o->threads = (uint32_t)q->nthreads;
        o->flags = (q->shell ? NTOS_PROC_DESKTOP : 0) | (q->state != PS_ALIVE || q->killed ? NTOS_PROC_EXITING : 0) |
                   (q == g_init ? NTOS_PROC_INIT : 0);
        o->cpu_ms = __atomic_load_n(&q->cpu_ticks, __ATOMIC_RELAXED);
        o->mem_bytes = q->as ? __atomic_load_n(&q->as->pages, __ATOMIC_RELAXED) * PAGE_SIZE : 0;
        memcpy(o->name, q->name, sizeof o->name - 1);
    }
    spin_unlock(&proc_lock);
    return n;
}

int proc_kill(int pid)
{
    int r = -NTOS_ENOENT;
    spin_lock(&proc_lock);
    for (struct proc *q = procs; q; q = q->next)
        if (q->pid == pid && q->state == PS_ALIVE) {
            if (q == g_init) r = -NTOS_EPERM;
            else { proc_mark_dead(q, EXIT_KILL); r = 0; }
            break;
        }
    spin_unlock(&proc_lock);
    return r;
}

void proc_user_fault(struct regs *r, const char *what)
{
    struct proc *p = current()->proc;
    if (p->killed) thread_exit();                         /* sibling thread already reported the death */
    kprintf("NTOS: user fault: pid %d (%s): %s at rip=%016llx cr2=%016llx err=%llx rsp=%016llx - process killed\n", p->pid,
            p->name, what, (unsigned long long)r->rip, (unsigned long long)read_cr2(), (unsigned long long)r->error,
            (unsigned long long)r->rsp);
    proc_mark_dead(p, EXIT_SEGV);
    thread_exit();
}

/* ---- threads --------------------------------------------------------------------------------------------- */
int proc_thread_create(uint64_t fn, uint64_t arg, uint64_t stack_top)
{
    struct proc *p = current()->proc;
    if (!fn || fn < NTOS_USER_BASE || fn >= NTOS_USER_TOP || stack_top < PAGE_SIZE * 4 || stack_top > NTOS_USER_TOP)
        return -NTOS_EINVAL;
    uint64_t sp = (stack_top & ~15ull) - 8, zero = 0;
    if (copy_to_user((void *)sp, &zero, 8)) return -NTOS_EFAULT;      /* return address: a thread must SYS_THREAD_EXIT */
    struct regs *ur = uregs_new(fn, sp, arg, 0);
    if (!ur) return -NTOS_ENOMEM;
    __atomic_add_fetch(&p->nthreads, 1, __ATOMIC_SEQ_CST);
    struct thread *t = thread_create_proc(p->name, user_entry, ur, p);
    if (!t) {
        kfree(ur);
        __atomic_sub_fetch(&p->nthreads, 1, __ATOMIC_SEQ_CST);
        return -NTOS_ENOMEM;
    }
    return t->id;
}

/* ---- mmap -------------------------------------------------------------------------------------------------- */
uint64_t proc_va_alloc(struct proc *p, size_t pages)
{
    uint64_t va = 0;
    spin_lock(&p->lock);
    if (p->mmap_next + pages * PAGE_SIZE <= USER_MMAP_LIMIT) {
        va = p->mmap_next;
        p->mmap_next = va + pages * PAGE_SIZE + PAGE_SIZE;           /* guard gap */
    }
    spin_unlock(&p->lock);
    return va;
}

int64_t proc_mmap(struct proc *p, uint64_t hint, size_t len, int prot)
{
    if (!len || len > (1ull << 32)) return -NTOS_EINVAL;
    if ((prot & NTOS_PROT_WRITE) && (prot & NTOS_PROT_EXEC)) return -NTOS_EINVAL;     /* W^X */
    size_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    uint32_t fl = ((prot & NTOS_PROT_WRITE) ? VM_W : 0) | ((prot & NTOS_PROT_EXEC) ? VM_X : 0);
    uint64_t va = 0;
    if (hint && !(hint & (PAGE_SIZE - 1)) && hint >= USER_MMAP_BASE && hint + pages * PAGE_SIZE <= USER_MMAP_LIMIT) {
        int free_ = 1;
        for (size_t i = 0; i < pages && free_; i++) if (vmm_translate(p->as, hint + i * PAGE_SIZE)) free_ = 0;
        if (free_) va = hint;
    }
    if (!va) {
        spin_lock(&p->lock);
        va = p->mmap_next;
        if (va + pages * PAGE_SIZE <= USER_MMAP_LIMIT) p->mmap_next = va + pages * PAGE_SIZE + PAGE_SIZE;   /* guard gap */
        else va = 0;
        spin_unlock(&p->lock);
        if (!va) return -NTOS_ENOMEM;
    }
    int r = as_map_new(p->as, va, pages, fl);
    return r ? r : (int64_t)va;
}

/* ---- SYS_MAP_FILE: read-only, zero-copy view of a /sys file (the ramdisk's own frames) ---------------------------- */
int64_t proc_map_file(struct proc *p, int fd, uint64_t ulen)
{
    struct file *f = fd_get(p, fd);
    if (!f) return -NTOS_EBADF;
    size_t size = 0;
    const uint8_t *rom = vfs_rom_data(f, &size);
    file_unref(f);                                                    /* the ramdisk outlives every file object */
    if (!rom || !size) return -NTOS_EINVAL;
    paddr_t phys = V2P(rom);
    size_t off = phys & (PAGE_SIZE - 1), pages = (off + size + PAGE_SIZE - 1) / PAGE_SIZE;
    int slot = -1;
    spin_lock(&p->lock);
    for (int i = 0; i < 4; i++) if (!p->fmap[i].va) { slot = i; p->fmap[i].va = 1; break; }   /* reserve */
    spin_unlock(&p->lock);
    if (slot < 0) return -NTOS_EMFILE;
    uint64_t va = proc_va_alloc(p, pages);
    int r = va ? 0 : -NTOS_ENOMEM;
    size_t done = 0;
    for (; r == 0 && done < pages; done++)
        if (vmm_map(p->as, va + done * PAGE_SIZE, (phys & ~(uint64_t)(PAGE_SIZE - 1)) + done * PAGE_SIZE, VM_USER)) r = -NTOS_ENOMEM;   /* no W, no X */
    if (r == 0 && ulen && copy_to_user((void *)ulen, &(uint64_t){ size }, 8)) r = -NTOS_EFAULT;
    spin_lock(&p->lock);
    if (r == 0) { p->fmap[slot].va = va; p->fmap[slot].pages = (uint32_t)pages; }
    else p->fmap[slot].va = 0;
    spin_unlock(&p->lock);
    if (r) {
        for (size_t i = 0; i < done; i++) vmm_unmap(p->as, va + i * PAGE_SIZE);
        if (done) vmm_shootdown(p->as, va, done);
        return r;
    }
    return (int64_t)(va + off);
}

static int fmap_hit(struct proc *p, uint64_t addr, size_t len, int unmap)
{
    int hit = 0;
    for (int i = 0; i < 4; i++) {
        uint64_t va;
        uint32_t pages;
        spin_lock(&p->lock);
        va = p->fmap[i].va; pages = p->fmap[i].pages;
        spin_unlock(&p->lock);
        if (va <= 1 || !(addr < va + (uint64_t)pages * PAGE_SIZE && addr + len > va)) continue;
        hit = 1;
        if (unmap) {
            spin_lock(&p->lock);
            p->fmap[i].va = 0;
            spin_unlock(&p->lock);
            for (uint32_t k = 0; k < pages; k++) vmm_unmap(p->as, va + (uint64_t)k * PAGE_SIZE);
            vmm_shootdown(p->as, va, pages);
        }
    }
    return hit;
}

void proc_fmap_release(struct proc *p)
{
    for (int i = 0; i < 4; i++)
        if (p->fmap[i].va > 1) {
            for (uint32_t k = 0; k < p->fmap[i].pages; k++) vmm_unmap(p->as, p->fmap[i].va + (uint64_t)k * PAGE_SIZE);
            p->fmap[i].va = 0;
        }
}

int proc_munmap(struct proc *p, uint64_t addr, size_t len)
{
    if ((addr & (PAGE_SIZE - 1)) || !len || addr < USER_MMAP_BASE || !USER_OK(addr, len)) return -NTOS_EINVAL;
    if (gfx_range_shared(p, addr, len)) return -NTOS_EINVAL;         /* window surfaces belong to the compositor */
    if (fmap_hit(p, addr, len, 0)) {                                  /* a file mapping goes away whole, or not at all */
        for (int i = 0; i < 4; i++)
            if ((p->fmap[i].va & ~(uint64_t)(PAGE_SIZE - 1)) == addr && p->fmap[i].va > 1 && len >= (uint64_t)p->fmap[i].pages * PAGE_SIZE)
                return fmap_hit(p, addr, len, 1) ? 0 : -NTOS_EINVAL;
        return -NTOS_EINVAL;
    }
    as_unmap_free(p->as, addr, (len + PAGE_SIZE - 1) / PAGE_SIZE);
    return 0;
}

/* ---- futex: waiters are matched on (process, address); each waiter sleeps on its own wait queue ---------------------- */
struct fwait { struct fwait *next; struct proc *p; uint64_t addr; volatile int woken; struct waitq wq; };
static struct fwait *fwaiters;
static ntos_spinlock futex_lock = SPINLOCK_INIT;

int futex_wait(uint64_t uaddr, uint32_t expected, uint64_t timeout_ms)
{
    struct proc *p = current()->proc;
    uint32_t cur;
    struct fwait w = { 0, p, uaddr, 0, WAITQ_INIT };
    if ((uaddr & 3) || !USER_OK(uaddr, 4)) return -NTOS_EFAULT;
    spin_lock(&futex_lock);
    if (copy_from_user(&cur, (const void *)uaddr, 4)) { spin_unlock(&futex_lock); return -NTOS_EFAULT; }
    if (cur != expected) { spin_unlock(&futex_lock); return -NTOS_EAGAIN; }
    struct fwait **pp = &fwaiters;
    while (*pp) pp = &(*pp)->next;
    *pp = &w;
    spin_unlock(&futex_lock);
    uint64_t end = timeout_ms ? time_ms() + timeout_ms : 0;
    int r = 0;
    spin_lock(&w.wq.lock);
    while (!w.woken) {
        if (p->killed) { r = -NTOS_EAGAIN; break; }
        uint64_t left = 0;
        if (end) {
            uint64_t now = time_ms();
            if (now >= end) { r = -NTOS_ETIMEDOUT; break; }
            left = end - now;
        }
        proc_wait_on(&w.wq, left);
    }
    spin_unlock(&w.wq.lock);
    if (!w.woken) {                                   /* leaving without a wake-up: drop out of the list */
        spin_lock(&futex_lock);                       /* (a waker holds futex_lock for its whole wake, so w is safe) */
        if (!w.woken) {
            for (pp = &fwaiters; *pp; pp = &(*pp)->next)
                if (*pp == &w) { *pp = w.next; break; }
        }
        spin_unlock(&futex_lock);
    }
    return w.woken ? 0 : r;
}

int futex_wake(uint64_t uaddr, int count)
{
    struct proc *p = current()->proc;
    int n = 0;
    spin_lock(&futex_lock);
    for (struct fwait **pp = &fwaiters; *pp && n < count;) {
        struct fwait *w = *pp;
        if (w->p == p && w->addr == uaddr) {
            *pp = w->next;
            spin_lock(&w->wq.lock);
            w->woken = 1;
            waitq_wake_all(&w->wq);
            spin_unlock(&w->wq.lock);
            n++;
        } else {
            pp = &w->next;
        }
    }
    spin_unlock(&futex_lock);
    return n;
}

/* ---- fd table -------------------------------------------------------------------------------------------------- */
int fd_alloc(struct proc *p, struct file *f)
{
    spin_lock(&p->lock);
    for (int i = 0; i < NFD; i++)
        if (!p->fd[i]) { p->fd[i] = f; spin_unlock(&p->lock); return i; }
    spin_unlock(&p->lock);
    return -NTOS_EMFILE;
}

struct file *fd_get(struct proc *p, int fd)
{
    if (fd < 0 || fd >= NFD) return 0;
    spin_lock(&p->lock);
    struct file *f = p->fd[fd];
    if (f) file_ref(f);
    spin_unlock(&p->lock);
    return f;
}

int fd_close(struct proc *p, int fd)
{
    if (fd < 0 || fd >= NFD) return -NTOS_EBADF;
    spin_lock(&p->lock);
    struct file *f = p->fd[fd];
    p->fd[fd] = 0;
    spin_unlock(&p->lock);
    if (!f) return -NTOS_EBADF;
    file_unref(f);
    return 0;
}

/* ---- init ---------------------------------------------------------------------------------------------------------- */
void proc_start_init(int gui)
{
    struct kargs a;
    kargs_init(&a);
    kargs_add(&a, "/sys/bin/init");
    kargs_add(&a, gui ? "--gui" : "--text");
    {   const char *t = cmdline_get("theme");
        if (t && !strncmp(t, "dark", 4)) kargs_add(&a, "--dark");
    }
    {   const char *u = cmdline_get("nettest");            /* nettest=URL: init fetches it once the desktop/shell is up (qemutest) */
        char arg[160] = "--nettest=";
        size_t k = strlen(arg);
        while (u && *u && *u != ' ' && k < sizeof arg - 1) arg[k++] = *u++;
        arg[k] = 0;
        if (k > 10) kargs_add(&a, arg);
    }
    {   const char *u = cmdline_get("playtest");          /* playtest=HZ: init plays a tone of that frequency (qemutest) */
        char arg[32] = "--playtest=";
        size_t k = strlen(arg);
        while (u && *u && *u != ' ' && k < sizeof arg - 1) arg[k++] = *u++;
        arg[k] = 0;
        if (k > 11) kargs_add(&a, arg);
    }
    {   const char *u = cmdline_get("claudegui");         /* claudegui=BASE_URL: init opens the Claude window against a mock server (qemutest) */
        char arg[160] = "--claudegui=";
        size_t k = strlen(arg);
        while (u && *u && *u != ' ' && k < sizeof arg - 1) arg[k++] = *u++;
        arg[k] = 0;
        if (k > 12) kargs_add(&a, arg);
    }
    {   const char *u = cmdline_get("browsertest");       /* browsertest=URL: init opens the browser on that page (qemutest) */
        char arg[200] = "--browsertest=";
        size_t k = strlen(arg);
        while (u && *u && *u != ' ' && k < sizeof arg - 1) arg[k++] = *u++;
        arg[k] = 0;
        if (k > 14) kargs_add(&a, arg);
    }
    {   const char *u = cmdline_get("powertest");         /* powertest=off|restart: the desktop shuts down by its normal path once it is up (qemutest, vmwaretest) */
        char arg[32] = "--powertest=";
        size_t k = strlen(arg);
        while (u && *u && *u != ' ' && k < sizeof arg - 1) arg[k++] = *u++;
        arg[k] = 0;
        if (k > 12) kargs_add(&a, arg);
    }
    {   const char *u = cmdline_get("mode");              /* mode=WxH: the desktop switches to it live once it is up (qemutest) */
        char arg[24] = "--mode=";
        size_t k = strlen(arg);
        while (u && *u && *u != ' ' && k < sizeof arg - 1) arg[k++] = *u++;
        arg[k] = 0;
        if (k > 7) kargs_add(&a, arg);
    }
    {   const char *u = cmdline_get("claudetest");        /* claudetest=BASE_URL: init runs a one-shot claude against a mock server (qemutest) */
        char arg[160] = "--claudetest=";
        size_t k = strlen(arg);
        while (u && *u && *u != ' ' && k < sizeof arg - 1) arg[k++] = *u++;
        arg[k] = 0;
        if (k > 13) kargs_add(&a, arg);
    }
    int r = proc_spawn(0, "/sys/bin/init", &a);
    if (r < 0) kprintf("NTOS: cannot start /sys/bin/init (error %d)\n", r);
}
