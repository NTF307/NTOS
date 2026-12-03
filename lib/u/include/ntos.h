/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS user runtime: system call wrappers. All return >= 0 on success or -NTOS_Exxx. */
#ifndef NTOS_U_NTOS_H
#define NTOS_U_NTOS_H

#include <ntos/types.h>
#include <ntos/syscall.h>

long sys_call6(long nr, long a, long b, long c, long d, long e, long f);

NTOS_NORETURN void sys_exit(int code);
int  sys_spawn(const char *path, const char *const *argv);
int  sys_wait(int pid, int *status);
int  sys_getpid(void);
void sys_yield(void);
void sys_sleep_ms(uint64_t ms);
int  sys_thread_create(void (*fn)(void *), void *arg, void *stack_top);
NTOS_NORETURN void sys_thread_exit(void);
int  sys_futex_wait(volatile uint32_t *addr, uint32_t expected, uint64_t timeout_ms);
int  sys_futex_wake(volatile uint32_t *addr, int count);
int  sys_kill(int pid);

void *sys_mmap(void *hint, size_t len, int prot);       /* NULL on failure */
int  sys_munmap(void *addr, size_t len);

int  sys_open(const char *path, int flags);
int  sys_close(int fd);
long sys_read(int fd, void *buf, size_t n);
long sys_write(int fd, const void *buf, size_t n);
long sys_seek(int fd, int64_t off, int whence);
int  sys_stat(const char *path, struct ntos_stat *st);
int  sys_readdir(int fd, struct ntos_dirent *ents, size_t max);
int  sys_mkdir(const char *path);
int  sys_unlink(const char *path);
int  sys_rename(const char *from, const char *to);
int  sys_chdir(const char *path);
int  sys_getcwd(char *buf, size_t n);

uint64_t sys_time_ms(void);
uint64_t sys_rtc_time(void);
void sys_debug_log(const char *s);
int  sys_sysinfo(struct ntos_sysinfo *si);
int  sys_random(void *buf, size_t n);

/* threads: start fn(arg) on a new stack (mmap'd, never freed); returns tid or -errno */
int  thread_start(void (*fn)(void *), void *arg, size_t stack_size);

/* futex mutex */
typedef struct { volatile uint32_t v; } ntos_mutex;      /* zero-initialised = unlocked */
void ntos_mutex_lock(ntos_mutex *m);
void ntos_mutex_unlock(ntos_mutex *m);

#endif
