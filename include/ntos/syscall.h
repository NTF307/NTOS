/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS system call ABI. FROZEN interface: numbers are never reused; add new
 * calls at the end of their block.
 *
 * Invocation: the `syscall` instruction.
 *   rax = call number
 *   args: rdi, rsi, rdx, r10, r8, r9
 *   return: rax  (>= 0 success, < 0 is -NTOS_Exxx)
 *   clobbered: rcx, r11 (by the instruction itself); all others preserved
 *
 * User programs: static ELF64, linked at NTOS_USER_BASE, entry
 *   void _start(int argc, char **argv)
 *   entered exactly as if called (System V ABI): rdi = argc, rsi = argv,
 *   a zero return address on top of the stack, so rsp % 16 == 8 at entry.
 *   _start must never return; it calls SYS_EXIT.
 */
#ifndef NTOS_SYSCALL_H
#define NTOS_SYSCALL_H

#include <ntos/types.h>
#include <ntos/netcfg.h>    /* struct ntos_net_info, ntos_net_config */
#include <ntos/sysconf.h>   /* struct ntos_time_config, ntos_input_config */

#define NTOS_USER_BASE  0x0000000000400000ull
#define NTOS_USER_TOP   0x00007FFFFFFFF000ull

enum ntos_syscall {
    /* process / thread: 0x00 */
    SYS_EXIT          = 0x00,  /* (int code) */
    SYS_SPAWN         = 0x01,  /* (const char *path, const char *const *argv) -> pid */
    SYS_WAIT          = 0x02,  /* (int pid, int *status) -> pid */
    SYS_GETPID        = 0x03,
    SYS_YIELD         = 0x04,
    SYS_SLEEP_MS      = 0x05,  /* (uint64 ms) */
    SYS_THREAD_CREATE = 0x06,  /* (void (*fn)(void *), void *arg, void *stack_top) -> tid */
    SYS_THREAD_EXIT   = 0x07,
    SYS_FUTEX_WAIT    = 0x08,  /* (uint32 *addr, uint32 expected, uint64 timeout_ms) */
    SYS_FUTEX_WAKE    = 0x09,  /* (uint32 *addr, int count) */
    SYS_KILL          = 0x0A,  /* (int pid) */
    SYS_SPAWN_EX      = 0x0B,  /* (const char *path, const char *const *argv, const int32 fds[3]) -> pid:
                                  child fd i (0=stdin 1=stdout 2=stderr) is a dup of fds[i]; -1 = inherit */
    SYS_WAIT_EX       = 0x0C,  /* (int pid, int *status, uint64 timeout_ms) -> pid, or 0 if the child is
                                  still running at timeout; NTOS_TIMEOUT_INFINITE blocks (= SYS_WAIT) */

    /* memory: 0x10 */
    SYS_MMAP          = 0x10,  /* (void *hint, size_t len, int prot) -> addr */
    SYS_MUNMAP        = 0x11,  /* (void *addr, size_t len) */
    SYS_MAP_FILE      = 0x12,  /* (int fd, uint64 *len_out) -> const void *: whole file, read-only,
                                  zero-copy; only files under /sys (else -EINVAL, bad fd -EBADF).
                                  Returns the file's first byte (covering pages are mapped);
                                  release with SYS_MUNMAP of that page range or on exit. */

