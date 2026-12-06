/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* PCI: enumeration via ECAM (MCFG) with a legacy 0xCF8/0xCFC fallback, BAR
 * decoding, driver matching (.ntos_drivers), MSI/MSI-X/INTx interrupt setup. */
#include "kernel.h"
#include <ntos/sysconf.h>

#define MAX_PCI 512
#ifndef NTOS_DEVF_RAIDMODE
#define NTOS_DEVF_RAIDMODE 0x4              /* ntos_dev_info.flags: a storage controller in RAID mode hides its disks (proposed for sysconf.h) */
#endif
struct pci_node {
    struct ntos_pci_dev dev;
    const struct ntos_driver *drv;           /* the driver that bound it (SYS_DEV_LIST) */
    uint8_t msi, msix, vector, irq_mode;     /* irq_mode: 1 msi, 2 msix, 3 intx */
    uint32_t gsi;
    void *msix_tbl;
    size_t msix_len;
};
static struct pci_node *nodes[MAX_PCI];
uint32_t g_pci_count;
static ntos_spinlock pci_lock = SPINLOCK_INIT;
static volatile uint8_t *ecam_bus[256];
static uint8_t visited[256];

extern const struct ntos_driver *const __start_ntos_drivers[], *const __stop_ntos_drivers[];

static volatile uint8_t *ecam_ptr(uint8_t bus)
{
    if (ecam_bus[bus]) return ecam_bus[bus];
    for (uint32_t i = 0; i < g_acpi.nmcfg; i++) {
        if (g_acpi.mcfg[i].seg != 0 || bus < g_acpi.mcfg[i].bus_start || bus > g_acpi.mcfg[i].bus_end) continue;
        paddr_t p = g_acpi.mcfg[i].base + ((uint64_t)(bus - g_acpi.mcfg[i].bus_start) << 20);
        ecam_bus[bus] = mmio_map(p, 1 << 20);
        return ecam_bus[bus];
    }
    return 0;
}

static uint32_t cfg_read(uint8_t bus, uint8_t slot, uint8_t func, uint16_t off)
{
    volatile uint8_t *e = ecam_ptr(bus);
    if (e) return *(volatile uint32_t *)(e + (((uint32_t)slot << 15) | ((uint32_t)func << 12) | (off & 0xFFC)));
    spin_lock(&pci_lock);
    outl(0xCF8, 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) | ((uint32_t)func << 8) | (off & 0xFC));
    uint32_t v = inl(0xCFC);
    spin_unlock(&pci_lock);
    return v;
}

static void cfg_write(uint8_t bus, uint8_t slot, uint8_t func, uint16_t off, uint32_t v)
{
    volatile uint8_t *e = ecam_ptr(bus);
    if (e) { *(volatile uint32_t *)(e + (((uint32_t)slot << 15) | ((uint32_t)func << 12) | (off & 0xFFC))) = v; return; }
    spin_lock(&pci_lock);
    outl(0xCF8, 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) | ((uint32_t)func << 8) | (off & 0xFC));
    outl(0xCFC, v);
    spin_unlock(&pci_lock);
}

uint32_t pci_read32(const struct ntos_pci_dev *d, uint16_t off) { return cfg_read(d->bus, d->slot, d->func, off); }
void pci_write32(const struct ntos_pci_dev *d, uint16_t off, uint32_t v) { cfg_write(d->bus, d->slot, d->func, off, v); }

static uint16_t rd16(const struct ntos_pci_dev *d, uint16_t off) { return (uint16_t)(pci_read32(d, off & ~3) >> ((off & 2) * 8)); }
static void wr16(const struct ntos_pci_dev *d, uint16_t off, uint16_t v)
{
    uint32_t sh = (off & 2) * 8, x = pci_read32(d, off & ~3);
    x = (x & ~(0xFFFFu << sh)) | ((uint32_t)v << sh);
    pci_write32(d, off & ~3, x);
}

void pci_enable_bus_master(struct ntos_pci_dev *d)
{
    uint32_t cmd = pci_read32(d, 4);
    pci_write32(d, 4, (cmd & 0xFFFF) | 0x7);        /* I/O, memory, bus master */
}

