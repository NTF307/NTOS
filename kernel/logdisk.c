/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* log=disk on the kernel command line: everything the kernel prints to the serial log (the klog ring in serial.c) is also
 * appended to /disk/LOG.TXT on the boot medium, so a boot on real hardware without a serial port can be read afterwards,
 * including how far it got before a hang or crash. A "logd" thread flushes new output every 200 ms (1 s when idle).
 * The previous boot's file is kept as LOG.OLD, so a crash followed by a power cycle and a second boot keeps the crashed log.
 * Output that was lost because the ring overflowed between two flushes is marked in the file. */
#include "vfs.h"

#define DISK_LOG "/disk/LOG.TXT"
#define DISK_OLD "/disk/LOG.OLD"
#define CHUNK 2048

size_t klog_read(uint64_t *pos, char *out, size_t max, int *lost);          /* serial.c */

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
    if (!v || strcmp(v, "disk")) return;
    struct ntos_persist_status ps;
    diskfs_persist_status(&ps);
    if (ps.state != NTOS_PERSIST_OK) {
        kprintf("NTOS: log=disk: no writable boot volume\n");
        return;
    }
    thread_create("logd", logd, 0);
}
