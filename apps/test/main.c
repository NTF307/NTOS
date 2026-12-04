/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Userspace self-test: files on / and /sys, spawn/wait, threads + futex, mmap,
 * user-pointer validation, a deliberate segfault in a child (must only kill the
 * child), and a TLB-shootdown check. Result goes to the kernel log through
 * SYS_DEBUG_LOG: "NTOS: utest ok passed=N failed=0". Also acts as its own child
 * program (argv[1] = child-exit N | child-segv | child-spin | child-unmap). */
#include <ntos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int passed, failed;

static void check(int ok, const char *what)
{
    if (ok) { passed++; return; }
    failed++;
    char b[160];
    snprintf(b, sizeof b, "NTOS: utest: failed check: %s", what);
    sys_debug_log(b);
}
#define CHECK(c) check((c), #c)

static int spawn_wait(const char *a1, const char *a2, int *status)
{
    const char *argv[4] = { "/sys/bin/test", a1, a2, 0 };
    int pid = sys_spawn("/sys/bin/test", argv);
    if (pid < 0) return pid;
    int r = sys_wait(pid, status);
    return r == pid ? 0 : -1;
}

/* ---- files ------------------------------------------------------------------------------------------ */
static int has_entry(const char *dir, const char *name)
{
    int fd = sys_open(dir, NTOS_O_READ | NTOS_O_DIR);
    if (fd < 0) return 0;
    struct ntos_dirent e[4];
    int found = 0, n;
    while ((n = sys_readdir(fd, e, 4)) > 0)
        for (int i = 0; i < n; i++) if (!strcmp(e[i].name, name)) found = 1;
    sys_close(fd);
    return found;
}

static void test_bootfiles(void)
{
    struct ntos_stat st;
    if (sys_stat("/disk/NTOS.SYS", &st) != 0) return;                           /* booted from a medium the kernel can't see */
    static const char *const prot[] = { "/disk/NTOS.SYS", "/disk/RAMDISK.IMG", "/disk/EFI/BOOT/BOOTX64.EFI" };
    for (unsigned i = 0; i < sizeof prot / sizeof prot[0]; i++) {
        if (sys_stat(prot[i], &st) != 0) continue;
        CHECK(sys_open(prot[i], NTOS_O_WRITE) < 0);
        CHECK(sys_open(prot[i], NTOS_O_WRITE | NTOS_O_TRUNC) < 0);
        CHECK(sys_unlink(prot[i]) < 0);
        CHECK(sys_rename(prot[i], "/disk/MOVED.BIN") < 0);
        CHECK(sys_stat(prot[i], &st) == 0);
    }
    CHECK(sys_unlink("/disk/EFI") < 0);
    CHECK(sys_rename("/disk/EFI", "/disk/EFI2") < 0);
    CHECK(sys_rename("/disk/EFI/BOOT", "/disk/EFI/B2") < 0);
}

