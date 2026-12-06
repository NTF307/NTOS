/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* System settings structures shared by the kernel ABI (syscall.h) and portable code (the GUI, host tests):
 * kept apart from syscall.h because Windows headers define some SYS_* names. */
#ifndef NTOS_SYSCONF_H
#define NTOS_SYSCONF_H
#include <stdint.h>

/* SYS_TIME_CONFIG. Local time = UTC + tz_min minutes, plus one hour while the zone's daylight-saving rule (dst) is
 * in effect: use ntos_utc_offset(). rtc_local: the PC's hardware clock holds local time (what Windows does on
 * dual-boot machines) instead of UTC; SYS_RTC_TIME converts either way. */
struct ntos_time_config {
    int16_t  tz_min;       /* standard time, -720 .. +840 */
    uint8_t  rtc_local;
    uint8_t  dst;          /* NTOS_DST_* */
    uint32_t reserved;
};

/* Daylight-saving rules (the ones in use in 2026):
 *   EU  last Sunday of March 01:00 UTC  -> last Sunday of October 01:00 UTC
 *   US  2nd Sunday of March 02:00 local -> 1st Sunday of November 02:00 local (also Canada)
 *   AU  1st Sunday of October 02:00     -> 1st Sunday of April 03:00 (south-east Australia)
 *   NZ  last Sunday of September 02:00  -> 1st Sunday of April 03:00 */
enum { NTOS_DST_NONE, NTOS_DST_EU, NTOS_DST_US, NTOS_DST_AU, NTOS_DST_NZ, NTOS_DST_COUNT };

static inline int64_t ntos_days_from_civil(int64_t y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

static inline int64_t ntos_year_of_days(int64_t z)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    return yoe + era * 400 + ((5 * doy + 2) / 153 >= 10);
}

/* day number of the n-th (n >= 1) or, with n = 0, the last Sunday of a month */
static inline int64_t ntos_sunday(int64_t y, int m, int n)
{
    if (n == 0) {
        int64_t last = ntos_days_from_civil(m == 12 ? y + 1 : y, m == 12 ? 1 : m + 1, 1) - 1;
        return last - ((last + 4) % 7 + 7) % 7;
    }
    int64_t first = ntos_days_from_civil(y, m, 1);
    return first + (7 - ((first + 4) % 7 + 7) % 7) % 7 + 7 * (n - 1);
}

/* seconds to add to UTC for local time at the moment utc */
static inline int64_t ntos_utc_offset(const struct ntos_time_config *c, int64_t utc)
{
    int64_t std = (int64_t)c->tz_min * 60, y = ntos_year_of_days((utc + std) / 86400), on, off;
    switch (c->dst) {
    case NTOS_DST_EU: on = ntos_sunday(y, 3, 0) * 86400 + 3600; off = ntos_sunday(y, 10, 0) * 86400 + 3600; break;
    case NTOS_DST_US: on = ntos_sunday(y, 3, 2) * 86400 + 7200 - std; off = ntos_sunday(y, 11, 1) * 86400 + 3600 - std; break;
    case NTOS_DST_AU: on = ntos_sunday(y, 10, 1) * 86400 + 7200 - std; off = ntos_sunday(y, 4, 1) * 86400 + 7200 - std; break;
    case NTOS_DST_NZ: on = ntos_sunday(y, 9, 0) * 86400 + 7200 - std; off = ntos_sunday(y, 4, 1) * 86400 + 7200 - std; break;
    default: return std;
    }
    int in = on < off ? (utc >= on && utc < off) : (utc >= on || utc < off);   /* southern rules span the new year */
    return std + (in ? 3600 : 0);
}

#define NTOS_RTC_HW 1

/* SYS_INPUT_CONFIG */
struct ntos_input_config {
    uint8_t  speed;        /* 1 .. 10, 5 = 1:1 */
    uint8_t  accel;        /* 1 = faster flicks travel further (default) */
    uint8_t  left_handed;  /* swap the primary and secondary buttons */
    uint8_t  natural_scroll;   /* wheel moves the content, as on touch screens */
    uint16_t dblclick_ms;  /* longest gap between the clicks of a double-click, NTOS_DBLCLICK_MIN..MAX; 0 = leave as it is */
    uint16_t reserved;
};
#define NTOS_DBLCLICK_MIN     200
#define NTOS_DBLCLICK_MAX     900
#define NTOS_DBLCLICK_DEFAULT 400