    /* files: 0x20 (paths are absolute or relative to cwd; / is RAM fs, /sys is ramdisk) */
    SYS_OPEN          = 0x20,  /* (const char *path, int flags) -> fd */
    SYS_CLOSE         = 0x21,
    SYS_READ          = 0x22,  /* (int fd, void *buf, size_t n) */
    SYS_WRITE         = 0x23,  /* (int fd, const void *buf, size_t n) */
    SYS_SEEK          = 0x24,  /* (int fd, int64 off, int whence) -> new offset */
    SYS_STAT          = 0x25,  /* (const char *path, struct ntos_stat *st) */
    SYS_READDIR       = 0x26,  /* (int fd, struct ntos_dirent *ents, size_t max) -> count */
    SYS_MKDIR         = 0x27,
    SYS_UNLINK        = 0x28,
    SYS_RENAME        = 0x29,
    SYS_CHDIR         = 0x2A,
    SYS_GETCWD        = 0x2B,  /* (char *buf, size_t n) */
    SYS_PIPE          = 0x2C,  /* (int32 fds[2]) -> 0: fds[0] read end, fds[1] write end. 4 KiB ring;
                                  read returns 0 (EOF) once all writers closed; write with no readers
                                  -> -EPIPE; both ends work with SYS_POLL */
    /* 0x2D reserved (SYS_DUP) */
    SYS_STATFS        = 0x2E,  /* (const char *path, struct ntos_statfs *out): the drive holding path */
    SYS_RAMDRIVE_CREATE = 0x2F, /* (const char *name, uint64 size_bytes, uint32 flags: NTOS_RD_*) -> 0.
                                  Mounts a new RAM drive at /ram/<name> (name: 1..15 of [a-z0-9_-]).
                                  With NTOS_RD_RESIZE, changes the size of an existing drive instead
                                  (any drive: "root", "home" or a user drive); never below its use.
                                  -EEXIST, -ENOENT, -ENOSPC (over the RAM-drive budget), -ENOMEM
                                  (reserve: not enough free RAM), -EINVAL */
    SYS_RAMDRIVE_DESTROY = 0x30, /* (const char *name) -> 0: unmounts a user drive and frees all its
                                  files; -EBUSY while any of its files is open, -EPERM for root/home */
    SYS_RAMDRIVE_LIST = 0x31,  /* (struct ntos_statfs *out, int max) -> count: every drive, mount order */
    SYS_POWER         = 0x32,  /* (int action: NTOS_POWER_OFF | NTOS_POWER_RESTART) -> does not return on success;
                                  -EINVAL: unknown action; -EIO: the machine neither powered off nor reset
                                  (the kernel logs why; the caller may halt). The desktop asks windows to close first */
    SYS_KBD_LAYOUT    = 0x33,  /* (const char *set_name or NULL, char *cur_out or NULL, size_t cur_len) -> 0.
                                  Live keyboard layout for PS/2 and USB: "us" "uk" "de" "fr" "es" "it" "se" "no" "dk".
                                  cur_out is checked first: -EINVAL if cur_len < NTOS_KBD_LAYOUT_MAX (nothing changes).
                                  Non-NULL set_name selects a layout (-ENOENT: unknown, nothing changes); non-NULL
                                  cur_out then receives the active name, NUL-terminated. Both NULL = no-op */
    SYS_SYNC          = 0x34,  /* () -> 0, or -err: flush every writable disk volume and block device; negative if a save or sync failed since the last call (reported once) */
    SYS_PERSIST_STATUS = 0x35, /* (struct ntos_persist_status *out) -> 0: is /config being saved to disk */

