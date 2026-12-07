/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <ntos.h>
#include <string.h>

long sys_call6(long nr, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}

#define S0(nr) sys_call6(nr, 0, 0, 0, 0, 0, 0)
#define S1(nr, a) sys_call6(nr, (long)(a), 0, 0, 0, 0, 0)
#define S2(nr, a, b) sys_call6(nr, (long)(a), (long)(b), 0, 0, 0, 0)
#define S3(nr, a, b, c) sys_call6(nr, (long)(a), (long)(b), (long)(c), 0, 0, 0)

NTOS_NORETURN void sys_exit(int code) { S1(SYS_EXIT, code); for (;;) {} }
int  sys_spawn(const char *path, const char *const *argv) { return (int)S2(SYS_SPAWN, path, argv); }
int  sys_wait(int pid, int *status) { return (int)S2(SYS_WAIT, pid, status); }
int  sys_getpid(void) { return (int)S0(SYS_GETPID); }
void sys_yield(void) { S0(SYS_YIELD); }
void sys_sleep_ms(uint64_t ms) { S1(SYS_SLEEP_MS, ms); }
int  sys_thread_create(void (*fn)(void *), void *arg, void *st) { return (int)S3(SYS_THREAD_CREATE, fn, arg, st); }
NTOS_NORETURN void sys_thread_exit(void) { S0(SYS_THREAD_EXIT); for (;;) {} }
int  sys_futex_wait(volatile uint32_t *a, uint32_t e, uint64_t t) { return (int)S3(SYS_FUTEX_WAIT, a, e, t); }
int  sys_futex_wake(volatile uint32_t *a, int n) { return (int)S2(SYS_FUTEX_WAKE, a, n); }
int  sys_kill(int pid) { return (int)S1(SYS_KILL, pid); }
int  sys_pipe(int fds[2]) { return (int)S1(SYS_PIPE, fds); }
int  sys_spawn_ex(const char *path, const char *const *argv, const int fds[3]) { return (int)S3(SYS_SPAWN_EX, path, argv, fds); }
int  sys_wait_ex(int pid, int *status, uint64_t timeout_ms) { return (int)S3(SYS_WAIT_EX, pid, status, timeout_ms); }

void *sys_mmap(void *hint, size_t len, int prot)
{
    long r = S3(SYS_MMAP, hint, len, prot);
    return r < 0 ? 0 : (void *)r;
}
int  sys_munmap(void *addr, size_t len) { return (int)S2(SYS_MUNMAP, addr, len); }
const void *sys_map_file(int fd, uint64_t *len)
{
    long r = S2(SYS_MAP_FILE, fd, len);
    return r < 0 ? 0 : (const void *)r;
}

const void *ntos_map_file(const char *path, size_t *len)
{
    int fd = sys_open(path, NTOS_O_READ);
    if (fd < 0) return 0;
    uint64_t n = 0;
    const void *p = sys_map_file(fd, &n);
    sys_close(fd);                                        /* the mapping stays */
    if (p && len) *len = (size_t)n;
    return p;
}

/* gui/font.c provides ntos_font_init(); weak here so programs without the toolkit still link */
__attribute__((weak)) int ntos_font_init(const void *atlas, size_t len);
int ntos_font_load_shared(void)
{
    if (!ntos_font_init) return -NTOS_ENOSYS;
    size_t len = 0;
    const void *a = ntos_map_file("/sys/fonts/ui.fnt", &len);
    if (!a) return -NTOS_ENOENT;
    return ntos_font_init(a, len);
}

int  sys_open(const char *p, int fl) { return (int)S2(SYS_OPEN, p, fl); }
int  sys_close(int fd) { return (int)S1(SYS_CLOSE, fd); }
long sys_read(int fd, void *b, size_t n) { return S3(SYS_READ, fd, b, n); }
long sys_write(int fd, const void *b, size_t n) { return S3(SYS_WRITE, fd, b, n); }
long sys_seek(int fd, int64_t off, int wh) { return S3(SYS_SEEK, fd, off, wh); }
int  sys_stat(const char *p, struct ntos_stat *st) { return (int)S2(SYS_STAT, p, st); }
int  sys_readdir(int fd, struct ntos_dirent *e, size_t max) { return (int)S3(SYS_READDIR, fd, e, max); }
int  sys_mkdir(const char *p) { return (int)S1(SYS_MKDIR, p); }
int  sys_unlink(const char *p) { return (int)S1(SYS_UNLINK, p); }
int  sys_rename(const char *a, const char *b) { return (int)S2(SYS_RENAME, a, b); }
int  sys_chdir(const char *p) { return (int)S1(SYS_CHDIR, p); }
int  sys_getcwd(char *b, size_t n) { return (int)S2(SYS_GETCWD, b, n); }

