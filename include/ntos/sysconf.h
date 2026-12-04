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

#endif
