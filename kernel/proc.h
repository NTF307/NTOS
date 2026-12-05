/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Processes, user threads, syscalls. */
#ifndef NTOS_KERNEL_PROC_H
#define NTOS_KERNEL_PROC_H

#include "vfs.h"

#define NFD          32
#define PATH_LEN     256
#define USER_STACK_PAGES 32            /* 128 KiB main-thread stack, guard page below */
#define USER_MMAP_BASE   0x0000000040000000ull
#define USER_MMAP_LIMIT  0x0000700000000000ull
#define MAX_ARGS     32
#define ARGS_BUF     2048

enum { PS_ALIVE = 1, PS_ZOMBIE };
#define EXIT_SEGV 139                  /* user fault (128 + SIGSEGV) */
#define EXIT_KILL 137                  /* SYS_KILL  (128 + SIGKILL) */

struct proc {
    int pid, ppid;
    struct aspace *as;
    struct file *fd[NFD];
    char cwd[PATH_LEN];
    char name[16];
    volatile int state, exit_code, killed, nthreads;
    uint64_t cpu_ticks;                /* 1 ms timer ticks its threads were running (atomic add from sched_tick) */
    uint64_t mmap_next;
    struct thread *threads;            /* all live threads (under lock) */
    int shell;                         /* owns the desktop window: may use the privileged window calls */
    struct waitq win_wq;               /* window events for any window of this process */
    uint32_t win_seq;
    struct { uint64_t va; uint32_t pages; } fmap[4];   /* SYS_MAP_FILE mappings (frames belong to the ramdisk) */
    ntos_spinlock lock;                /* fd table, cwd, mmap_next */
    struct proc *next;
};

struct kargs {                         /* argv marshalled in kernel memory */
    int argc;
    char *argv[MAX_ARGS + 1];
    char buf[ARGS_BUF];
};

extern struct proc *g_init;
extern volatile int g_user_ok;

/* proc.c */
int  proc_spawn(struct proc *parent, const char *path, const struct kargs *args);   /* pid or -errno */
struct ntos_proc_info;
int  proc_list(struct ntos_proc_info *out, int max);      /* SYS_PROC_LIST, kernel buffer */
int  proc_wait(struct proc *me, int pid, int *status);
int  proc_wait_to(struct proc *me, int pid, int *status, int64_t timeout_ms);
int  proc_spawn_ex(struct proc *parent, const char *path, const struct kargs *args, struct file **over);
int  proc_kill(int pid);
void proc_mark_dead(struct proc *p, int code);       /* first cause wins; threads exit at their next check */
NTOS_NORETURN void proc_thread_exit(void);
void proc_check_killed(void);                        /* exits the calling thread if its process is dying */
int  proc_thread_create(uint64_t fn, uint64_t arg, uint64_t stack_top);
NTOS_NORETURN void proc_user_fault(struct regs *r, const char *what);   /* trap.c: ring-3 exception */
uint64_t proc_va_alloc(struct proc *p, size_t pages);  /* reserves user VA (0 on failure) */
int64_t proc_mmap(struct proc *p, uint64_t hint, size_t len, int prot);
int64_t proc_map_file(struct proc *p, int fd, uint64_t ulen);       /* SYS_MAP_FILE */
void proc_fmap_release(struct proc *p);                              /* process teardown: unmap without freeing */
int  proc_munmap(struct proc *p, uint64_t addr, size_t len);
int64_t proc_map_file(struct proc *p, int fd, uint64_t ulen);       /* SYS_MAP_FILE */
void proc_fmap_release(struct proc *p);                              /* process teardown: unmap, never free the frames */
int  proc_wait_on(struct waitq *wq, uint64_t ms);  /* wq->lock held; interruptible, <= 200 ms per call; 1 = timed out */
int  futex_wait(uint64_t uaddr, uint32_t expected, uint64_t timeout_ms);
int  futex_wake(uint64_t uaddr, int count);
void proc_start_init(int gui);                          /* spawns /sys/bin/init as PID 1 */
int  fd_alloc(struct proc *p, struct file *f);       /* -EMFILE if full; takes the caller's reference */
struct file *fd_get(struct proc *p, int fd);         /* new reference or NULL */
int  fd_close(struct proc *p, int fd);

/* gfxsrv.c */
int  gfx_available(void);
void gfx_early_init(void);                               /* back buffer + first splash frame (after fb_init) */
void gfx_stage(const char *stage, unsigned permille);    /* splash progress */
int64_t gfx_syscall(struct proc *p, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);
void gfx_proc_exit(struct proc *p);                      /* destroy the process's windows, release surface mappings */
int  gfx_range_shared(struct proc *p, uint64_t addr, size_t len);   /* overlaps a window surface mapping */

/* syscall.c */
void syscall_dispatch(struct regs *r);
void kargs_init(struct kargs *a);
int  kargs_add(struct kargs *a, const char *s);

/* misc.c */
uint64_t rtc_unix_time(void);
int time_config(const struct ntos_time_config *set, struct ntos_time_config *get);
int rtc_set(uint64_t utc, int flags);
void random_add_entropy(uint64_t v);

/* uaccess */
#define USER_OK(p, n) ((uint64_t)(p) < NTOS_USER_TOP && (uint64_t)(n) <= NTOS_USER_TOP - (uint64_t)(p))
extern long uaccess_copy(void *dst, const void *src, size_t n);
extern char uaccess_copy_insn[], uaccess_fixup[];
extern NTOS_NORETURN void enter_user(struct regs *r);

#endif