uint64_t sys_time_ms(void) { return (uint64_t)S0(SYS_TIME_MS); }
uint64_t sys_rtc_time(void) { return (uint64_t)S0(SYS_RTC_TIME); }
void sys_debug_log(const char *s) { S2(SYS_DEBUG_LOG, s, strlen(s)); }
int  sys_sysinfo(struct ntos_sysinfo *si) { return (int)S1(SYS_SYSINFO, si); }
int  sys_random(void *b, size_t n) { return (int)S2(SYS_RANDOM, b, n); }
int  sys_statfs(const char *p, struct ntos_statfs *o) { return (int)S2(SYS_STATFS, p, o); }
int  sys_ramdrive_create(const char *n, uint64_t sz, uint32_t fl) { return (int)S3(SYS_RAMDRIVE_CREATE, n, sz, fl); }
int  sys_ramdrive_destroy(const char *n) { return (int)S1(SYS_RAMDRIVE_DESTROY, n); }
int  sys_ramdrive_list(struct ntos_statfs *o, int max) { return (int)S2(SYS_RAMDRIVE_LIST, o, max); }

/* ---- network ------------------------------------------------------------------------------------------ */
int  sys_socket(int type) { return (int)S1(SYS_SOCKET, type); }
int  sys_connect(int fd, uint32_t ip, uint16_t port) { return (int)S3(SYS_CONNECT, fd, ip, port); }
int  sys_bind(int fd, uint32_t ip, uint16_t port) { return (int)S3(SYS_BIND, fd, ip, port); }
int  sys_listen(int fd, int backlog) { return (int)S2(SYS_LISTEN, fd, backlog); }
int  sys_accept(int fd, uint32_t *ip, uint16_t *port) { return (int)S3(SYS_ACCEPT, fd, ip, port); }
long sys_send(int fd, const void *b, size_t n, int fl) { return sys_call6(SYS_SEND, fd, (long)b, (long)n, fl, 0, 0); }
long sys_recv(int fd, void *b, size_t n, int fl) { return sys_call6(SYS_RECV, fd, (long)b, (long)n, fl, 0, 0); }
long sys_sendto(int fd, const void *b, size_t n, int fl, uint32_t ip, uint16_t port) { return sys_call6(SYS_SENDTO, fd, (long)b, (long)n, fl, ip, port); }
long sys_recvfrom(int fd, void *b, size_t n, int fl, uint32_t *ip, uint16_t *port) { return sys_call6(SYS_RECVFROM, fd, (long)b, (long)n, fl, (long)ip, (long)port); }
int  sys_dns_resolve(const char *host, uint32_t *ip) { return (int)S2(SYS_DNS_RESOLVE, host, ip); }
int  sys_net_info(struct ntos_net_info *ni) { return (int)S1(SYS_NET_INFO, ni); }
int  sys_poll(struct ntos_pollfd *fds, int n, int64_t timeout_ms) { return (int)S3(SYS_POLL, fds, n, timeout_ms); }
int  sys_shutdown(int fd, int how) { return (int)S2(SYS_SHUTDOWN, fd, how); }
int  sys_ping(uint32_t ip, uint16_t seq, uint16_t len, uint32_t timeout_ms, uint32_t *rtt)
{ return (int)sys_call6(SYS_PING, ip, ((long)seq << 16) | len, timeout_ms, (long)rtt, 0, 0); }

int  sys_kbd_layout(const char *set, char *cur, size_t n) { return (int)S3(SYS_KBD_LAYOUT, set, cur, n); }
int  sys_power(int action) { return (int)S1(SYS_POWER, action); }      /* NTOS_POWER_OFF / NTOS_POWER_RESTART; returns only on failure */

