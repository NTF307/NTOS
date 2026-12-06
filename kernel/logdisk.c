/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* log=disk on the kernel command line: everything the kernel prints to the serial log (the klog ring in serial.c) is also
 * appended to /disk/LOG.TXT on the boot medium, so a boot on real hardware without a serial port can be read afterwards,
 * including how far it got before a hang or crash. A "logd" thread flushes new output every 200 ms (1 s when idle).
 * The previous boot's file is kept as LOG.OLD, so a crash followed by a power cycle and a second boot keeps the crashed log.
 * Output that was lost because the ring overflowed between two flushes is marked in the file. */
#include "vfs.h"
#include "blk.h"

#define DISK_LOG "/disk/LOG.TXT"
#define DISK_OLD "/disk/LOG.OLD"
#define CHUNK 2048

size_t klog_read(uint64_t *pos, char *out, size_t max, int *lost);          /* serial.c */

/* Panic dump. A panic stops every thread and the scheduler, so logd cannot write the last (up to 200 ms of) log. Instead a 64 KiB
 * file /disk/PANIC.LOG is created up front (consecutive clusters) and its device sectors are remembered; the panic handler
 * writes the klog ring straight into them with the driver's polled write (blk.panic_ok: ATA, AHCI, NVMe). A dump left by an
 * earlier boot is kept as PANIC.OLD. */
#define PANIC_FILE "/disk/PANIC.LOG"
#define PANIC_OLD  "/disk/PANIC.OLD"
#define PANIC_SECT_MAX 128
#define PANIC_SECT_SLOW 36                       /* floppy: two tracks (writing 64 KiB there takes minutes) */
static struct blkdev *pdev;
static uint64_t plba;
static unsigned psect;                  /* sectors of PANIC.LOG */
static char pbuf[PANIC_SECT_MAX * 512];
size_t console_screen_text(char *out, size_t max);                           /* console.c */
size_t klog_tail(char *out, size_t max);                                      /* serial.c */

static void panic_setup(void)
{
    if (!diskfs_boot_panic_ok()) return;                                   /* the boot disk has no polled write path */
    unsigned want = diskfs_boot_slow() ? PANIC_SECT_SLOW : PANIC_SECT_MAX;
    struct ntos_stat st;
    if (vfs_stat(0, PANIC_FILE, &st) == 0) {
        size_t n = 0;
        uint8_t *b = vfs_read_all(0, PANIC_FILE, &n);
        int used = 0;
        for (size_t i = 0; b && i < n && i < 512; i++) if (b[i]) used = 1;
        kfree(b);
        if (used) { vfs_unlink(0, PANIC_OLD); vfs_rename(0, PANIC_FILE, PANIC_OLD); kprintf("NTOS: log=disk: the previous boot panicked: its last log is in PANIC.OLD\n"); }
        else if (st.size != want * 512u) vfs_unlink(0, PANIC_FILE);
    }
    if (vfs_stat(0, PANIC_FILE, &st)) {
        struct file *f;
        diskfs_boot_reserve(want * 512u);                                  /* a run of free clusters: the file must be contiguous (the dump is written by sector) */
        if (vfs_open(0, PANIC_FILE, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &f)) return;
        memset(pbuf, 0, want * 512u);
        ssize_t w = file_write(f, pbuf, want * 512u, 0);
        file_unref(f);
        if (w != (ssize_t)(want * 512u)) { vfs_unlink(0, PANIC_FILE); return; }
        vfs_sync();
    }
    struct blkdev *dev;
    uint64_t lba;
    uint32_t nsect;
    if (diskfs_boot_extent("PANIC.LOG", &dev, &lba, &nsect) || nsect != want || !dev->panic_ok || dev->ro || !dev->write) {
        kprintf("NTOS: log=disk: no panic dump (needs a boot disk with a polled write path and a contiguous PANIC.LOG)\n");
        return;
    }
    plba = lba;
    psect = want;
    __atomic_store_n(&pdev, dev, __ATOMIC_SEQ_CST);
    kprintf("NTOS: log=disk: panic dump armed (" PANIC_FILE ")\n");
}