/* SYS_DEV_LIST: what NTOS found in the machine (Settings > Devices, `devices` in the shell) */
/* PCI: ids, class, bus:slot.func. USB: vendor/device = idVendor/idProduct, class/subclass/prog_if = the first
 * interface's class/subclass/protocol, bus = root port (1-based), slot = hub tier, func = speed (1 full, 2 low,
 * 3 high, 4+ super). Disks: name, size, flags. */
/* SYS_PROC_LIST. cpu_ms: CPU time used since the process started (1 ms ticks); mem_bytes: user pages it has
 * mapped (its code, data, heap and stacks, plus shared window buffers). */
enum { NTOS_PROC_DESKTOP = 1, NTOS_PROC_EXITING = 2, NTOS_PROC_INIT = 4 };
struct ntos_proc_info {
    int32_t  pid, ppid;
    uint32_t threads, flags;            /* NTOS_PROC_* */
    uint64_t cpu_ms, mem_bytes;
    char     name[16];
};

enum { NTOS_DEV_PCI = 1, NTOS_DEV_DISK = 2, NTOS_DEV_USB = 3 };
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
#define NTOS_DEVF_RAIDMODE  0x4    /* storage controller in RAID mode (Intel RST/VMD, AMD RAID) with no driver: it hides its disks */
#define NTOS_DEV_MAX 64

/* SYS_MEDIA_LIST / NTOS_EV_MEDIA: removable media. A volume with a FAT file system is mounted at /usb, /usb2, ... (lowest free)
 * as soon as the medium is seen, and unmounted when it is pulled or ejected. Strings are always NUL-terminated. */
#define NTOS_MEDIA_INSERTED 1          /* ntos_event.button */
#define NTOS_MEDIA_REMOVED  2
#define NTOS_MEDIA_EJECTED  3
#define NTOS_MEDIA_EJECT_FAILED 4      /* the NTOS disk eject was cancelled or gave up (no progress); /disk is still mounted and saved as usual.
                                        * Other media: an eject (the drive's button) was refused because a file on it is open */
#define NTOS_MEDIA_SETTINGS_LOADED 5   /* the stick became the settings store (NTOSCFG.TXT found, or the button): its /config was loaded; toast "Settings loaded from the USB stick" */
#define NTOS_MEDIA_SETTINGS_KEPT   6   /* the same, and /config had been changed in RAM before: those files were kept in /config/ram-backup (and saved to the stick too); toast "Settings from the USB stick loaded; changes made before it was plugged in were kept in /config/ram-backup" */
#define NTOS_MEDIA_EJECT_CANCEL 1      /* SYS_MEDIA_EJECT flags: cancel a running eject of the NTOS disk */
#define NTOS_MEDIA_MOUNTED  0x1        /* ntos_media_info.flags */
#define NTOS_MEDIA_RO       0x2
#define NTOS_MEDIA_GONE     0x4        /* pulled or ejected: listed for ~30 s more */
#define NTOS_MEDIA_NOFS     0x8        /* no FAT volume found: not mounted */
#define NTOS_MEDIA_BOOT     0x10       /* the NTOS disk (mounted at /disk) on removable media (floppy, USB stick); hard disks are not listed */
#define NTOS_MEDIA_BUSY     0x20       /* eject in progress: queued /config and /home saves are still being written; EJECTED follows */
#define NTOS_MEDIA_CAN_STORE 0x40   /* NTOS runs from a CD and this mounted, writable FAT volume could be made the settings store: SYS_MEDIA_STORE (the "Use this stick for settings" button) */
#define NTOS_MEDIA_MAX      16
struct ntos_media_info {
    uint32_t id;                       /* grows with every insertion */
    uint32_t flags;
    uint64_t size;                     /* bytes */
    char     dev[12];                  /* "usb0", "usb0.1" */
    char     mount[16];                /* "/usb", "" when not mounted */
    char     label[16];                /* FAT volume label, "" if none */
};

#endif
