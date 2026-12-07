/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "kernel.h"

#define COM1 0x3F8

static ntos_spinlock serial_lock = SPINLOCK_INIT;
static char last_char;

/* Everything printed to the serial log is also kept here (the last 256 KiB: a whole boot with every driver and test marker is
 * well under that), for log=disk (logdisk.c) and SYS_KLOG_READ (dmesg). */
#define KLOG_SIZE 262144
static char klog[KLOG_SIZE];
static volatile uint64_t klog_total;

size_t klog_read(uint64_t *pos, char *out, size_t max, int *lost)
{
    uint64_t total = klog_total;
    *lost = 0;
    if (total - *pos > KLOG_SIZE) { *pos = total - KLOG_SIZE; *lost = 1; }
    size_t n = (size_t)(total - *pos);
    if (n > max) n = max;
    for (size_t i = 0; i < n; i++) out[i] = klog[(*pos + i) % KLOG_SIZE];
    *pos += n;
    return n;
}

/* the loader's own log (bootinfo.bootlog_*) goes in front of the kernel's first line; not printed again (the loader already did) */
void klog_prepend(const char *s, size_t n)
{
    for (size_t i = 0; i < n && klog_total < KLOG_SIZE; i++) { klog[klog_total % KLOG_SIZE] = s[i]; klog_total++; }
}

/* SYS_KLOG_READ: bytes ever written to the log (klog_read takes an absolute position and clamps it to what the ring still holds) */
uint64_t klog_total_bytes(void) { return klog_total; }

/* the last max bytes of the log (panic dump: lock-free) */
size_t klog_tail(char *out, size_t max)
{
    uint64_t total = klog_total;
    uint64_t n = total < KLOG_SIZE ? total : KLOG_SIZE;
    if (n > max) n = max;
    for (uint64_t i = 0; i < n; i++) out[i] = klog[(total - n + i) % KLOG_SIZE];
    return (size_t)n;
}

void serial_init(void)
{
    outb(COM1 + 1, 0x00);   /* no interrupts */
    outb(COM1 + 3, 0x80);   /* DLAB on */
    outb(COM1 + 0, 0x01);   /* divisor 1 = 115200 baud */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03);   /* 8N1, DLAB off */
    outb(COM1 + 2, 0xC7);   /* FIFO on, clear, 14-byte threshold */
    outb(COM1 + 4, 0x03);   /* DTR + RTS */
}

static void raw_putc(char c)
{
    for (unsigned spin = 0; spin < 100000 && !(inb(COM1 + 5) & 0x20); spin++) {}
    outb(COM1, (uint8_t)c);
}

static void emit(char c, int log)
{
    if (log) {
        klog[klog_total % KLOG_SIZE] = c;
        klog_total++;
    }
    if (c == '\n' && last_char != '\r') raw_putc('\r');
    raw_putc(c);
    last_char = c;
}

void serial_putc(char c) { emit(c, 1); }

void serial_write_raw(const char *s) { for (; *s; s++) serial_putc(*s); }

static void put(char c, void *ctx) { (void)ctx; serial_putc(c); }

void kprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (g_panicking) {
        kvformat(put, 0, fmt, ap);            /* never take locks while panicking */
    } else {
        spin_lock(&serial_lock);
        kvformat(put, 0, fmt, ap);
        spin_unlock(&serial_lock);
    }
    va_end(ap);
}

void serial_write(const char *s, size_t n)
{
    spin_lock(&serial_lock);
    for (size_t i = 0; i < n; i++) serial_putc(s[i]);
    spin_unlock(&serial_lock);
}

/* output of user programs (the console device): shown on the serial port, but not recorded in the kernel log ring, so
 * `dmesg` does not log its own output; the kernel's own kprintf lines always are */
void serial_write_nolog(const char *s, size_t n)
{
    spin_lock(&serial_lock);
    for (size_t i = 0; i < n; i++) emit(s[i], 0);
    spin_unlock(&serial_lock);
}