static void decode_bars(struct ntos_pci_dev *d, int nbars)
{
    uint32_t cmd = pci_read32(d, 4);
    pci_write32(d, 4, cmd & ~7u);                   /* no decoding while sizing */
    for (int i = 0; i < nbars; i++) {
        uint16_t off = (uint16_t)(0x10 + 4 * i);
        uint32_t orig = pci_read32(d, off);
        pci_write32(d, off, 0xFFFFFFFFu);
        uint32_t sz = pci_read32(d, off);
        pci_write32(d, off, orig);
        if (!sz || sz == 0xFFFFFFFFu) continue;
        if (orig & 1) {
            d->bar_is_io[i] = 1;
            d->bar[i] = orig & ~3u;
            d->bar_size[i] = (~(sz & ~3u) + 1) & 0xFFFF;
        } else if (((orig >> 1) & 3) == 2 && i + 1 < nbars) {
            uint32_t ohi = pci_read32(d, off + 4);
            pci_write32(d, off + 4, 0xFFFFFFFFu);
            uint32_t shi = pci_read32(d, off + 4);
            pci_write32(d, off + 4, ohi);
            uint64_t mask = (((uint64_t)shi << 32) | sz) & ~0xFull;
            d->bar[i] = (((uint64_t)ohi << 32) | orig) & ~0xFull;
            d->bar_size[i] = ~mask + 1;
            i++;
        } else {
            d->bar[i] = orig & ~0xFull;
            d->bar_size[i] = (~(uint64_t)(sz & ~0xFu) + 1) & 0xFFFFFFFFull;
        }
    }
    pci_write32(d, 4, cmd);
}

static void find_caps(struct pci_node *n)
{
    struct ntos_pci_dev *d = &n->dev;
    if (!(rd16(d, 6) & 0x10)) return;
    uint8_t ptr = (uint8_t)(pci_read32(d, 0x34) & 0xFC);
    for (int guard = 0; ptr >= 0x40 && guard < 48; guard++) {
        uint32_t h = pci_read32(d, ptr);
        if ((h & 0xFF) == 0x05) n->msi = ptr;
        else if ((h & 0xFF) == 0x11) n->msix = ptr;
        ptr = (uint8_t)((h >> 8) & 0xFC);
    }
}

static struct pci_node *add_device(uint8_t bus, uint8_t slot, uint8_t func)
{
    if (g_pci_count >= MAX_PCI) return 0;
    struct pci_node *n = kzalloc(sizeof *n);
    if (!n) return 0;
    struct ntos_pci_dev *d = &n->dev;
    d->bus = bus; d->slot = slot; d->func = func;
    uint32_t id = pci_read32(d, 0), cls = pci_read32(d, 8), hdr = pci_read32(d, 0x0C);
    d->vendor = (uint16_t)id; d->device = (uint16_t)(id >> 16);
    d->revision = (uint8_t)cls; d->prog_if = (uint8_t)(cls >> 8);
    d->subclass = (uint8_t)(cls >> 16); d->class_code = (uint8_t)(cls >> 24);
    d->irq_line = (uint8_t)pci_read32(d, 0x3C);
    uint8_t type = (uint8_t)(hdr >> 16) & 0x7F;
    if (type == 0) decode_bars(d, 6);
    else if (type == 1) decode_bars(d, 2);
    find_caps(n);
    nodes[g_pci_count++] = n;
    kprintf("NTOS: pci %02x:%02x.%u %04x:%04x class=%02x.%02x.%02x irq=%u\n", bus, slot, func, d->vendor, d->device,
            d->class_code, d->subclass, d->prog_if, d->irq_line);
    return n;
}

