/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Block devices: the registry storage drivers (drivers/storage/) plug into, and the volume finder.
 * 512-byte sectors only. PROPOSED to move to include/ntos/blk.h (see the persistence plan). */
#ifndef NTOS_BLK_H
#define NTOS_BLK_H

#include <ntos/types.h>
#include <ntos/sysconf.h>

struct blkdev {
    char     name[12];                  /* "ata0", "ahci0", "fd0", "usb0" */
    uint64_t nsect;                     /* 512-byte sectors */
    uint8_t  ro;                        /* write protected / no write support */
    uint8_t  removable;
    uint8_t  pinned;                    /* a mounted volume points at this structure: the driver must not reuse it (blk_pin) */
    uint8_t  panic_ok;                  /* write() is polled and takes no lock: usable with interrupts off after a panic */
    uint8_t  nomedia;                   /* removable drive with no medium in it right now (floppy) */
    uint8_t  slow;                      /* about a second per write (floppy): /config is saved by a background thread */
    uint8_t  optical;                   /* CD/DVD drive: the drive stays registered, nomedia/nsect follow the disc (poll_media); mounted ISO 9660 at /cdrom */
    void    *drv;                       /* driver private */
    int  (*read)(struct blkdev *d, uint64_t lba, uint32_t n, void *buf);          /* 0 = ok, <0 = error */
    int  (*write)(struct blkdev *d, uint64_t lba, uint32_t n, const void *buf);   /* NULL if ro */
    int  (*flush)(struct blkdev *d);                                              /* may be NULL */
    int  (*panic_prep)(struct blkdev *d);                                         /* panic_ok drivers: get the controller into a known state before the panic dump (may be NULL); <0 = cannot write */
    int  (*changed)(struct blkdev *d);                                            /* floppy: 1 = the disk was swapped or removed since the last call; I/O fails until ack_change */
    void (*ack_change)(struct blkdev *d);                                         /* the new disk has been looked at: I/O may go on */
    int  (*poll_media)(struct blkdev *d);                                         /* optical: look at the drive (blk_poll_media): 0 = nothing new, 1 = a disc appeared (nsect set, nomedia 0),
                                                                                     2 = the disc is gone or was swapped (nomedia 1, nsect 0: poll again for the new one),
                                                                                     3 = the eject button was pressed (the system should unmount and call eject) */
    void (*eject)(struct blkdev *d);                                              /* removable media: release after an orderly eject (may be NULL) */
};

#define BLK_MAX 8

/* registry (kernel/blk.c). The device structure must stay alive while it is registered or pinned.
 * blk_get(i) may return 0 (a slot freed by blk_unregister): skip it. blk_count() is the highest slot in use + 1. */
int  blk_register(struct blkdev *d);            /* fills the first free slot */
void blk_unregister(struct blkdev *d);          /* hot-unplug: the slot can be reused; I/O on d must already fail fast */
int  blk_pin(struct blkdev *d);                 /* 0 = ok; -1 = already unregistered. A pinned structure is never reused by its driver */
void blk_unpin(struct blkdev *d);
int  blk_count(void);
struct blkdev *blk_get(int i);
/* checked, serialised access (one global mutex: PIO controllers share channels) */
int  blk_read(struct blkdev *d, uint64_t lba, uint32_t n, void *buf);
int  blk_write(struct blkdev *d, uint64_t lba, uint32_t n, const void *buf);
int  blk_inject(int write, long n, const char *prefix);   /* test hook (needs "failinject" on the command line): the nth block write (read) from now on a device whose name starts with prefix ("" = any) fails, once; 0 = armed */
int  blk_flush(struct blkdev *d);
int  blk_poll_media(struct blkdev *d);          /* serialised poll_media (0 if the driver has none) */
void blk_lock(void);                            /* drivers: commands outside read/write (eject) must not overlap other I/O */
void blk_unlock(void);

void blk_init(void);                    /* after PCI: probes every built-in storage driver */

/* drivers (drivers/storage/) */
void ata_probe(void);
void fdc_probe(void);                   /* needs a floppy drive A in CMOS; registers "fd0" */
void *blk_dma_low(size_t size, paddr_t *phys);   /* contiguous, 64 KiB aligned, below 16 MiB (ISA DMA); size <= 64 KiB */

