/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Probe guards shared by the NIC drivers. The PCI match is by vendor/device id alone, so a wrong id in a table (or a
 * different function of the same chip) must never make a driver write registers of something that is not a NIC:
 * the device has to be in PCI class 0x02 (network controller) and the BAR the driver will touch has to be of the right
 * kind (memory or I/O port) and of a plausible size. A BAR whose size could not be decoded (0) is let through: the
 * drivers map their usual fixed size then. */
#ifndef NTOS_NIC_GUARD_H
#define NTOS_NIC_GUARD_H
#include <stdint.h>
#include <ntos/driver.h>

#define NIC_PCI_CLASS_NETWORK 0x02
#define NIC_BAR_MAX (256ull << 20)          /* no NIC register window is bigger than this */

enum { NIC_OK = 0, NIC_BAD_CLASS, NIC_NO_BAR, NIC_BAR_KIND, NIC_BAR_SMALL, NIC_BAR_HUGE };

/* pure check: class code, BAR kind/address/size, the smallest window the driver needs (nic_guard.c) */
int nic_check(uint8_t class_code, int bar_is_io, uint64_t bar, uint64_t size, uint64_t min_size, int want_io);

/* 0 = go on; otherwise logs why the device is left alone and returns -NTOS_ENOENT (probe: not mine) */
int nic_guard(const struct ntos_pci_dev *pd, int bar, int want_io, uint64_t min_size, const char *who);

/* NULL-safe release of one DMA block / one mapped BAR window (probe error paths, remove) */
static inline void nic_dma_free(void *p, size_t size) { if (p) dma_free(p, size); }
static inline void nic_unmap(volatile void *p, size_t size) { if (p) mmio_unmap((void *)p, size); }
#endif
