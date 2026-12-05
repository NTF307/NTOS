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
#define PANIC_SECT 128
static struct blkdev *pdev;
static uint64_t plba;
static char pbuf[PANIC_SECT * 512];

static void panic_setup(void)
{
    if (!diskfs_boot_panic_ok()) return;                                   /* e.g. floppy/USB: no polled write path, and 64 KiB would take minutes */
    struct ntos_stat st;
    if (vfs_stat(0, PANIC_FILE, &st) == 0) {
        size_t n = 0;
        uint8_t *b = vfs_read_all(0, PANIC_FILE, &n);
        int used = 0;
        for (size_t i = 0; b && i < n && i < 512; i++) if (b[i]) used = 1;
        kfree(b);
        if (used) { vfs_unlink(0, PANIC_OLD); vfs_rename(0, PANIC_FILE, PANIC_OLD); kprintf("NTOS: log=disk: the previous boot panicked: its last log is in PANIC.OLD\n"); }
        else if (st.size != sizeof pbuf) vfs_unlink(0, PANIC_FILE);
    }
    if (vfs_stat(0, PANIC_FILE, &st)) {
        struct file *f;
        if (vfs_open(0, PANIC_FILE, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC, &f)) return;
        memset(pbuf, 0, sizeof pbuf);
        ssize_t w = file_write(f, pbuf, sizeof pbuf, 0);
        file_unref(f);
        if (w != (ssize_t)sizeof pbuf) { vfs_unlink(0, PANIC_FILE); return; }
        vfs_sync();
    }
    struct blkdev *dev;
    uint64_t lba;
    uint32_t nsect;
    if (diskfs_boot_extent("PANIC.LOG", &dev, &lba, &nsect) || nsect != PANIC_SECT || !dev->panic_ok || dev->ro || !dev->write) {
        kprintf("NTOS: log=disk: no panic dump (needs an ATA/AHCI/NVMe boot disk and a contiguous PANIC.LOG)\n");
        return;
    }
    plba = lba;
    __atomic_store_n(&pdev, dev, __ATOMIC_SEQ_CST);
    kprintf("NTOS: log=disk: panic dump armed (" PANIC_FILE ")\n");
}

void logdisk_panic(void)                    /* interrupts off, other CPUs stopped: only polled I/O, no locks, no allocation */
{
    struct blkdev *dev = __atomic_load_n(&pdev, __ATOMIC_SEQ_CST);
    if (!dev) return;
    uint64_t pos = 0;
    int lost;
    size_t n = klog_read(&pos, pbuf, sizeof pbuf, &lost);
    memset(pbuf + n, 0, sizeof pbuf - n);
    for (unsigned i = 0; i < PANIC_SECT; i += 32)
        if (dev->write(dev, plba + i, 32, pbuf + i * 512)) { kprintf("NTOS: log=disk: panic dump write failed\n"); return; }
    kprintf("NTOS: log=disk: panic log saved to " PANIC_FILE "\n");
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
    panic_setup();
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
