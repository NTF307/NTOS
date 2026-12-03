/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* System call dispatch (ABI: include/ntos/syscall.h). GUI, network and audio
 * calls return -NTOS_ENOSYS until those subsystems exist. */
#include "proc.h"

void kargs_init(struct kargs *a) { a->argc = 0; a->argv[0] = 0; a->buf[0] = 0; }

int kargs_add(struct kargs *a, const char *s)
{
    size_t used = 0;
    for (int i = 0; i < a->argc; i++) used += strlen(a->argv[i]) + 1;
    size_t l = strlen(s) + 1;
    if (a->argc >= MAX_ARGS || used + l > ARGS_BUF) return -NTOS_EINVAL;
    char *d = a->buf + used;
    memcpy(d, s, l);
    a->argv[a->argc++] = d;
    a->argv[a->argc] = 0;
    return 0;
}

static int user_path(const char *u, char *k)
{
    int n = strncpy_from_user(k, u, PATH_LEN);
    return n < 0 ? n : (n == 0 ? -NTOS_ENOENT : 0);
}

static int64_t sys_spawn(struct proc *p, uint64_t upath, uint64_t uargv)
{
    char path[PATH_LEN];
    int r = user_path((const char *)upath, path);
    if (r) return r;
    struct kargs *a = kmalloc(sizeof *a);
    if (!a) return -NTOS_ENOMEM;
    kargs_init(a);
    for (int i = 0; uargv; i++) {
        uint64_t sp;
        if (i >= MAX_ARGS) { r = -NTOS_EINVAL; break; }
        r = copy_from_user(&sp, (const uint64_t *)uargv + i, 8);
        if (r || !sp) break;
        char s[PATH_LEN];
        r = strncpy_from_user(s, (const char *)sp, sizeof s);
        if (r < 0) break;
        r = kargs_add(a, s);
        if (r) break;
    }
    if (r >= 0 || r == 0) {
        if (!a->argc) kargs_add(a, path);
        r = proc_spawn(p, path, a);
    }
    kfree(a);
    return r;
}

static int64_t sys_open(struct proc *p, uint64_t upath, int flags)
{
    char path[PATH_LEN];
    struct file *f;
    int r = user_path((const char *)upath, path);
    if (r) return r;
    spin_lock(&p->lock);
    char cwd[PATH_LEN];
    strcpy(cwd, p->cwd);
    spin_unlock(&p->lock);
    r = vfs_open(cwd, path, flags, &f);
    if (r) return r;
    int fd = fd_alloc(p, f);
    if (fd < 0) file_unref(f);
    return fd;
}

static int64_t sys_io(struct proc *p, int fd, uint64_t ubuf, size_t n, int write)
{
    if (!USER_OK(ubuf, n)) return -NTOS_EFAULT;
    struct file *f = fd_get(p, fd);
    if (!f) return -NTOS_EBADF;
    ssize_t r = write ? file_write(f, (const void *)ubuf, n, 1) : file_read(f, (void *)ubuf, n, 1);
    file_unref(f);
    return r;
}

static int64_t sys_readdir(struct proc *p, int fd, uint64_t uents, size_t max)
{
    struct file *f = fd_get(p, fd);
    if (!f) return -NTOS_EBADF;
    int total = 0;
    int64_t r = 0;
    while ((size_t)total < max) {
        struct ntos_dirent ents[8];
        size_t want = max - (size_t)total < 8 ? max - (size_t)total : 8;
        int n = file_readdir(f, ents, want);
        if (n <= 0) { r = n; break; }
        if (copy_to_user((struct ntos_dirent *)uents + total, ents, (size_t)n * sizeof ents[0])) { r = -NTOS_EFAULT; break; }
        total += n;
    }
    file_unref(f);
    return r < 0 ? r : total;
}