static void test_files(void)
{
    test_bootfiles();
    char buf[64];
    struct ntos_stat st;
    CHECK(sys_mkdir("/tmp/ut") == 0);
    CHECK(sys_mkdir("/tmp/ut") == -NTOS_EEXIST);
    int fd = sys_open("/tmp/ut/a.txt", NTOS_O_WRITE | NTOS_O_CREATE);
    CHECK(fd >= 0);
    CHECK(sys_write(fd, "hello", 5) == 5);
    CHECK(sys_close(fd) == 0);
    CHECK(sys_stat("/tmp/ut/a.txt", &st) == 0 && st.size == 5 && (st.mode & NTOS_S_FILE));
    fd = sys_open("/tmp/ut/a.txt", NTOS_O_WRITE | NTOS_O_APPEND);
    CHECK(sys_write(fd, " world", 6) == 6);
    sys_close(fd);
    fd = sys_open("/tmp/ut/a.txt", NTOS_O_READ);
    memset(buf, 0, sizeof buf);
    CHECK(sys_read(fd, buf, sizeof buf) == 11 && !strcmp(buf, "hello world"));
    CHECK(sys_read(fd, buf, sizeof buf) == 0);
    CHECK(sys_seek(fd, 6, 0) == 6);
    memset(buf, 0, sizeof buf);
    CHECK(sys_read(fd, buf, 5) == 5 && !strcmp(buf, "world"));
    sys_close(fd);

    /* a big file grows across reallocations */
    fd = sys_open("/tmp/ut/big", NTOS_O_WRITE | NTOS_O_CREATE);
    char chunk[1000];
    for (int i = 0; i < 100; i++) { memset(chunk, 'a' + i % 26, sizeof chunk); sys_write(fd, chunk, sizeof chunk); }
    sys_close(fd);
    CHECK(sys_stat("/tmp/ut/big", &st) == 0 && st.size == 100000);
    fd = sys_open("/tmp/ut/big", NTOS_O_READ);
    sys_seek(fd, 77 * 1000 + 5, 0);
    CHECK(sys_read(fd, buf, 1) == 1 && buf[0] == 'a' + 77 % 26);
    sys_close(fd);

    CHECK(has_entry("/tmp/ut", "a.txt"));
    CHECK(sys_rename("/tmp/ut/a.txt", "/tmp/ut/b.txt") == 0);
    CHECK(!has_entry("/tmp/ut", "a.txt") && has_entry("/tmp/ut", "b.txt"));
    CHECK(sys_unlink("/tmp/ut") == -NTOS_ENOTEMPTY);

    /* relative paths, cwd, .. */
    CHECK(sys_chdir("/tmp/ut") == 0);
    sys_getcwd(buf, sizeof buf);
    CHECK(!strcmp(buf, "/tmp/ut"));
    CHECK(sys_stat("b.txt", &st) == 0 && st.size == 11);
    CHECK(sys_stat("../ut/./b.txt", &st) == 0);
    CHECK(sys_chdir("..") == 0);
    sys_getcwd(buf, sizeof buf);
    CHECK(!strcmp(buf, "/tmp"));
    CHECK(sys_chdir("/nonexistent") == -NTOS_ENOENT);
    CHECK(sys_chdir("/tmp/ut/b.txt") == -NTOS_ENOTDIR);
    CHECK(sys_chdir("/") == 0);

    CHECK(sys_unlink("/tmp/ut/b.txt") == 0 && sys_unlink("/tmp/ut/big") == 0);
    CHECK(sys_unlink("/tmp/ut/b.txt") == -NTOS_ENOENT);
    CHECK(sys_unlink("/tmp/ut") == 0);

    /* unlink while open keeps the data readable */
    fd = sys_open("/tmp/ghost", NTOS_O_READ | NTOS_O_WRITE | NTOS_O_CREATE);
    sys_write(fd, "boo", 3);
    CHECK(sys_unlink("/tmp/ghost") == 0 && sys_stat("/tmp/ghost", &st) < 0);
    sys_seek(fd, 0, 0);
    CHECK(sys_read(fd, buf, 3) == 3 && !memcmp(buf, "boo", 3));
    sys_close(fd);

    /* /sys: read-only ramdisk view */
    CHECK(sys_stat("/sys/etc/version", &st) == 0 && st.size > 0 && (st.mode & NTOS_S_RO));
    fd = sys_open("/sys/etc/version", NTOS_O_READ);
    memset(buf, 0, sizeof buf);
    CHECK(sys_read(fd, buf, sizeof buf - 1) > 4 && !strncmp(buf, "ntos", 4));
    sys_close(fd);
    CHECK(sys_open("/sys/etc/version", NTOS_O_WRITE) == -NTOS_EPERM);
    CHECK(sys_open("/sys/new", NTOS_O_WRITE | NTOS_O_CREATE) == -NTOS_EPERM);
    CHECK(sys_unlink("/sys/etc/version") == -NTOS_EPERM);
    CHECK(sys_mkdir("/sys/x") == -NTOS_EPERM);
    CHECK(has_entry("/sys/bin", "test") && has_entry("/sys", "bin"));
    CHECK(sys_stat("/sys/bin/test", &st) == 0 && st.size > 1000);

    /* devices */
    fd = sys_open("/dev/zero", NTOS_O_READ);
    memset(buf, 0x55, 16);
    CHECK(sys_read(fd, buf, 16) == 16 && !buf[0] && !buf[15]);
    sys_close(fd);
    fd = sys_open("/dev/null", NTOS_O_WRITE);
    CHECK(sys_write(fd, "x", 1) == 1);
    sys_close(fd);

    /* descriptors */
    CHECK(sys_close(99) == -NTOS_EBADF && sys_close(-1) == -NTOS_EBADF);
    CHECK(sys_open("/tmp/none", NTOS_O_READ) == -NTOS_ENOENT);
}

