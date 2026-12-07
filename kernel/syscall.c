/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* System call dispatch (ABI: include/ntos/syscall.h). GUI, network and audio
 * calls return -NTOS_ENOSYS until those subsystems exist. */
#include "input.h"
#include "power.h"
#include "proc.h"
#include "blk.h"
#include <ntos/gfx.h>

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

static int64_t sys_spawn_ex(struct proc *p, uint64_t upath, uint64_t uargv, uint64_t ufds);

static int64_t sys_spawn(struct proc *p, uint64_t upath, uint64_t uargv)
{
    return sys_spawn_ex(p, upath, uargv, 0);
}

static int64_t sys_spawn_ex(struct proc *p, uint64_t upath, uint64_t uargv, uint64_t ufds)
{
    struct file *over[3] = { 0, 0, 0 };
    if (ufds) {
        int32_t fds[3];
        if (copy_from_user(fds, (const void *)ufds, sizeof fds)) return -NTOS_EFAULT;
        for (int i = 0; i < 3; i++)
            if (fds[i] >= 0 && !(over[i] = fd_get(p, fds[i]))) {
                for (int k = 0; k < i; k++) if (over[k]) file_unref(over[k]);
                return -NTOS_EBADF;
            }
    }
    char path[PATH_LEN];
    int r = user_path((const char *)upath, path);
    struct kargs *a = r ? 0 : kmalloc(sizeof *a);
    if (r || !a) {
        for (int i = 0; i < 3; i++) if (over[i]) file_unref(over[i]);
        return r ? r : -NTOS_ENOMEM;
    }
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
        r = proc_spawn_ex(p, path, a, over);
    }
    for (int i = 0; i < 3; i++) if (over[i]) file_unref(over[i]);     /* not consumed: failure */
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
    case SYS_WAIT_EX: {
        int st = 0;
        int r = proc_wait_to(p, (int)a0, &st, a2 == NTOS_TIMEOUT_INFINITE ? -1 : (int64_t)(a2 > 0x7FFFFFFFFFFFull ? 0x7FFFFFFFFFFFull : a2));
        if (r > 0 && a1 && copy_to_user((void *)a1, &st, sizeof st)) return -NTOS_EFAULT;
        return r;
    }
    case SYS_SPAWN_EX: return sys_spawn_ex(p, a0, a1, a2);
    case SYS_PIPE: {
        struct file *rd, *wr;
        int r = pipe_create(&rd, &wr);
        if (r) return r;
        int32_t fds[2];
        fds[0] = fd_alloc(p, rd);
        if (fds[0] < 0) { file_unref(rd); file_unref(wr); return fds[0]; }
        fds[1] = fd_alloc(p, wr);
        if (fds[1] < 0) { fd_close(p, fds[0]); file_unref(wr); return fds[1]; }
        if (copy_to_user((void *)a0, fds, sizeof fds)) { fd_close(p, fds[0]); fd_close(p, fds[1]); return -NTOS_EFAULT; }
        return 0;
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
    case SYS_TIME_CONFIG: {
        struct ntos_time_config in, out;
        if (a0 && copy_from_user(&in, (const void *)a0, sizeof in)) return -NTOS_EFAULT;
        int r = time_config(a0 ? &in : 0, &out);
        if (r < 0) return r;
        if (a1 && copy_to_user((void *)a1, &out, sizeof out)) return -NTOS_EFAULT;
        return 0;
    }
    case SYS_RTC_SET: return rtc_set(a0, (int)a1);
    case SYS_DEV_LIST: {                                              /* PCI devices, USB devices, then disks */
        int max = (int)a1;
        if (max <= 0) return 0;
        if (max > NTOS_DEV_MAX) max = NTOS_DEV_MAX;
        struct ntos_dev_info *buf = kmalloc((size_t)max * sizeof *buf);
        if (!buf) return -NTOS_ENOMEM;
        int n = pci_dev_list(buf, max);
        n += usb_dev_list(buf + n, max - n);
        for (int i = 0; i < blk_count() && n < max; i++) {
            struct blkdev *d = blk_get(i);
            if (!d) continue;
            struct ntos_dev_info *o = &buf[n++];
            memset(o, 0, sizeof *o);
            o->kind = NTOS_DEV_DISK;
            strncpy(o->name, d->name, sizeof o->name - 1);
            o->size = d->nsect * 512;
            o->flags = (uint8_t)((d->ro ? NTOS_DEVF_RO : 0) | (d->removable ? NTOS_DEVF_REMOVABLE : 0));
        }
        int r = copy_to_user((void *)a0, buf, (size_t)n * sizeof *buf) ? -NTOS_EFAULT : n;
        kfree(buf);
        return r;
    }
    case SYS_MEDIA_LIST: {
        int max = (int)a1;
        if (max <= 0) return 0;
        if (max > NTOS_MEDIA_MAX) max = NTOS_MEDIA_MAX;
        struct ntos_media_info mi[NTOS_MEDIA_MAX];
        int n = media_list(mi, max);
        for (int i = 0; i < n; i++) {                                  /* every string ends in NUL, whatever the sources held */
            mi[i].dev[sizeof mi[i].dev - 1] = 0; mi[i].mount[sizeof mi[i].mount - 1] = 0; mi[i].label[sizeof mi[i].label - 1] = 0;
        }
        return copy_to_user((void *)a0, mi, (size_t)n * sizeof mi[0]) ? -NTOS_EFAULT : n;
    }
    case SYS_MEDIA_EJECT: {
        char mp[20];
        int r = strncpy_from_user(mp, (const char *)a0, sizeof mp);
        if (r < 0) return r;
        if (r >= (int)sizeof mp) return -NTOS_ENOENT;                  /* too long to be a mount point we list */
        mp[sizeof mp - 1] = 0;
        return media_eject(mp, (uint32_t)a1);
    }
    case SYS_FSCK: {
        char mp[20];
        struct ntos_fsck fk;
        int r = strncpy_from_user(mp, (const char *)a0, sizeof mp);
        if (r < 0) return r;
        if (r >= (int)sizeof mp) return -NTOS_ENOENT;
        mp[sizeof mp - 1] = 0;
        r = diskfs_fsck(mp, &fk);
        if (r != -NTOS_ENOENT && r != -NTOS_EBUSY && copy_to_user((void *)a1, &fk, sizeof fk)) return -NTOS_EFAULT;
        return r;
    }
    case SYS_MEDIA_STORE: {
        char mp[20];
        int r = strncpy_from_user(mp, (const char *)a0, sizeof mp);
        if (r < 0) return r;
        if (r >= (int)sizeof mp) return -NTOS_ENOENT;
        mp[sizeof mp - 1] = 0;
        return media_store(mp);
    }
    case SYS_PROC_LIST: {
        int max = (int)a1;
        if (max <= 0) return 0;
        if (max > 256) max = 256;
        struct ntos_proc_info *buf = kmalloc((size_t)max * sizeof *buf);
        if (!buf) return -NTOS_ENOMEM;
        int n = proc_list(buf, max);
        int r = copy_to_user((void *)a0, buf, (size_t)n * sizeof *buf) ? -NTOS_EFAULT : n;
        kfree(buf);
        return r;
    }
    case SYS_INPUT_CONFIG: {
        struct ntos_input_config in, out;
        if (a0 && copy_from_user(&in, (const void *)a0, sizeof in)) return -NTOS_EFAULT;
        int r = input_config(a0 ? &in : 0, &out);
        if (r < 0) return r;
        if (a1 && copy_to_user((void *)a1, &out, sizeof out)) return -NTOS_EFAULT;
        return 0;
    }
    case SYS_INPUT_IDLE: if (a0 == 1) input_touch(); return (int64_t)input_idle_ms();
    case SYS_DEBUG_LOG: return sys_debug_log(a0, a1);
    case SYS_SYSINFO: return sys_sysinfo(a0);
    case SYS_RANDOM: return sys_random(a0, a1);
    case SYS_POWER: return power_syscall(p, a0);
    case SYS_SYNC: return vfs_sync_report();
    case SYS_KLOG_READ: {
        if (!a1) return (int64_t)klog_total_bytes();
        char tmp[512];
        uint64_t pos = a2;
        size_t done = 0, len = (size_t)a1;
        while (done < len) {
            int lost;
            size_t want = len - done < sizeof tmp ? len - done : sizeof tmp;
            size_t n = klog_read(&pos, tmp, want, &lost);
            if (!n) break;
            if (copy_to_user((char *)a0 + done, tmp, n)) return done ? (int64_t)done : -NTOS_EFAULT;
            done += n;
        }
        return (int64_t)done;
    }
    case SYS_PERSIST_STATUS: {
        struct ntos_persist_status ps;
        persist_status(&ps);
        return copy_to_user((void *)a0, &ps, sizeof ps) ? -NTOS_EFAULT : 0;
    }
    case SYS_KBD_LAYOUT: {
        char nm[NTOS_KBD_LAYOUT_MAX];
        if (a1 && a2 < NTOS_KBD_LAYOUT_MAX) return -NTOS_EINVAL;          /* checked first: a failed call changes nothing */
        if (a0) {
            int n = strncpy_from_user(nm, (const char *)a0, sizeof nm);
            if (n == -NTOS_EFAULT) return n;
            if (n <= 0 || n >= (int)sizeof nm) return -NTOS_ENOENT;       /* empty, too long or unterminated */
            if (input_set_layout(nm)) return -NTOS_ENOENT;
        }
        if (a1) {
            const char *cur = input_layout_name();
            if (copy_to_user((void *)a1, cur, strlen(cur) + 1)) return -NTOS_EFAULT;
        }
        return 0;
    }
    default:
        if ((nr >= SYS_WIN_CREATE && nr <= SYS_SCREEN_GRAB)) return gfx_syscall(p, nr, a0, a1, a2, a3);
        if (nr >= SYS_SOCKET && nr <= SYS_NET_CONFIG) return net_syscall(p, nr, a0, a1, a2, a3, a4, a5);
        if (nr >= SYS_AUDIO_OPEN && nr <= SYS_AUDIO_READ) return audio_syscall(p, nr, a0, a1, a2);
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