static int64_t sys_path1(struct proc *p, uint64_t upath, int op, uint64_t uout)
{
    char path[PATH_LEN], cwd[PATH_LEN];
    int r = user_path((const char *)upath, path);
    if (r) return r;
    spin_lock(&p->lock);
    strcpy(cwd, p->cwd);
    spin_unlock(&p->lock);
    switch (op) {
    case SYS_STAT: {
        struct ntos_stat st;
        r = vfs_stat(cwd, path, &st);
        return r ? r : copy_to_user((void *)uout, &st, sizeof st);
    }
    case SYS_MKDIR: return vfs_mkdir(cwd, path);
    case SYS_STATFS: {
        struct ntos_statfs sf;
        r = vfs_statfs(cwd, path, &sf);
        return r ? r : copy_to_user((void *)uout, &sf, sizeof sf);
    }
    case SYS_UNLINK: return vfs_unlink(cwd, path);
    case SYS_CHDIR: {
        char abs[PATH_LEN];
        r = vfs_canon(cwd, path, abs, sizeof abs);
        if (r) return r;
        struct ntos_stat st;
        r = vfs_stat("/", abs, &st);
        if (r) return r;
        if (!(st.mode & NTOS_S_DIR)) return -NTOS_ENOTDIR;
        spin_lock(&p->lock);
        strcpy(p->cwd, abs);
        spin_unlock(&p->lock);
        return 0;
    }
    }
    return -NTOS_EINVAL;
}

static int64_t sys_rename(struct proc *p, uint64_t ufrom, uint64_t uto)
{
    char a[PATH_LEN], b[PATH_LEN], cwd[PATH_LEN];
    int r = user_path((const char *)ufrom, a);
    if (!r) r = user_path((const char *)uto, b);
    if (r) return r;
    spin_lock(&p->lock);
    strcpy(cwd, p->cwd);
    spin_unlock(&p->lock);
    return vfs_rename(cwd, a, b);
}

static int64_t sys_ramdrive(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2)
{
    if (nr == SYS_RAMDRIVE_LIST) {
        int max = (int)a1, n = 0;
        if (max < 0) return -NTOS_EINVAL;
        struct ntos_statfs sf;
        for (; n < max && vfs_drive_get(n, &sf) == 0; n++)
            if (copy_to_user((struct ntos_statfs *)a0 + n, &sf, sizeof sf)) return -NTOS_EFAULT;
        return n;
    }
    char name[24];
    int r = strncpy_from_user(name, (const char *)a0, sizeof name);
    if (r < 0) return r;
    return nr == SYS_RAMDRIVE_CREATE ? vfs_ramdrive_create(name, a1, (uint32_t)a2) : vfs_ramdrive_destroy(name);
}

static void sleep_killable(struct proc *p, uint64_t ms)
{
    struct waitq wq = WAITQ_INIT;
    uint64_t end = time_ms() + ms;
    spin_lock(&wq.lock);
    while (!p->killed) {
        uint64_t now = time_ms();
        if (now >= end) break;
        proc_wait_on(&wq, end - now);
    }
    spin_unlock(&wq.lock);
}

static int64_t sys_sysinfo(uint64_t uout)
{
    struct ntos_sysinfo si;
    memset(&si, 0, sizeof si);
    si.total_ram = pmm_total_pages() * PAGE_SIZE;
    si.free_ram = pmm_free_pages() * PAGE_SIZE;
    si.cpu_count = g_ncpus_online;
    si.uptime_ms = time_ms();
    strcpy(si.version, "NTOS 0.3");
    return copy_to_user((void *)uout, &si, sizeof si);
}

static int64_t sys_random(uint64_t ubuf, size_t n)
{
    if (!USER_OK(ubuf, n)) return -NTOS_EFAULT;
    uint8_t tmp[256];
    for (size_t done = 0; done < n;) {
        size_t c = n - done < sizeof tmp ? n - done : sizeof tmp;
        random_bytes(tmp, c);
        if (copy_to_user((uint8_t *)ubuf + done, tmp, c)) return -NTOS_EFAULT;
        done += c;
    }
    return (int64_t)n;
}

static int64_t sys_debug_log(uint64_t ubuf, size_t n)
{
    char s[512];
    if (n > sizeof s - 1) n = sizeof s - 1;
    if (copy_from_user(s, (const void *)ubuf, n)) return -NTOS_EFAULT;
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) n--;
    s[n] = 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 32 && s[i] != '\t') s[i] = '?';        /* no terminal escapes from user logs */
    kprintf("%s\n", s);
    return (int64_t)n;
}