/* ---- kernel pointer validation --------------------------------------------------------------------------- */
static void test_ramdrive(void)
{
    struct ntos_statfs sf, list[16];
    char buf[4096];
    CHECK(sys_statfs("/", &sf) == 0 && !strcmp(sf.name, "root") && sf.total > 0 && (sf.flags & NTOS_FS_RAM));
    CHECK(sys_statfs("/sys/bin", &sf) == 0 && !strcmp(sf.name, "sys") && (sf.flags & NTOS_FS_RO) && sf.free == 0);
    CHECK(sys_statfs("/home", &sf) == 0 && !strcmp(sf.name, "home") && !strcmp(sf.path, "/home"));
    int n0 = sys_ramdrive_list(list, 16);
    CHECK(n0 >= 3);
    CHECK(sys_ramdrive_create("Bad!", 1 << 20, 0) == -NTOS_EINVAL);
    CHECK(sys_ramdrive_create("tiny", 4096, 0) == -NTOS_EINVAL);
    CHECK(sys_ramdrive_create("huge", 1ull << 39, 0) == -NTOS_ENOSPC);     /* over the 3/4-of-RAM budget */
    /* on-demand 256 KiB drive */
    CHECK(sys_ramdrive_create("ut", 256 * 1024, 0) == 0);
    CHECK(sys_ramdrive_create("ut", 256 * 1024, 0) == -NTOS_EEXIST);
    CHECK(sys_ramdrive_list(list, 16) == n0 + 1);
    CHECK(sys_statfs("/ram/ut", &sf) == 0 && sf.total == 256 * 1024 && (sf.flags & NTOS_FS_USER) && !(sf.flags & NTOS_FS_RESERVED));
    uint64_t used0 = sf.used;
    int fd = sys_open("/ram/ut/f", NTOS_O_WRITE | NTOS_O_CREATE);
    CHECK(fd >= 0);
    memset(buf, 'x', sizeof buf);
    long total = 0, w;
    while ((w = sys_write(fd, buf, sizeof buf)) > 0) total += w;
    CHECK(w == -NTOS_ENOSPC);                                             /* full drive: ENOSPC, not RAM exhaustion */
    CHECK(total > 200 * 1024 && total < 256 * 1024);
    CHECK(sys_statfs("/ram/ut", &sf) == 0 && sf.free < 4096 && sf.used > used0);
    CHECK(sys_ramdrive_destroy("ut") == -NTOS_EBUSY);                     /* file still open */
    CHECK(sys_close(fd) == 0);
    CHECK(sys_rename("/ram/ut/f", "/tmp/f") == -NTOS_EXDEV);
    CHECK(sys_ramdrive_create("ut", 128 * 1024, NTOS_RD_RESIZE) == -NTOS_EBUSY);   /* below its use */
    CHECK(sys_ramdrive_create("ut", 512 * 1024, NTOS_RD_RESIZE) == 0);
    fd = sys_open("/ram/ut/f", NTOS_O_WRITE | NTOS_O_APPEND);
    CHECK(fd >= 0 && sys_write(fd, buf, sizeof buf) == sizeof buf);       /* room again after the resize */
    sys_close(fd);
    struct ntos_stat st;
    CHECK(sys_stat("/ram/ut/f", &st) == 0 && st.size == (uint64_t)total + sizeof buf);
    CHECK(sys_mkdir("/ram/other") == -NTOS_EPERM);                        /* /ram holds drives only */
    CHECK(sys_unlink("/ram/ut") == -NTOS_EPERM);
    CHECK(sys_ramdrive_destroy("home") == -NTOS_EPERM);
    CHECK(sys_ramdrive_destroy("ut") == 0);
    CHECK(sys_stat("/ram/ut", &st) == -NTOS_ENOENT);
    CHECK(sys_ramdrive_list(list, 16) == n0);
    /* reserved drive: frames are set aside at once and come back on destroy */
    struct ntos_sysinfo si0, si1, si2;
    sys_sysinfo(&si0);
    CHECK(sys_ramdrive_create("res", 1 << 20, NTOS_RD_RESERVE) == 0);
    CHECK(sys_statfs("/ram/res", &sf) == 0 && (sf.flags & NTOS_FS_RESERVED) && sf.free + sf.used == 1 << 20);
    fd = sys_open("/ram/res/a", NTOS_O_WRITE | NTOS_O_CREATE);
    CHECK(fd >= 0 && sys_write(fd, buf, sizeof buf) == sizeof buf);
    CHECK(sys_seek(fd, 100000, 0) == 100000 && sys_write(fd, "z", 1) == 1);  /* sparse write: hole reads as zeros */
    sys_close(fd);
    fd = sys_open("/ram/res/a", NTOS_O_READ);
    CHECK(fd >= 0 && sys_seek(fd, 50000, 0) == 50000 && sys_read(fd, buf, 16) == 16 && buf[0] == 0 && buf[15] == 0);
    CHECK(sys_seek(fd, 100000, 0) == 100000 && sys_read(fd, buf, 4) == 1 && buf[0] == 'z');
    sys_close(fd);
    sys_sysinfo(&si1);
    CHECK(sys_ramdrive_create("res", 2 << 20, NTOS_RD_RESIZE) == 0);
    CHECK(sys_ramdrive_destroy("res") == 0);
    sys_sysinfo(&si2);
    CHECK(si2.free_ram + 64 * 4096 >= si0.free_ram);                     /* no frames leaked */
    (void)si1;
}