/* audio: the mixer takes s16le PCM at 8000..48000 Hz, 1 or 2 channels; writes block (about 100 ms of buffering) */
int  sys_audio_open(uint32_t rate, int channels) { return (int)S2(SYS_AUDIO_OPEN, rate, channels); }
long sys_audio_write(int fd, const void *buf, size_t n) { return (long)S3(SYS_AUDIO_WRITE, fd, buf, n); }
int  sys_audio_volume(int fd, int percent) { return (int)S2(SYS_AUDIO_VOLUME, fd, percent); }   /* fd -1 = master */
int  sys_audio_status(int fd, struct ntos_audio_status *st) { return (int)S2(SYS_AUDIO_STATUS, fd, st); }
int  sys_audio_capture(uint32_t rate, int channels) { return (int)S2(SYS_AUDIO_CAPTURE, rate, channels); }
long sys_audio_read(int fd, void *buf, size_t n) { return (long)S3(SYS_AUDIO_READ, fd, buf, n); }
int  sys_audio_volume_get(int fd) { return (int)S2(SYS_AUDIO_VOLUME, fd, NTOS_AUDIO_VOLUME_GET); }
int  sys_net_config(const struct ntos_net_config *c) { return (int)S1(SYS_NET_CONFIG, c); }
int  sys_time_config(const struct ntos_time_config *set, struct ntos_time_config *get) { return (int)S2(SYS_TIME_CONFIG, set, get); }
int  sys_rtc_set(uint64_t utc, int flags) { return (int)S2(SYS_RTC_SET, utc, flags); }
int  sys_input_config(const struct ntos_input_config *set, struct ntos_input_config *get) { return (int)S2(SYS_INPUT_CONFIG, set, get); }
uint64_t sys_input_idle(int keep_awake) { return (uint64_t)S1(SYS_INPUT_IDLE, keep_awake); }
int  sys_sync(void) { return (int)S0(SYS_SYNC); }
int  sys_fsck(const char *mount, struct ntos_fsck *out) { return (int)S2(SYS_FSCK, mount, out); }
int64_t sys_klog_read(void *buf, size_t len, uint64_t offset) { return (int64_t)S3(SYS_KLOG_READ, buf, len, offset); }
int  sys_dev_list(struct ntos_dev_info *out, int max) { return (int)S2(SYS_DEV_LIST, out, max); }
int  sys_proc_list(struct ntos_proc_info *out, int max) { return (int)S2(SYS_PROC_LIST, out, max); }
int  sys_persist_status(struct ntos_persist_status *st) { return (int)S1(SYS_PERSIST_STATUS, st); }

/* ---- threads and locks -------------------------------------------------------------------------------- */
struct tstart { void (*fn)(void *); void *arg; };

static void thread_tramp(void *p)
{
    struct tstart t = *(struct tstart *)p;
    t.fn(t.arg);
    sys_thread_exit();
}

int thread_start(void (*fn)(void *), void *arg, size_t stack_size)
{
    if (stack_size < 16384) stack_size = 16384;
    char *stack = sys_mmap(0, stack_size, NTOS_PROT_READ | NTOS_PROT_WRITE);
    if (!stack) return -NTOS_ENOMEM;
    struct tstart *ts = (struct tstart *)(stack + stack_size - 64);
    ts->fn = fn;
    ts->arg = arg;
    int r = sys_thread_create(thread_tramp, ts, stack + stack_size - 128);
    if (r < 0) sys_munmap(stack, stack_size);
    return r;
}

/* Drepper's futex mutex: 0 unlocked, 1 locked, 2 locked with waiters */
void ntos_mutex_lock(ntos_mutex *m)
{
    uint32_t c = 0;
    if (__atomic_compare_exchange_n(&m->v, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (c != 2) c = __atomic_exchange_n(&m->v, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
        sys_futex_wait(&m->v, 2, 0);
        c = __atomic_exchange_n(&m->v, 2, __ATOMIC_ACQUIRE);
    }
}

void ntos_mutex_unlock(ntos_mutex *m)
{
    if (__atomic_exchange_n(&m->v, 0, __ATOMIC_RELEASE) == 2) sys_futex_wake(&m->v, 1);
}