    /* time / misc: 0x40 */
    SYS_TIME_MS       = 0x40,  /* monotonic ms since boot */
    SYS_RTC_TIME      = 0x41,  /* wall clock, unix seconds */
    SYS_DEBUG_LOG     = 0x42,  /* (const char *s, size_t n) -> serial/kernel log */
    SYS_SYSINFO       = 0x43,  /* (struct ntos_sysinfo *) */
    SYS_RANDOM        = 0x44,  /* (void *buf, size_t n): RDRAND/RDSEED + entropy pool */
    SYS_TIME_CONFIG   = 0x45,  /* (const struct ntos_time_config *set or NULL, struct ntos_time_config *get or NULL) -> 0.
                                  Time zone and how the hardware clock is kept. Not saved: Settings keeps /config/time.conf */
    SYS_RTC_SET       = 0x46,  /* (uint64 unix seconds UTC, int flags) -> 0: corrects the system clock. With
                                  NTOS_RTC_HW also writes the PC's hardware clock (in UTC or local time, as configured);
                                  without it only NTOS's own clock is adjusted, until restart (internet time does this,
                                  so another OS sharing the hardware clock is never disturbed). SYS_RTC_TIME is UTC */
    SYS_DEV_LIST      = 0x48,  /* (struct ntos_dev_info *out, int max) -> count: PCI devices (and their drivers), disks */
    SYS_PROC_LIST     = 0x49,  /* (struct ntos_proc_info *out, int max) -> count. Entry 0 is the idle time (pid 0,
                                  "idle", cpu_ms summed over every CPU), then every process. Task manager, `ps` */
    SYS_MEDIA_LIST    = 0x4A,  /* (struct ntos_media_info *out, int max) -> count: removable media (USB sticks, card-reader slots), oldest first.
                                  Media removed in the last ~30 s stay listed with NTOS_MEDIA_GONE so the shell can name them in a toast */
    SYS_MEDIA_EJECT   = 0x4B,  /* (const char *mount, e.g. "/usb") -> 0: flushes, unmounts and releases the medium ("safe to remove").
                                  -EBUSY (nothing is changed) while a file on the medium is open: close it and try again.
                                  Only mount points SYS_MEDIA_LIST reports; -ENOENT otherwise. The medium is not mounted again until it is
                                  unplugged and plugged in again (a floppy: until the disk is changed).
                                  "/disk" works when SYS_MEDIA_LIST reports it (NTOS_MEDIA_BOOT): returns 0 at once, the entry gets
                                  NTOS_MEDIA_BUSY while the /config and /home queue is written to the disk (minutes on a floppy), then /disk
                                  is unmounted, NTOS_MEDIA_BUSY goes away and the EJECTED event says "safe to remove". Saves made afterwards
                                  wait until the disk is back (SYS_PERSIST_STATUS: state 3, pending > 0). -EBUSY while an eject of the boot
                                  disk is already running.
                                  Second argument, flags: NTOS_MEDIA_EJECT_CANCEL with "/disk" cancels a running NTOS-disk eject: returns 0,
                                  BUSY goes away, /disk stays mounted, an EJECT_FAILED event is sent; -ENOENT if none is running. The kernel
                                  also gives up by itself when the queued saves make no progress for 60 s (queue length unchanged and nothing
                                  written), with the same result. Cancelling or giving up never loses a save: what is queued is written as usual */
    SYS_INPUT_CONFIG  = 0x47,  /* (const struct ntos_input_config *set or NULL, struct ntos_input_config *get or NULL)
                                  -> 0: pointer speed, acceleration, left-handed buttons, scroll direction */
    SYS_INPUT_IDLE    = 0x4C,  /* (int keep_awake) -> ms since the last keyboard or mouse event from any device (or since
                                  boot). keep_awake 1 counts as input now: a video player calls it while playing so the
                                  screen does not lock. The desktop locks after the time set in Settings > Lock screen */
    SYS_KLOG_READ     = 0x4E,  /* (void *buf, size_t len, uint64 offset) -> bytes copied: the kernel log (what the serial port shows;
                                  dmesg). `offset` counts bytes from the first one printed at boot; the ring keeps the last
                                  NTOS_KLOG_SIZE, an offset older than that starts at the oldest byte kept. len 0 (buf may be NULL):
                                  returns the total number of bytes written since boot, so a reader computes where the ring starts
                                  (total - NTOS_KLOG_SIZE, or 0) and loops until the total it first saw. Anyone may call it */
    SYS_MEDIA_STORE   = 0x4D,  /* (const char *mount, e.g. "/usb") -> 0: NTOS runs from a CD and `mount` is a writable FAT stick without NTOSCFG.TXT: writes NTOSCFG.TXT to it and makes it the NTOS disk (/disk, the settings store: /config is loaded from it and saved to it). -ENOENT: not a listed, mounted medium; -EINVAL: NTOS did not start from a CD, or the medium is the NTOS disk already; -EPERM: write protected; -EBUSY: a file on it is open. The entry then has NTOS_MEDIA_BOOT and mount "/disk"; the INSERTED event is not repeated. */
    SYS_FSCK          = 0x4F,  /* (const char *mount, e.g. "/disk" or "/usb", struct ntos_fsck *out) -> 0: the FAT volume mounted there was checked,
                                  READ ONLY (it never writes; the check sees what the volume's cache holds, so unsynced saves count as done). 0 also when
                                  problems were found: look at out->problems and out->flags. -ENOENT: not a mounted FAT volume (RAM drives, ISO
                                  volumes and unknown names); -EBUSY: a check of that volume is running; -ENOMEM: no memory for the check;
                                  -EIO: the volume went away or could not be read (out->flags has NTOS_FSCK_INCOMPLETE and the counters are partial).
                                  The volume is locked while it runs, so other access to it waits (a few hundred ms for a floppy, seconds for a
                                  large USB stick) */

