/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* System settings structures shared by the kernel ABI (syscall.h) and portable code (the GUI, host tests):
 * kept apart from syscall.h because Windows headers define some SYS_* names. */
#ifndef NTOS_SYSCONF_H
#define NTOS_SYSCONF_H
#include <stdint.h>

/* SYS_TIME_CONFIG. Local time = UTC + tz_min minutes. rtc_local: the PC's hardware clock holds local time (what
 * Windows does on dual-boot machines) instead of UTC; SYS_RTC_TIME converts either way. */
struct ntos_time_config {
    int16_t  tz_min;       /* -720 .. +840 */
    uint8_t  rtc_local;
    uint8_t  reserved0;
    uint32_t reserved;
};

#define NTOS_RTC_HW 1

/* SYS_INPUT_CONFIG */
struct ntos_input_config {
    uint8_t  speed;        /* 1 .. 10, 5 = 1:1 */
    uint8_t  accel;        /* 1 = faster flicks travel further (default) */
    uint8_t  left_handed;  /* swap the primary and secondary buttons */
    uint8_t  natural_scroll;   /* wheel moves the content, as on touch screens */
    uint32_t reserved;
};

/* SYS_DEV_LIST: what NTOS found in the machine (Settings > Devices, `devices` in the shell) */
enum { NTOS_DEV_PCI = 1, NTOS_DEV_DISK = 2 };
struct ntos_dev_info {
    uint8_t  kind;                 /* NTOS_DEV_* */
    uint8_t  class_code, subclass, prog_if;    /* PCI class */
    uint16_t vendor, device;       /* PCI ids */
    uint8_t  bus, slot, func, flags;           /* PCI address; flags: NTOS_DEVF_* */
    char     name[16];             /* disks: "ata0", "fd0", "usb0" */
    char     driver[24];           /* the NTOS driver that took it, "" = none */
    uint64_t size;                 /* disks: bytes */
};
#define NTOS_DEVF_RO        0x1    /* disk: read-only */
#define NTOS_DEVF_REMOVABLE 0x2
#define NTOS_DEV_MAX 64

#endif