static void test_pointers(void)
{
    char buf[16];
    int fd = sys_open("/sys/etc/version", NTOS_O_READ);
    CHECK(sys_read(fd, (void *)0x1000, 16) == -NTOS_EFAULT);                    /* unmapped user address */
    CHECK(sys_read(fd, (void *)0xFFFF800000000000ull, 16) == -NTOS_EFAULT);     /* kernel address */
    CHECK(sys_read(fd, (void *)0x00007FFFFFFFFFF8ull, 64) == -NTOS_EFAULT);     /* crosses the end of user space */
    CHECK(sys_read(fd, (void *)-8ll, 16) == -NTOS_EFAULT);                      /* wraps */
    sys_close(fd);
    CHECK(sys_open((const char *)0x2000, NTOS_O_READ) == -NTOS_EFAULT);
    CHECK(sys_write(1, (const void *)0xFFFFFFFF80000000ull, 8) == -NTOS_EFAULT);
    CHECK(sys_stat("/sys", (struct ntos_stat *)0x3000) == -NTOS_EFAULT);
    CHECK(sys_getcwd((char *)0x4000, 64) == -NTOS_EFAULT);
    char *page = sys_mmap(0, 8192, NTOS_PROT_READ | NTOS_PROT_WRITE);
    CHECK(page != 0);
    sys_munmap(page + 4096, 4096);                                              /* second page gone */
    fd = sys_open("/sys/etc/motd.txt", NTOS_O_READ);
    long r = sys_read(fd, page + 4090, 100);                                    /* straddles into the hole */
    CHECK(r == -NTOS_EFAULT || r >= 0);                                         /* never a kernel crash */
    sys_close(fd);
    (void)buf;
    sys_munmap(page, 4096);
}

/* ---- memory ------------------------------------------------------------------------------------------------------ */
static int cmp_int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