/* kernel/diskfs.c: mounts the volume the system booted from at /disk (after blk_init and vfs_init) */
int  usb_probing(void);                 /* kernel/usb/xhci.c: USB ports are still being enumerated for the first time */
/* where a file of the boot volume lives on the device, if its clusters are consecutive (log=disk panic dump) */
int  diskfs_boot_panic_ok(void);         /* the boot volume is writable and its driver supports panic-time writes */
int  diskfs_boot_create_contig(const char *name, uint32_t bytes);  /* a zero-filled file in the boot volume's root on consecutive clusters (0 = done) */
int  diskfs_boot_extent(const char *name, struct blkdev **dev, uint64_t *lba, uint32_t *nsect);
int  logdisk_armed(void);               /* log=disk: the panic dump file is set up */
int  logdisk_panic(void);               /* kernel/logdisk.c: called by the panic handler, interrupts off */
int  blk_changed(struct blkdev *d);          /* 0 = no, 1 = disk changed (see struct blkdev) */
void blk_ack_change(struct blkdev *d);
int  diskfs_boot_away(void);                 /* the boot floppy was taken out: /disk is gone until it comes back */
int  diskfs_boot_removed(struct blkdev *b);  /* the boot volume's device is gone: unmount /disk, saves wait */
void diskfs_disk_changed(struct blkdev *b);  /* a floppy disk was swapped: remount /disk or /floppy */
int  diskfs_media_mount(struct blkdev *dev, char *mnt, size_t msz, char *label, size_t lsz, int *ro);   /* /usb, /usb2, ...: 0 = mounted */
void diskfs_media_unmount(struct blkdev *dev, int flush);
struct blkdev *diskfs_boot_device(char *label, size_t lsz);   /* removable device of the boot volume, else NULL */
int  diskfs_booted_from_cd(void);            /* NTOS started from a CD and no settings stick is /disk yet */
int  diskfs_store_adopt(struct blkdev *dev); /* the mounted stick of dev becomes /disk (writes NTOSCFG.TXT); 0 = done, <0 = -NTOS_E* */
int  diskfs_store_event(void);               /* NTOS_MEDIA_SETTINGS_* of the last stick that became the store (taken: returns it once), else 0 */
int  media_store(const char *mount);         /* SYS_MEDIA_STORE */
/* kernel/media.c: removable media table (SYS_MEDIA_LIST), mounts and the shell event */
void ahci_sim_plug(int port, int plugged);   /* tests: pretend port `port` of the first AHCI controller lost (0) / got (1) its disk */
void media_inserted(struct blkdev *b);       /* a removable blk was registered: mount it, tell the shell */
void media_start(void);                     /* VFS + boot volume are up: pick up sticks found during enumeration */
void media_removed(struct blkdev *b);        /* it is going away (pulled / unplugged): unmount, tell the shell */
int  media_list(struct ntos_media_info *out, int max);
int  diskfs_cd_is_boot(struct blkdev *cd);   /* the boot volume is the El Torito image of this disc */
int  media_eject_dev(struct blkdev *b);    /* the drive's eject button: unmount and open the tray; 0 = done, <0 = refused (files open) */
int  media_eject(const char *mount, uint32_t flags);   /* flags: NTOS_MEDIA_EJECT_CANCEL */
void diskfs_bootback_start(void);           /* disktest=bootback */
void diskfs_home_test(int full);              /* disktest=home / homefull */
void diskfs_floppytest_start(void);          /* disktest=floppy */
void diskfs_floppy_start(void);              /* the disk-change poller, if there is a floppy drive */
int  persist_attach(void);                   /* a writable settings store (a USB stick with NTOSCFG.TXT) became /disk while booted from a CD: load /config from it, save to it from now on */
void diskfs_cdstick_test(void);              /* disktest=cdstick: a change in RAM before `usestick` must survive in /config/ram-backup */
void diskfs_cdstore_test(void);              /* disktest=cdstore */
void persist_kick(void);                     /* the boot disk is back: queued /config saves go on */
void diskfs_usbmedia_start(void);
void diskfs_cdpoll_start(void);         /* the optical drive poller: discs inserted / removed while the system runs (/cdrom, media events) */
void diskfs_cdchange_start(void);       /* disktest=cdchange: log every disc that shows up at /cdrom and every time it goes */
void diskfs_mount_boot(void);
void diskfs_persist_test(int do_sync); /* disktest=persist[-nosync] */
void diskfs_config_test(void);        /* disktest=config: /config survives a reboot */
void diskfs_cdtest(void);
void diskfs_configq_test(void);       /* disktest=configq: /config saves queued when the power goes */
void diskfs_mmcio_start(void);        /* disktest=mmcio: write + verify on a scratch SD card */
void diskfs_blkbench_start(void);       /* disktest=blkbench: verify + sequential read throughput on a scratch virtio-blk / NVMe disk */
void diskfs_ahcihot_start(void);       /* disktest=ahcihot: hot-plug path of the AHCI driver, simulated unplug/plug of sata1 */
void diskfs_usbhot_start(void);       /* disktest=usbhot: verify every USB medium that shows up (card insertion test) */
void diskfs_usbmulti_start(void);     /* disktest=usbmulti: write/verify on every scratch USB block device (LUNs, 4K sectors) */
void diskfs_usbio_start(void);        /* disktest=usbio: scratch USB stick I/O until it is unplugged */
void diskfs_churn(void);               /* disktest=churn: never returns */
void diskfs_selftest(void);            /* disktest=1: reads /disk files and logs their CRCs */

#endif