    /* GUI: 0x60 (see gfx.h) */
    SYS_WIN_CREATE    = 0x60,  /* (const struct ntos_win_desc *) -> window id */
    SYS_WIN_DESTROY   = 0x61,
    SYS_WIN_SURFACE   = 0x62,  /* (int win, struct ntos_surface *out): maps pixel buffer */
    SYS_WIN_PRESENT   = 0x63,  /* (int win, const struct ntos_rect *dirty, int n) */
    SYS_WIN_EVENT     = 0x64,  /* (struct ntos_event *ev, uint64 timeout_ms) -> 1/0: next event
                                  for any window of the caller; 0 = poll, NTOS_TIMEOUT_INFINITE = block */
    SYS_WIN_SET       = 0x65,  /* (int win, int prop, uint64 value) title/size/pos/flags */
    SYS_SCREEN_INFO   = 0x66,  /* (struct ntos_screen_info *) */
    SYS_CLIPBOARD_SET = 0x67,  /* (const char *utf8, size_t n): max 64 KiB */
    SYS_CLIPBOARD_GET = 0x68,  /* (char *buf, size_t n) -> full length; copies min(n, len) */
    /* privileged: only the desktop shell (the process running /sys/bin/desktop) */
    SYS_WIN_LIST      = 0x69,  /* (struct ntos_win_info *out, int max) -> count, bottom..top */
    SYS_WIN_ACTIVATE  = 0x6A,  /* (int win): restore if minimised, raise, focus */
    SYS_WIN_MINIMIZE  = 0x6B,  /* (int win) */
    SYS_WIN_CLOSE_REQ = 0x6C,  /* (int win): sends NTOS_EV_CLOSE to its owner */
    SYS_WIN_WORK_AREA = 0x6D,  /* (const struct ntos_rect *r): maximise target */
    SYS_DISPLAY_MODES = 0x6E,  /* (struct ntos_display_mode *out, int max) -> count of modes the display driver can set
                                  live (largest first), or -ENODEV: firmware framebuffer only (mode fixed at boot) */
    SYS_DISPLAY_SET   = 0x6F,  /* (uint32 width, uint32 height) -> 0: switches now; every window gets NTOS_EV_RESIZE
                                  as needed and the desktop window is resized to the new screen.
                                  -ENODEV: no driver; -EINVAL: not a listed mode; -ENOMEM: no memory for buffers */
    SYS_SCREEN_GRAB   = 0x70,  /* privileged (desktop shell): (uint32 *out, size_t max_pixels) -> width << 16 | height:
                                  copies what is on screen now, ARGB, rows packed. -ENOMEM: max_pixels too small */

    /* network: 0x80 (BSD-like, IPv4 first) */
    SYS_SOCKET        = 0x80,  /* (int type: 1=TCP 2=UDP) -> fd */
    SYS_CONNECT       = 0x81,  /* (int fd, uint32 ip_be, uint16 port) */
    SYS_BIND          = 0x82,
    SYS_LISTEN        = 0x83,
    SYS_ACCEPT        = 0x84,  /* (int fd, uint32 *ip_be, uint16 *port) -> new fd; pointers may be NULL */
    SYS_SEND          = 0x85,  /* (int fd, const void *, size_t, int flags) */
    SYS_RECV          = 0x86,
    SYS_SENDTO        = 0x87,  /* (int fd, const void *, size_t, int flags, uint32 ip_be, uint16 port) */
    SYS_RECVFROM      = 0x88,  /* (int fd, void *, size_t, int flags, uint32 *ip_be, uint16 *port) */
    SYS_DNS_RESOLVE   = 0x89,  /* (const char *host, uint32 *ip_be) */
    SYS_NET_INFO      = 0x8A,  /* (struct ntos_net_info *) */
    SYS_POLL          = 0x8B,  /* (struct ntos_pollfd *, int n, int64 timeout_ms) -> ready count */
    SYS_SHUTDOWN      = 0x8C,  /* (int fd, int how: NTOS_SHUT_*) */
    SYS_PING          = 0x8D,  /* (uint32 ip_be, uint32 seq_and_len, uint32 timeout_ms, uint32 *rtt_ms_out)
                                  -> 0 on reply, -ETIMEDOUT, -EHOSTUNREACH (no address/route).
                                  Blocking, one ICMP echo per call; callers are serialised.
                                  seq_and_len = seq << 16 | payload_len (0..1400, 0 = 32 bytes) */
    SYS_NET_CONFIG    = 0x8E,  /* (const struct ntos_net_config *) -> 0. DHCP or a static address for eth0, applied now
                                  (or when the link first comes up). -EINVAL: unknown mode, static without an ip,
                                  or a mask that is not contiguous. Not saved: the GUI keeps /config/network.conf */