static void test_memory(void)
{
    size_t len = 1 << 20;
    unsigned char *m = sys_mmap(0, len, NTOS_PROT_READ | NTOS_PROT_WRITE);
    CHECK(m != 0);
    int ok = 1;
    for (size_t i = 0; i < len; i += 4096) m[i] = (unsigned char)(i >> 12);
    for (size_t i = 0; i < len; i += 4096) if (m[i] != (unsigned char)(i >> 12)) ok = 0;
    CHECK(ok);
    CHECK(sys_munmap(m, len) == 0);
    CHECK(sys_mmap(0, 4096, NTOS_PROT_WRITE | NTOS_PROT_EXEC) == 0);            /* W^X */
    CHECK(sys_mmap(0, 0, NTOS_PROT_READ) == 0);

    char *p = malloc(100);
    CHECK(p != 0);
    strcpy(p, "malloc works");
    p = realloc(p, 5000);
    CHECK(p && !strcmp(p, "malloc works"));
    free(p);
    void *big = malloc(300000);
    CHECK(big != 0);
    memset(big, 1, 300000);
    free(big);
    int *v = calloc(1000, sizeof *v);
    CHECK(v && v[999] == 0);
    for (int i = 0; i < 1000; i++) v[i] = (i * 7919) % 1000;
    qsort(v, 1000, sizeof *v, cmp_int);
    ok = 1;
    for (int i = 1; i < 1000; i++) if (v[i - 1] > v[i]) ok = 0;
    CHECK(ok);
    free(v);
    CHECK(strtol("  -1234xyz", 0, 10) == -1234 && strtol("0x1f", 0, 0) == 31 && atoi("42") == 42);
    char b[32];
    CHECK(snprintf(b, sizeof b, "%d-%s-%04x", 7, "ab", 0xbe) == 9 && !strcmp(b, "7-ab-00be"));
}

/* ---- processes ----------------------------------------------------------------------------------------------------- */
static void test_pipes(void)
{
    int pf[2];
    char buf[64];
    CHECK(sys_pipe(pf) == 0 && pf[0] >= 0 && pf[1] >= 0 && pf[0] != pf[1]);
    CHECK(sys_write(pf[1], "abc", 3) == 3 && sys_read(pf[0], buf, sizeof buf) == 3 && !memcmp(buf, "abc", 3));
    struct ntos_pollfd pl[2] = { { pf[0], NTOS_POLLIN, 0 }, { pf[1], NTOS_POLLOUT, 0 } };
    CHECK(sys_poll(pl, 2, 0) == 1 && pl[1].revents == NTOS_POLLOUT && pl[0].revents == 0);   /* empty: not readable, writable */
    sys_write(pf[1], "z", 1);
    pl[0].revents = pl[1].revents = 0;
    CHECK(sys_poll(pl, 2, 100) == 2 && (pl[0].revents & NTOS_POLLIN));
    sys_read(pf[0], buf, 1);
    CHECK(sys_close(pf[1]) == 0 && sys_read(pf[0], buf, sizeof buf) == 0);                    /* EOF once the writer is gone */
    CHECK(sys_close(pf[0]) == 0);
    CHECK(sys_pipe(pf) == 0 && sys_close(pf[0]) == 0 && sys_write(pf[1], "x", 1) == -NTOS_EPIPE);
    sys_close(pf[1]);

    /* a child's stdout/stderr come back through the pipe; SYS_SPAWN_EX dups fds[i] onto the child's 0/1/2 */
    CHECK(sys_pipe(pf) == 0);
    int cfds[3] = { -1, pf[1], pf[1] };
    const char *argv[3] = { "/sys/bin/test", "child-say", 0 };
    int pid = sys_spawn_ex("/sys/bin/test", argv, cfds), st = -1;
    CHECK(pid > 0);
    sys_close(pf[1]);                                                                         /* parent's copy: EOF when the child exits */
    char out[128];
    long n = 0, k;
    while ((k = sys_read(pf[0], out + n, sizeof out - 1 - (size_t)n)) > 0) n += k;
    out[n > 0 ? n : 0] = 0;
    CHECK(strstr(out, "child says hi") && strstr(out, "child err"));
    CHECK(sys_wait_ex(pid, &st, NTOS_TIMEOUT_INFINITE) == pid && st == 7);
    sys_close(pf[0]);

    /* timeout, kill, and EOF after a killed writer */
    CHECK(sys_pipe(pf) == 0);
    int sfds[3] = { -1, pf[1], -1 };
    const char *sargv[3] = { "/sys/bin/test", "child-sleep", 0 };
    pid = sys_spawn_ex("/sys/bin/test", sargv, sfds);
    CHECK(pid > 0);
    sys_close(pf[1]);
    CHECK(sys_wait_ex(pid, &st, 100) == 0);                                                   /* still running at the timeout */
    CHECK(sys_kill(pid) == 0);
    CHECK(sys_read(pf[0], buf, sizeof buf) == 0);                                             /* the killed child's end closed: EOF */
    CHECK(sys_wait_ex(pid, &st, NTOS_TIMEOUT_INFINITE) == pid && st == 137);
    sys_close(pf[0]);
    CHECK(sys_spawn_ex("/sys/bin/test", argv, (int[3]){ 77, -1, -1 }) == -NTOS_EBADF);
}

