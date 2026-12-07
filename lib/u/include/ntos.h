/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS user runtime: system call wrappers. All return >= 0 on success or -NTOS_Exxx. */
#ifndef NTOS_U_NTOS_H
#define NTOS_U_NTOS_H

#include <ntos/types.h>
#include <ntos/syscall.h>
#include <ntos/gfx.h>          /* NTOS_TIMEOUT_INFINITE */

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
int  sys_pipe(int fds[2]);                                           /* fds[0] read end, fds[1] write end */
int  sys_spawn_ex(const char *path, const char *const *argv, const int fds[3]);   /* child fd i = dup of fds[i]; -1 = inherit */
int  sys_wait_ex(int pid, int *status, uint64_t timeout_ms);         /* 0 = still running at the timeout; NTOS_TIMEOUT_INFINITE blocks */

void *sys_mmap(void *hint, size_t len, int prot);       /* NULL on failure */
int  sys_munmap(void *addr, size_t len);
/* Zero-copy read-only view of a whole /sys file (SYS_MAP_FILE): NULL on failure, *len gets the size.
 * ntos_map_file() opens, maps and closes in one go; unmap with sys_munmap(page-aligned base, len). */
const void *sys_map_file(int fd, uint64_t *len);
const void *ntos_map_file(const char *path, size_t *len);

/* Shared UI font atlas (/sys/fonts/ui.fnt, generated at build time). ntos_font_load_shared() maps it and
 * hands it to gui/font.c through ntos_font_init(atlas, len) (0 or -NTOS_EINVAL). If the program does not
 * link gui/font.c with that entry point, the call is a no-op returning -NTOS_ENOSYS. */
int  ntos_font_load_shared(void);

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
/* RAM drives (see <ntos/syscall.h>) */
int  sys_statfs(const char *path, struct ntos_statfs *out);
int  sys_ramdrive_create(const char *name, uint64_t size, uint32_t flags);
int  sys_ramdrive_destroy(const char *name);
int  sys_ramdrive_list(struct ntos_statfs *out, int max);

/* network (IPv4; ip_be = address bytes in network order as one uint32, ports in host order) */
int  sys_socket(int type);                                           /* 1 = TCP, 2 = UDP -> fd (also usable with sys_read/sys_write/sys_close) */
int  sys_connect(int fd, uint32_t ip_be, uint16_t port);
int  sys_bind(int fd, uint32_t ip_be, uint16_t port);
int  sys_listen(int fd, int backlog);
int64_t sys_klog_read(void *buf, size_t len, uint64_t offset);   /* kernel log bytes from an absolute offset; len 0 = total bytes written since boot */
int  sys_accept(int fd, uint32_t *ip_be, uint16_t *port);            /* -> new fd */
long sys_send(int fd, const void *buf, size_t n, int flags);
long sys_recv(int fd, void *buf, size_t n, int flags);               /* 0 = EOF */
long sys_sendto(int fd, const void *buf, size_t n, int flags, uint32_t ip_be, uint16_t port);
long sys_recvfrom(int fd, void *buf, size_t n, int flags, uint32_t *ip_be, uint16_t *port);
int  sys_dns_resolve(const char *host, uint32_t *ip_be);
int  sys_net_info(struct ntos_net_info *ni);
int  sys_poll(struct ntos_pollfd *fds, int n, int64_t timeout_ms);   /* -> ready count; timeout < 0 = forever */
int  sys_shutdown(int fd, int how);
int  sys_kbd_layout(const char *set, char *cur, size_t n);          /* set: layout name or NULL; cur (>= NTOS_KBD_LAYOUT_MAX bytes) gets the active name or NULL */
int  sys_power(int action);                                         /* NTOS_POWER_OFF / _RESTART: does not return on success */
int  sys_audio_open(uint32_t rate, int channels);                  /* -> fd (also sys_write/sys_close) */
long sys_audio_write(int fd, const void *buf, size_t n);            /* whole frames; blocks until queued */
int  sys_audio_volume(int fd, int percent);                         /* fd -1 = master volume; 0..100 */
int  sys_audio_status(int fd, struct ntos_audio_status *st);       /* position/room for A/V sync, never blocks */
int  sys_audio_capture(uint32_t rate, int channels);               /* -> fd; rate must be 48000; the default input records while it is open */
long sys_audio_read(int fd, void *buf, size_t n);                  /* whole frames from a capture fd; blocks until at least one */
int  sys_audio_volume_get(int fd);                                  /* fd -1 = master; percent, or -ENODEV */
int  sys_net_config(const struct ntos_net_config *c);              /* DHCP or static for eth0 (not saved) */
#include <netconf.h>                                                /* network.conf text (lib/netconf.c) */
int  sys_time_config(const struct ntos_time_config *set, struct ntos_time_config *get);   /* time zone, RTC in local time */
int  sys_rtc_set(uint64_t utc, int flags);                          /* NTOS_RTC_HW: also write the hardware clock */
int  sys_input_config(const struct ntos_input_config *set, struct ntos_input_config *get); /* mouse speed, buttons, wheel */
uint64_t sys_input_idle(int keep_awake);   /* ms since the last key/mouse input; keep_awake 1 counts as input now */
int  sys_fsck(const char *mount, struct ntos_fsck *out);              /* read-only check of the FAT volume at mount ("/disk", "/usb"); 0 even when problems were found (see out->problems), -ENOENT, -EBUSY, -ENOMEM, -EIO (out->flags INCOMPLETE) */
int  sys_sync(void);                                                /* flush disks (and pending /config writes); 0, or a negative error if a background save or a disk sync failed since the last call */
int  sys_persist_status(struct ntos_persist_status *st);
/* lib/u/timesync.c: SNTP query (server NULL = pool.ntp.org), corrects NTOS's clock only. 0 or -errno; *delta = s moved */
int  ntos_time_sync(const char *server, int timeout_ms, int64_t *delta_out);
#include <prefs.h>                                                  /* key=value /config files (lib/prefs.c) */
int  sys_dev_list(struct ntos_dev_info *out, int max);              /* PCI devices + drivers, disks -> count */
int  sys_proc_list(struct ntos_proc_info *out, int max);            /* idle time, then every process -> count */
#include <devnames.h>                                               /* readable device names (lib/devnames.c) */
int  sys_ping(uint32_t ip_be, uint16_t seq, uint16_t payload_len, uint32_t timeout_ms, uint32_t *rtt_ms);

/* threads: start fn(arg) on a new stack (mmap'd, never freed); returns tid or -errno */
int  thread_start(void (*fn)(void *), void *arg, size_t stack_size);

/* futex mutex */
typedef struct { volatile uint32_t v; } ntos_mutex;      /* zero-initialised = unlocked */
void ntos_mutex_lock(ntos_mutex *m);
void ntos_mutex_unlock(ntos_mutex *m);

#endif