int logdisk_armed(void) { return __atomic_load_n(&pdev, __ATOMIC_SEQ_CST) != 0; }

/* 1 = saved, 0 = no dump armed, -1 = the write failed. Layout: a header, the text on the screen (text console), then the end of the
 * kernel log (which holds the register dump and stack trace printed just before). */
int logdisk_panic(void)                     /* interrupts off, other CPUs stopped: only polled I/O, no locks, no allocation */
{
    struct blkdev *dev = __atomic_load_n(&pdev, __ATOMIC_SEQ_CST);
    if (!dev) return 0;
    if (dev->panic_prep && dev->panic_prep(dev) < 0) { kprintf("NTOS: log=disk: panic dump: the disk is not usable\n"); return -1; }
    size_t total = (size_t)psect * 512, n;
    memset(pbuf, 0, total);
    static const char h1[] = "NTOS panic log\n--- screen ---\n", h2[] = "\n--- kernel log (end) ---\n";
    memcpy(pbuf, h1, sizeof h1 - 1); n = sizeof h1 - 1;
    size_t smax = total / 4 < 6144 ? total / 4 : 6144;
    n += console_screen_text(pbuf + n, smax);
    memcpy(pbuf + n, h2, sizeof h2 - 1); n += sizeof h2 - 1;
    klog_tail(pbuf + n, total - n);
    for (unsigned i = 0; i < psect; i += 32)
        if (dev->write(dev, plba + i, psect - i < 32 ? psect - i : 32, pbuf + i * 512)) { kprintf("NTOS: log=disk: panic dump write failed\n"); return -1; }
    kprintf("NTOS: log=disk: panic log saved to " PANIC_FILE "\n");
    return 1;
}

static void logd(void *arg)
{
    (void)arg;
    struct ntos_stat st;
    if (vfs_stat(0, DISK_LOG, &st) == 0) {                                  /* keep the previous boot's log */
        vfs_unlink(0, DISK_OLD);
        vfs_rename(0, DISK_LOG, DISK_OLD);
    }
    struct file *f;
    if (vfs_open(0, DISK_LOG, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &f)) {
        kprintf("NTOS: log=disk: cannot create " DISK_LOG "\n");
        return;
    }
    char *buf = kmalloc(CHUNK);
    if (!buf) { file_unref(f); return; }
    kprintf("NTOS: log=disk: writing the log to " DISK_LOG "\n");
    int armed = 0;                                                          /* the panic file is set up once the log has caught up (slow on a floppy) */
    uint64_t pos = 0;
    int errors = 0;
    for (;;) {
        int lost = 0;
        size_t n = klog_read(&pos, buf, CHUNK, &lost);
        if (lost) file_write(f, "\n[... log lines lost ...]\n", 26, 0);
        if (n) {
            ssize_t w = file_write(f, buf, n, 0);
            if (w != (ssize_t)n && ++errors == 3) { kprintf("NTOS: log=disk: write failed, giving up\n"); break; }
            continue;                                                       /* more may be waiting: no sleep */
        }
        if (!armed) { armed = 1; panic_setup(); continue; }
        sleep_ms(200);
    }
    file_unref(f);
    kfree(buf);
}

void logdisk_start(void)
{
    const char *v = cmdline_get("log");
    if (!v || strncmp(v, "disk", 4) || (v[4] && v[4] != ' ')) return;       /* the value runs to the end of the command line */
    struct ntos_persist_status ps;
    diskfs_persist_status(&ps);
    if (ps.state != NTOS_PERSIST_OK) {
        kprintf("NTOS: log=disk: no writable boot volume\n");
        return;
    }
    thread_create("logd", logd, 0);
}