static void test_processes(void)
{
    int st = -1;
    CHECK(spawn_wait("child-exit", "7", &st) == 0 && st == 7);
    st = -1;
    CHECK(spawn_wait("child-segv", 0, &st) == 0 && st == 139);                  /* only the child dies */
    CHECK(sys_getpid() > 1);
    const char *argv[3] = { "x", "y", 0 };
    CHECK(sys_spawn("/sys/bin/nonexistent", argv) == -NTOS_ENOENT);
    CHECK(sys_spawn("/sys/etc/version", argv) == -NTOS_EINVAL);                 /* not an ELF */
    CHECK(sys_wait(99999, &st) == -NTOS_ENOENT);

    const char *sargv[3] = { "/sys/bin/test", "child-spin", 0 };
    int pid = sys_spawn("/sys/bin/test", sargv);
    CHECK(pid > 0);
    sys_sleep_ms(50);
    CHECK(sys_kill(pid) == 0);
    st = -1;
    CHECK(sys_wait(pid, &st) == pid && st == 137);

    CHECK(spawn_wait("child-unmap", 0, &st) == 0 && st == 139);                 /* stale TLB entry would keep it alive */
    CHECK(sys_kill(1) == -NTOS_EPERM);
}

/* ---- threads ---------------------------------------------------------------------------------------------------------- */
#define NT 4
#define ITER 5000
static ntos_mutex mx;
static volatile uint32_t counter, finished, flag;

static void worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < ITER; i++) {
        ntos_mutex_lock(&mx);
        counter++;
        ntos_mutex_unlock(&mx);
        if (i % 512 == 0) sys_yield();
    }
    __atomic_add_fetch(&finished, 1, __ATOMIC_SEQ_CST);
    sys_futex_wake(&finished, 100);
}

static void waiter(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&flag, __ATOMIC_ACQUIRE)) sys_futex_wait(&flag, 0, 0);
    __atomic_add_fetch(&finished, 1000, __ATOMIC_SEQ_CST);
    sys_futex_wake(&finished, 100);
}

static void test_threads(void)
{
    for (int i = 0; i < NT; i++) CHECK(thread_start(worker, 0, 32768) > 0);
    uint64_t end = sys_time_ms() + 20000;
    for (;;) {
        uint32_t f = __atomic_load_n(&finished, __ATOMIC_SEQ_CST);
        if (f >= NT || sys_time_ms() > end) break;
        sys_futex_wait(&finished, f, 100);
    }
    CHECK(finished == NT);
    CHECK(counter == NT * ITER);

    CHECK(thread_start(waiter, 0, 32768) > 0);
    sys_sleep_ms(30);
    CHECK(finished == NT);                                                      /* still blocked */
    __atomic_store_n(&flag, 1, __ATOMIC_RELEASE);
    CHECK(sys_futex_wake(&flag, 1) <= 1);
    end = sys_time_ms() + 5000;
    while (finished < NT + 1000 && sys_time_ms() < end) sys_futex_wait(&finished, finished, 50);
    CHECK(finished == NT + 1000);
    CHECK(sys_futex_wait(&flag, 0, 0) == -NTOS_EAGAIN);                         /* value changed: returns at once */
    uint64_t t0 = sys_time_ms();
    CHECK(sys_futex_wait(&flag, 1, 30) == -NTOS_ETIMEDOUT && sys_time_ms() - t0 >= 29);
}

