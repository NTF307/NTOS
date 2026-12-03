/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS in-kernel driver API. FROZEN interface.
 *
 * Drivers are compiled into the kernel (no loadable modules yet). A driver
 * registers itself with NTOS_DRIVER(); at boot the kernel enumerates PCI and
 * calls probe() for each device that matches the driver's id table.
 * Drivers only use the kernel services declared here and in netdev.h /
 * audio.h, never kernel internals, so they can be unit-tested hosted.
 */
#ifndef NTOS_DRIVER_H
#define NTOS_DRIVER_H

#include <ntos/types.h>

#define NTOS_PCI_ANY 0xFFFF

struct ntos_pci_id {
    uint16_t vendor, device;     /* NTOS_PCI_ANY to wildcard */
    uint8_t  class_code, subclass, prog_if;
    uint8_t  match_class;        /* 1 = match on class/subclass/prog_if instead of ids */
};

struct ntos_pci_dev {
    uint16_t segment;
    uint8_t  bus, slot, func;
    uint16_t vendor, device;
    uint8_t  class_code, subclass, prog_if, revision;
    uint8_t  irq_line;
    uint64_t bar[6];             /* decoded base addresses (MMIO or I/O port) */
    uint64_t bar_size[6];
    uint8_t  bar_is_io[6];
    void    *driver_data;        /* owned by the bound driver */
};

struct ntos_driver {
    const char               *name;
    const struct ntos_pci_id *ids;      /* terminated by an all-zero entry */
    int  (*probe)(struct ntos_pci_dev *dev);   /* 0 = bound, <0 = not mine/failed */
    void (*remove)(struct ntos_pci_dev *dev);  /* may be NULL */
};

#define NTOS_DRIVER(var) \
    static const struct ntos_driver *const ntos_drv_ptr_##var \
    NTOS_SECTION(".ntos_drivers") = &(var)

/* ---- kernel services for drivers ---- */

/* logging: printf-style, goes to serial + kernel log */
void  kprintf(const char *fmt, ...);

/* heap */
void *kmalloc(size_t size);
void *kzalloc(size_t size);
void  kfree(void *p);

/* physically contiguous, uncached-safe DMA memory; returns virtual, fills *phys */
void *dma_alloc(size_t size, size_t align, paddr_t *phys);
void  dma_free(void *virt, size_t size);

/* map device MMIO (uncached) */
void *mmio_map(paddr_t phys, size_t size);
void  mmio_unmap(void *virt, size_t size);

static inline uint32_t mmio_read32(volatile void *base, uint32_t off)
{ return *(volatile uint32_t *)((volatile uint8_t *)base + off); }
static inline void mmio_write32(volatile void *base, uint32_t off, uint32_t v)
{ *(volatile uint32_t *)((volatile uint8_t *)base + off) = v; }

/* port I/O */
uint8_t  inb(uint16_t port);   void outb(uint16_t port, uint8_t v);
uint16_t inw(uint16_t port);   void outw(uint16_t port, uint16_t v);
uint32_t inl(uint16_t port);   void outl(uint16_t port, uint32_t v);

/* PCI config space */
uint32_t pci_read32(const struct ntos_pci_dev *d, uint16_t off);
void     pci_write32(const struct ntos_pci_dev *d, uint16_t off, uint32_t v);
void     pci_enable_bus_master(struct ntos_pci_dev *d);

/* interrupts: prefers MSI/MSI-X, falls back to legacy/IOAPIC. Handler runs in
 * interrupt context: no sleeping, keep it short, defer work with
 * work_queue(). Returns 0 or -errno. */
typedef void (*ntos_irq_handler)(void *ctx);
int  irq_register(struct ntos_pci_dev *d, ntos_irq_handler h, void *ctx);
void irq_unregister(struct ntos_pci_dev *d);

/* deferred work (runs in a kernel thread) */
void work_queue(void (*fn)(void *), void *arg);

/* time */
uint64_t time_ms(void);
void     sleep_ms(uint64_t ms);    /* thread context only */
void     udelay(uint32_t us);      /* busy wait, any context */

/* spinlocks (IRQ-safe: disable interrupts on the local CPU while held) */
typedef struct { volatile uint32_t v; uint32_t saved_flags; } ntos_spinlock;
void spin_lock(ntos_spinlock *l);
void spin_unlock(ntos_spinlock *l);

#endif
