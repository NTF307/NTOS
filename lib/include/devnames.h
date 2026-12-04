/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Readable names for SYS_DEV_LIST entries (lib/devnames.c): PCI class names and the common vendors. The full PCI ID
 * database is far too big for the floppy, so devices show as "<vendor> <class>" plus their ids. Portable, host-tested. */
#ifndef NTOS_DEVNAMES_H
#define NTOS_DEVNAMES_H
#include <stddef.h>
#include <stdint.h>
#include <ntos/sysconf.h>

enum { NTOS_DEVGRP_DISPLAY, NTOS_DEVGRP_NETWORK, NTOS_DEVGRP_SOUND, NTOS_DEVGRP_STORAGE, NTOS_DEVGRP_USB,
       NTOS_DEVGRP_USBDEV, NTOS_DEVGRP_DISK, NTOS_DEVGRP_OTHER, NTOS_DEVGRP_COUNT };

const char *ntos_pci_class_name(uint8_t cls, uint8_t sub, uint8_t prog_if);   /* never NULL */
const char *ntos_pci_vendor_name(uint16_t vendor);                            /* NULL if not in the short list */
const char *ntos_usb_class_name(uint8_t cls, uint8_t sub, uint8_t proto);     /* "USB mouse", ...; never NULL */
const char *ntos_usb_vendor_name(uint16_t vendor);                            /* NULL if not in the short list */
const char *ntos_usb_speed_name(uint8_t speed);                               /* "high speed", ... */
/* "<vendor> <kind>" for a PCI or USB entry ("Intel Ethernet controller", "Logitech USB mouse") */
void ntos_dev_title(const struct ntos_dev_info *d, char *out, size_t n);
int  ntos_dev_group(const struct ntos_dev_info *d);                           /* NTOS_DEVGRP_* */
const char *ntos_dev_group_name(int group);
/* one line: "00:03.0  8086:100e  Intel Ethernet controller  [e1000]" / "ata0  disk  64.0 MB  read-only" /
 * "usb port 1  0627:0001  QEMU USB mouse  high speed  [usb-hid]" */
void ntos_dev_line(const struct ntos_dev_info *d, char *out, size_t n);
#endif