/* ---- misc --------------------------------------------------------------------------------------------------------------- */
static void test_misc(void)
{
    uint64_t t0 = sys_time_ms();
    sys_sleep_ms(25);
    uint64_t dt = sys_time_ms() - t0;
    CHECK(dt >= 25 && dt < 200);
    CHECK(sys_rtc_time() > 1700000000ull);
    unsigned char a[32], b[32], z[32] = { 0 };
    CHECK(sys_random(a, 32) == 32 && sys_random(b, 32) == 32);
    CHECK(memcmp(a, z, 32) != 0 && memcmp(a, b, 32) != 0);
    struct ntos_sysinfo si;
    CHECK(sys_sysinfo(&si) == 0 && si.cpu_count >= 1 && si.total_ram > si.free_ram && si.free_ram > (1 << 20));
    { long r = sys_call6(SYS_WIN_CREATE, 0, 0, 0, 0, 0, 0); CHECK(r == -NTOS_ENOSYS || r == -NTOS_EFAULT); }
    { long fd = sys_call6(SYS_SOCKET, 1, 0, 0, 0, 0, 0); CHECK(fd != -NTOS_ENOSYS); if (fd >= 0) sys_close((int)fd); }
    {   /* SYS_MAP_FILE: read-only zero-copy /sys files */
        size_t n = 0;
        const char *v = ntos_map_file("/sys/etc/version", &n);
        CHECK(v && n >= 4 && !memcmp(v, "ntos", 4));
        if (v) CHECK(sys_munmap((void *)((uintptr_t)v & ~0xFFFull), n + 0x1000) == 0);
        int fd = sys_open("/tmp/mapme", NTOS_O_READ | NTOS_O_WRITE | NTOS_O_CREATE);
        uint64_t len = 0;
        CHECK(fd >= 0 && sys_map_file(fd, &len) == 0);        /* RAM-fs files are not mappable */
        if (fd >= 0) sys_close(fd);
        CHECK(sys_map_file(99, &len) == 0 && sys_map_file(-1, &len) == 0);
    }
    {   /* sockets are fds: UDP loopback-free checks that do not need a network */
        int s = sys_socket(2);
        CHECK(s >= 0 || s == -NTOS_ENOENT);
        if (s >= 0) {
            CHECK(sys_seek(s, 0, 0) < 0);
            struct ntos_stat st;
            CHECK(sys_readdir(s, (struct ntos_dirent *)&st, 1) < 0);
            CHECK(sys_close(s) == 0 && sys_close(s) < 0);
        }
        CHECK(sys_socket(9) == -NTOS_EINVAL);
        CHECK(sys_send(1, "x", 1, 0) < 0);                    /* not a socket */
    }
    CHECK(sys_call6(0x7777, 0, 0, 0, 0, 0, 0) == -NTOS_ENOSYS);
    {   /* audio: -ENODEV without a sound card; with one, a fresh stream reports an empty ring */
        struct ntos_audio_status as;
        int afd = sys_audio_open(48000, 2);
        CHECK(afd >= 0 || afd == -NTOS_ENODEV);
        if (afd >= 0) {
            CHECK(sys_audio_status(afd, &as) == 0 && as.written == 0 && as.queued == 0 && as.rate == 48000 &&
                  as.capacity == 4800 && as.room == 4800);
            sys_close(afd);
        }
        CHECK(sys_audio_status(1, &as) == -NTOS_EBADF);              /* not an audio stream */
        CHECK(sys_audio_open(1000, 2) == -NTOS_EINVAL || afd == -NTOS_ENODEV);
    }
}