static void scan_bus(uint8_t bus)
{
    if (visited[bus]) return;
    visited[bus] = 1;
    for (uint8_t slot = 0; slot < 32; slot++) {
        for (uint8_t func = 0; func < 8; func++) {
            uint32_t id = cfg_read(bus, slot, func, 0);
            if ((id & 0xFFFF) == 0xFFFF) { if (func == 0) break; continue; }
            struct pci_node *n = add_device(bus, slot, func);
            uint32_t hdr = cfg_read(bus, slot, func, 0x0C);
            if (n && n->dev.class_code == 0x06 && n->dev.subclass == 0x04 && (((hdr >> 16) & 0x7F) == 1))
                scan_bus((uint8_t)(cfg_read(bus, slot, func, 0x18) >> 8));
            if (func == 0 && !((hdr >> 16) & 0x80)) break;           /* single-function device */
        }
    }
}

static int id_matches(const struct ntos_pci_id *id, const struct ntos_pci_dev *d)
{
    if (id->match_class)
        return id->class_code == d->class_code && id->subclass == d->subclass && id->prog_if == d->prog_if;
    return (id->vendor == NTOS_PCI_ANY || id->vendor == d->vendor) && (id->device == NTOS_PCI_ANY || id->device == d->device);
}

/* A storage controller in RAID mode (PCI class 01:04: Intel RST / VMD, AMD RAID, ...) hides the disks behind it, and no driver of ours takes it.
 * The usual fix is the firmware setting SATA/NVMe mode = AHCI. */
static int raid_hidden(const struct pci_node *n) { return !n->drv && n->dev.class_code == 0x01 && n->dev.subclass == 0x04; }

static void bind_drivers(void)
{
    for (uint32_t i = 0; i < g_pci_count; i++) {
        for (const struct ntos_driver *const *dp = __start_ntos_drivers; dp < __stop_ntos_drivers; dp++) {
            const struct ntos_driver *drv = *dp;
            for (const struct ntos_pci_id *id = drv->ids; id && (id->vendor || id->device || id->match_class); id++) {
                if (!id_matches(id, &nodes[i]->dev)) continue;
                if (drv->probe(&nodes[i]->dev) == 0) { nodes[i]->drv = drv; goto next_dev; }
            }
        }
next_dev:
        if (raid_hidden(nodes[i]))
            kprintf("NTOS: pci: %02x:%02x.%x %04x:%04x is a storage controller in RAID mode (Intel RST/VMD, AMD RAID): the disks behind it are not visible; set SATA/NVMe mode to AHCI in the firmware\n",
                    nodes[i]->dev.bus, nodes[i]->dev.slot, nodes[i]->dev.func, nodes[i]->dev.vendor, nodes[i]->dev.device);
    }
}

int pci_dev_list(struct ntos_dev_info *out, int max)
{
    int n = 0;
    for (uint32_t i = 0; i < g_pci_count && n < max; i++, n++) {
        const struct ntos_pci_dev *d = &nodes[i]->dev;
        struct ntos_dev_info *o = &out[n];
        memset(o, 0, sizeof *o);
        o->kind = NTOS_DEV_PCI;
        o->class_code = d->class_code; o->subclass = d->subclass; o->prog_if = d->prog_if;
        o->vendor = d->vendor; o->device = d->device;
        o->bus = d->bus; o->slot = d->slot; o->func = d->func;
        if (nodes[i]->drv && nodes[i]->drv->name) strncpy(o->driver, nodes[i]->drv->name, sizeof o->driver - 1);
        if (raid_hidden(nodes[i])) o->flags |= NTOS_DEVF_RAIDMODE;
    }
    return n;
}

void pci_init(void)
{
    kprintf("NTOS: pci config access via %s\n", g_acpi.nmcfg ? "ECAM" : "ports 0xCF8");
    scan_bus(0);
    bind_drivers();
    kprintf("NTOS: pci ok devices=%u\n", g_pci_count);
}

/* ---- interrupts ------------------------------------------------------------------------------ */
static struct pci_node *node_of(struct ntos_pci_dev *d) { return (struct pci_node *)d; }   /* dev is the first member */

/* PCI INTx -> GSI without an AML _PRT. Firmware programs the PIRQ routing and leaves the resulting ISA IRQ
 * in the device's Interrupt Line; QEMU (i440FX and Q35) delivers INTx on that IRQ's IOAPIC pin too, so use it.
 * Fallback: ICH9-style swizzle onto GSI 16..19. Real machines should come up through MSI/MSI-X. */