    /* audio: 0xA0 */
    SYS_AUDIO_OPEN    = 0xA0,  /* (uint32 rate, uint8 channels) -> fd, s16le PCM. -ENODEV: no sound device;
                                  -EINVAL: rate outside 8000..48000 or channels not 1/2; -EMFILE: 8 streams open */
    SYS_AUDIO_WRITE   = 0xA1,  /* (fd, buf, bytes) -> bytes queued (whole frames). Blocks while the ~100 ms ring is
                                  full; write at most status.room frames to never block */
    SYS_AUDIO_VOLUME  = 0xA2,  /* (fd or -1 for master, percent 0..100) -> 0; percent NTOS_AUDIO_VOLUME_GET -> the
                                  current percent. -ENODEV: no sound device (master) */
    SYS_AUDIO_STATUS  = 0xA3,  /* (fd, struct ntos_audio_status *out) -> 0. For A/V sync and non-blocking feeding */
    SYS_AUDIO_CAPTURE = 0xA4,  /* (uint32 rate, uint8 channels) -> fd, s16le PCM from the default input. rate must be 48000,
                                  channels 1/2: else -EINVAL. -ENODEV: no capture device; -EBUSY: a capture fd is already
                                  open. The device records while the fd is open */
    SYS_AUDIO_READ    = 0xA5,  /* (fd, buf, bytes) -> bytes (whole frames). Blocks until at least one frame is there; the
                                  kernel keeps ~100 ms and drops the oldest on overflow. Capture fds only (-EBADF) */
};

/* SYS_AUDIO_STATUS. Frames are in the stream's own rate. The stream position (what is audible now, give or take
 * one device period, ~10 ms) is played; written - played - queued = 0 always holds. A stream below 48 kHz keeps its
 * last frame queued (the resampler needs the next one to interpolate) until more data arrives or it is closed.
 * On a capture fd: written = frames captured, played = frames read by the app, queued = waiting to be read, room = 0,
 * capacity = ring size (4800), rate = 48000. (A count of frames dropped on overflow is future work.)
 * SYS_AUDIO_VOLUME on a capture fd returns -EINVAL for now. */
struct ntos_audio_status {
    uint64_t played;      /* frames the mixer has consumed since open */
    uint64_t written;     /* frames queued by the app since open */
    uint32_t queued;      /* written - played: still in the ring */
    uint32_t room;        /* frames that can be written now without blocking */
    uint32_t capacity;    /* ring size in frames (rate / 10) */
    uint32_t rate;        /* the stream's sample rate */
};

/* SYS_POWER actions */
#define NTOS_POWER_OFF     0
#define NTOS_POWER_RESTART 1

#define NTOS_KBD_LAYOUT_MAX 16   /* SYS_KBD_LAYOUT name buffer, NUL included */

#define NTOS_KLOG_SIZE 262144   /* SYS_KLOG_READ: bytes of log the kernel keeps */

/* SYS_OPEN flags */
#define NTOS_O_READ    0x1
#define NTOS_O_WRITE   0x2
#define NTOS_O_CREATE  0x4
#define NTOS_O_TRUNC   0x8
#define NTOS_O_APPEND  0x10
#define NTOS_O_DIR     0x20

/* SYS_MMAP prot */
#define NTOS_PROT_READ  0x1
#define NTOS_PROT_WRITE 0x2
#define NTOS_PROT_EXEC  0x4

struct ntos_stat {
    uint64_t size;
    uint32_t mode;      /* NTOS_S_DIR | NTOS_S_FILE, NTOS_S_RO */
    uint32_t reserved;
    uint64_t mtime;     /* unix seconds */
};
#define NTOS_S_FILE 0x1
#define NTOS_S_DIR  0x2
#define NTOS_S_RO   0x4

/* RAM drives (SYS_STATFS / SYS_RAMDRIVE_*). Sizes are bytes; usage is counted in 4 KiB pages
 * plus a small per-file/directory overhead. Drives are on demand (RAM is taken as files grow)
 * unless created with NTOS_RD_RESERVE, which sets the whole size aside immediately. The sum of
 * all drive sizes is capped at 3/4 of physical RAM. */
#define NTOS_RD_RESERVE 0x1
#define NTOS_RD_RESIZE  0x2

#define NTOS_FS_RAM       0x1   /* writable RAM drive */
#define NTOS_FS_RO        0x2   /* read-only (/sys) */
#define NTOS_FS_RESERVED  0x4   /* whole size set aside */
#define NTOS_FS_USER      0x8   /* user-created: can be destroyed */
#define NTOS_FS_DISK      0x10  /* backed by a block device (FAT): survives reboot */