/* ---- child personalities ----------------------------------------------------------------------------------------------------- */
static volatile int sink;

static void spinner(void *p)
{
    volatile int *q = p;
    for (;;) sink += *q;                                                         /* faults once the page is unmapped */
}

static int child_unmap(void)
{
    volatile int *page = sys_mmap(0, 4096, NTOS_PROT_READ | NTOS_PROT_WRITE);
    if (!page) return 2;
    *page = 1;
    for (int i = 0; i < 3; i++) thread_start(spinner, (void *)page, 16384);
    sys_sleep_ms(80);
    sys_munmap((void *)page, 4096);
    sys_sleep_ms(1500);
    return 99;                                                                   /* nobody faulted: stale TLB */
}

/* SYS_KBD_LAYOUT: set/get round trip, unknown names change nothing, a too-small buffer fails before anything changes */
static void test_kbd_layout(void)
{
    char cur[NTOS_KBD_LAYOUT_MAX], orig[NTOS_KBD_LAYOUT_MAX], small[4], longname[40];
    CHECK(sys_kbd_layout(0, orig, sizeof orig) == 0 && orig[0]);
    CHECK(sys_kbd_layout("de", cur, sizeof cur) == 0 && !strcmp(cur, "de"));
    CHECK(sys_kbd_layout(0, cur, sizeof cur) == 0 && !strcmp(cur, "de"));
    CHECK(sys_kbd_layout("xx", cur, sizeof cur) == -NTOS_ENOENT);
    CHECK(sys_kbd_layout("", 0, 0) == -NTOS_ENOENT);
    memset(longname, 'd', sizeof longname - 1); longname[sizeof longname - 1] = 0;
    CHECK(sys_kbd_layout(longname, 0, 0) == -NTOS_ENOENT);
    CHECK(sys_kbd_layout("d", 0, 0) == -NTOS_ENOENT && sys_kbd_layout("deu", 0, 0) == -NTOS_ENOENT);
    CHECK(sys_kbd_layout(0, cur, sizeof cur) == 0 && !strcmp(cur, "de"));           /* unchanged by the failures */
    CHECK(sys_kbd_layout("fr", small, sizeof small) == -NTOS_EINVAL);                /* buffer checked first: nothing switched */
    CHECK(sys_kbd_layout(0, cur, sizeof cur) == 0 && !strcmp(cur, "de"));
    CHECK(sys_kbd_layout("fr", 0, 0) == 0 && sys_kbd_layout(0, cur, sizeof cur) == 0 && !strcmp(cur, "fr"));
    CHECK(sys_kbd_layout(0, 0, 0) == 0);
    CHECK(sys_kbd_layout((const char *)1, 0, 0) < 0);                                /* bad user pointer */
    CHECK(sys_kbd_layout("us", cur, sizeof cur) == 0 && !strcmp(cur, "us"));
    CHECK(sys_kbd_layout(orig, 0, 0) == 0);                                          /* put back what the boot chose */
}

int main(int argc, char **argv)
{
    if (argc >= 2) {
        if (!strcmp(argv[1], "child-exit")) return argc > 2 ? atoi(argv[2]) : 0;
        if (!strcmp(argv[1], "child-segv")) { *(volatile int *)0 = 1; return 3; }
        if (!strcmp(argv[1], "child-spin")) { for (;;) sink++; }
        if (!strcmp(argv[1], "child-unmap")) return child_unmap();
        if (!strcmp(argv[1], "child-say")) { printf("child says hi\n"); fprintf(stderr, "child err\n"); return 7; }
        if (!strcmp(argv[1], "child-sleep")) { sys_sleep_ms(20000); return 0; }
    }
    test_files();
    test_ramdrive();
    test_pointers();
    test_memory();
    test_processes();
    test_pipes();
    test_threads();
    test_misc();
    test_kbd_layout();
    char msg[96];
    snprintf(msg, sizeof msg, failed ? "NTOS: utest FAIL passed=%d failed=%d" : "NTOS: utest ok passed=%d failed=%d", passed, failed);
    sys_debug_log(msg);
    return failed ? 1 : 0;
}