static uint32_t intx_gsi(const struct ntos_pci_dev *d, uint8_t pin)
{
    if (d->irq_line && d->irq_line < 16) return d->irq_line;
    return 16 + (((uint32_t)d->slot + pin - 1) & 3);
}

int irq_register(struct ntos_pci_dev *d, ntos_irq_handler h, void *ctx)
{
    struct pci_node *n = node_of(d);
    uint32_t dest = g_cpus[0]->apic_id;
    if (n->msix) {
        uint16_t ctl = rd16(d, n->msix + 2);
        uint32_t tbl = pci_read32(d, n->msix + 4);
        unsigned bir = tbl & 7;
        size_t len = ((size_t)(ctl & 0x7FF) + 1) * 16;
        if (!d->bar[bir] || d->bar_is_io[bir]) goto try_msi;
        pci_write32(d, 4, (pci_read32(d, 4) & 0xFFFF) | 0x2);          /* memory decode on */
        n->msix_tbl = mmio_map(d->bar[bir] + (tbl & ~7u), len);
        if (!n->msix_tbl) goto try_msi;
        n->msix_len = len;
        int v = irq_alloc_vector();
        if (v < 0) return v;
        irq_attach((uint8_t)v, h, ctx);
        volatile uint32_t *e = n->msix_tbl;
        wr16(d, n->msix + 2, ctl | 0x4000);                            /* function mask while programming */
        e[0] = 0xFEE00000u | (dest << 12); e[1] = 0; e[2] = (uint32_t)v; e[3] = 0;
        wr16(d, n->msix + 2, (uint16_t)((ctl | 0x8000) & ~0x4000));    /* enable, unmask */
        pci_write32(d, 4, (pci_read32(d, 4) & 0xFFFF) | (1u << 10));   /* INTx off */
        n->vector = (uint8_t)v; n->irq_mode = 2; kprintf("NTOS: pci %02x:%02x.%u: MSI-X vector %d\n", d->bus, d->slot, d->func, v);
        return 0;
    }
try_msi:
    if (n->msi) {
        uint16_t ctl = rd16(d, n->msi + 2);
        int v = irq_alloc_vector();
        if (v < 0) return v;
        irq_attach((uint8_t)v, h, ctx);
        pci_write32(d, n->msi + 4, 0xFEE00000u | (dest << 12));
        if (ctl & 0x80) { pci_write32(d, n->msi + 8, 0); pci_write32(d, n->msi + 12, (uint32_t)v); }
        else pci_write32(d, n->msi + 8, (uint32_t)v);
        wr16(d, n->msi + 2, (uint16_t)((ctl & ~0x70) | 1));
        pci_write32(d, 4, (pci_read32(d, 4) & 0xFFFF) | (1u << 10));
        n->vector = (uint8_t)v; n->irq_mode = 1; kprintf("NTOS: pci %02x:%02x.%u: MSI vector %d\n", d->bus, d->slot, d->func, v);
        return 0;
    }
    /* legacy INTx. Without an AML interpreter we cannot read _PRT, so use the
     * PIIX/Q35 swizzle for the 4 PCI interrupt GSIs (16..19) on bus 0. */
    uint8_t pin = (uint8_t)(pci_read32(d, 0x3C) >> 8);
    if (!pin || pin > 4 || !g_acpi.nioapics) return -NTOS_ENOSYS;
    uint32_t gsi = intx_gsi(d, pin);
    int r = irq_register_gsi(gsi, 1, 1, h, ctx);
    if (r) return r;
    n->gsi = gsi; n->irq_mode = 3;
    return 0;
}

void irq_unregister(struct ntos_pci_dev *d)
{
    struct pci_node *n = node_of(d);
    if (n->irq_mode == 1) wr16(d, n->msi + 2, rd16(d, n->msi + 2) & ~1u);
    else if (n->irq_mode == 2) wr16(d, n->msix + 2, rd16(d, n->msix + 2) & ~0x8000u);
    else if (n->irq_mode == 3) ioapic_mask(n->gsi, 1);
    n->irq_mode = 0;
}