/* SYS_FSCK */
struct ntos_fsck {                 /* result; zeroed first */
    uint32_t fat_type;             /* 12, 16 or 32 */
    uint32_t clusters;             /* data clusters on the volume */
    uint32_t files, dirs;          /* entries reached from the root */
    uint32_t used_clusters;        /* clusters reached by an entry */
    uint32_t bad_marked;           /* clusters marked bad in the FAT (information, not a problem) */
    uint32_t lost_clusters;        /* allocated in the FAT but reached by no entry */
    uint32_t cross_links;          /* clusters claimed by more than one entry (a shared first cluster or a chain joining another) */
    uint32_t bad_chains;           /* entries whose chain leaves the volume, loops, or runs into a free or bad cluster */
    uint32_t size_mismatch;        /* files whose chain length does not match the size field (too short: data lost; too long: space wasted) */
    uint32_t fat_diff;             /* sectors where FAT copy 2 differs from copy 1 (0 with one FAT) */
    uint32_t problems;             /* lost + cross_links + bad_chains + size_mismatch + fat_diff: 0 = clean */
    uint32_t flags;                /* NTOS_FSCK_* */
    uint32_t reserved[4];
};
#define NTOS_FSCK_INCOMPLETE 0x1   /* the walk stopped early (I/O error, broken directory chain, too deep): counters are partial, "lost" is not reported */
#define NTOS_FSCK_DIRTY      0x2   /* the volume's "not cleanly unmounted" bit is set (information) */
#define NTOS_FSCK_READONLY   0x4   /* the volume is mounted read-only */

/* SYS_PERSIST_STATUS */
enum { NTOS_PERSIST_NONE = 0, NTOS_PERSIST_OK = 1, NTOS_PERSIST_RO = 2, NTOS_PERSIST_ERROR = 3 };
enum { NTOS_HOME_OFF = 0, NTOS_HOME_ON = 1, NTOS_HOME_RESTORING = 2, NTOS_HOME_FULL = 3, NTOS_HOME_ERROR = 4 };
struct ntos_persist_status {
    uint32_t state;        /* NTOS_PERSIST_*: NONE = no boot volume found, /config is RAM only */
    uint32_t pending;      /* /config and /home changes queued but not on the disk yet (write-behind); 0 = everything is saved */
    uint64_t bytes_free;   /* on the volume that holds /config */
    char     dev_name[16]; /* e.g. "fd0", "ata0", "ahci0p1" */
    uint32_t home_state;   /* NTOS_HOME_*: saving /home needs "home=1" in /config/storage.conf (cap=<KiB> limits it) */
    uint32_t home_files;   /* files saved under /disk/HOME (while RESTORING: counted so far) */
    uint64_t home_bytes;   /* bytes saved under /disk/HOME */
    uint64_t home_cap;     /* effective limit in bytes (the cap, or less when the disk is nearly full; 0 = off) */
    uint32_t save_failed;  /* bit 0 (1): the last save of /config to the disk failed; bit 1 (2): the last /home save failed or the disk is full
                            * (home_state says which: NTOS_HOME_ERROR or NTOS_HOME_FULL). Never set for a disk that was taken away. A bit goes
                            * back to 0 after a good save of that part */
    uint32_t reserved;
};

struct ntos_statfs {
    uint64_t total, used, free;   /* free = what can still be written right now (also limited by RAM) */
    uint32_t flags;               /* NTOS_FS_* */
    uint32_t reserved;
    char     name[16];            /* "root", "sys", "home", or the user drive name */
    char     path[48];            /* mount point: "/", "/sys", "/home", "/ram/<name>" */
};

struct ntos_dirent {
    char     name[56];
    uint32_t mode;
    uint32_t reserved;
    uint64_t size;
};

/* network (layouts identical to net/net.h's net_pollfd / net_info) */
#define NTOS_POLLIN   0x01
#define NTOS_POLLOUT  0x04
#define NTOS_POLLERR  0x08
#define NTOS_POLLHUP  0x10

#define NTOS_SHUT_RD   0
#define NTOS_SHUT_WR   1
#define NTOS_SHUT_RDWR 2

struct ntos_pollfd {
    int32_t fd;
    int16_t events;     /* NTOS_POLL* */
    int16_t revents;
};


#define NTOS_AUDIO_VOLUME_GET 0xFFFFFFFFu   /* SYS_AUDIO_VOLUME percent: read instead of set */

struct ntos_sysinfo {
    uint64_t total_ram, free_ram;
    uint32_t cpu_count;
    uint32_t reserved;
    uint64_t uptime_ms;
    char     version[32];
};

#endif