static int64_t do_syscall(struct proc *p, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    switch (nr) {
    case SYS_EXIT:
        proc_mark_dead(p, (int)a0);
        proc_thread_exit();
    case SYS_SPAWN: return sys_spawn(p, a0, a1);
    case SYS_WAIT: {
        int st = 0;
        int r = proc_wait(p, (int)a0, &st);
        if (r > 0 && a1 && copy_to_user((void *)a1, &st, sizeof st)) return -NTOS_EFAULT;
        return r;
    }
    case SYS_GETPID: return p->pid;
    case SYS_YIELD: yield(); return 0;
    case SYS_SLEEP_MS: sleep_killable(p, a0); return 0;
    case SYS_THREAD_CREATE: return proc_thread_create(a0, a1, a2);
    case SYS_THREAD_EXIT: proc_thread_exit();
    case SYS_FUTEX_WAIT: return futex_wait(a0, (uint32_t)a1, a2);
    case SYS_FUTEX_WAKE: return futex_wake(a0, (int)a1);
    case SYS_KILL:
        if ((int)a0 == p->pid) { proc_mark_dead(p, EXIT_KILL); proc_thread_exit(); }
        return proc_kill((int)a0);

    case SYS_MMAP: return proc_mmap(p, a0, a1, (int)a2);
    case SYS_MAP_FILE: return proc_map_file(p, (int)a0, a1);
    case SYS_MUNMAP: return proc_munmap(p, a0, a1);

    case SYS_OPEN: return sys_open(p, a0, (int)a1);
    case SYS_CLOSE: return fd_close(p, (int)a0);
    case SYS_READ: return sys_io(p, (int)a0, a1, a2, 0);
    case SYS_WRITE: return sys_io(p, (int)a0, a1, a2, 1);
    case SYS_SEEK: {
        struct file *f = fd_get(p, (int)a0);
        if (!f) return -NTOS_EBADF;
        int64_t r = file_seek(f, (int64_t)a1, (int)a2);
        file_unref(f);
        return r;
    }
    case SYS_STAT: return sys_path1(p, a0, SYS_STAT, a1);
    case SYS_READDIR: return sys_readdir(p, (int)a0, a1, a2);
    case SYS_MKDIR: return sys_path1(p, a0, SYS_MKDIR, 0);
    case SYS_UNLINK: return sys_path1(p, a0, SYS_UNLINK, 0);
    case SYS_RENAME: return sys_rename(p, a0, a1);
    case SYS_CHDIR: return sys_path1(p, a0, SYS_CHDIR, 0);
    case SYS_STATFS: return sys_path1(p, a0, SYS_STATFS, a1);
    case SYS_RAMDRIVE_CREATE:
    case SYS_RAMDRIVE_DESTROY:
    case SYS_RAMDRIVE_LIST: return sys_ramdrive(nr, a0, a1, a2);
    case SYS_GETCWD: {
        char cwd[PATH_LEN];
        spin_lock(&p->lock);
        strcpy(cwd, p->cwd);
        spin_unlock(&p->lock);
        size_t l = strlen(cwd) + 1;
        if (l > a1) return -NTOS_EINVAL;
        return copy_to_user((void *)a0, cwd, l) ? -NTOS_EFAULT : (int64_t)(l - 1);
    }

    case SYS_TIME_MS: return (int64_t)time_ms();
    case SYS_RTC_TIME: return (int64_t)rtc_unix_time();
    case SYS_DEBUG_LOG: return sys_debug_log(a0, a1);
    case SYS_SYSINFO: return sys_sysinfo(a0);
    case SYS_RANDOM: return sys_random(a0, a1);
    default:
        if ((nr >= SYS_WIN_CREATE && nr <= SYS_WIN_WORK_AREA)) return gfx_syscall(p, nr, a0, a1, a2, a3);
        if (nr >= SYS_SOCKET && nr <= SYS_PING) return net_syscall(p, nr, a0, a1, a2, a3, a4, a5);
        return -NTOS_ENOSYS;
    }
}

/* called from syscall_entry (entry.asm) with the saved user frame */
void syscall_dispatch(struct regs *r)
{
    struct proc *p = current()->proc;
    __asm__ volatile("sti");
    if (!g_user_ok && p == g_init) {
        g_user_ok = 1;
        kprintf("NTOS: user ok\n");
    }
    int64_t ret = do_syscall(p, r->rax, r->rdi, r->rsi, r->rdx, r->r10, r->r8, r->r9);
    r->rax = (uint64_t)ret;
    proc_check_killed();
}
