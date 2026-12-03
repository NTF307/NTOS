/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* ACPI table discovery: RSDP -> XSDT/RSDT -> MADT, HPET, MCFG, FADT. No AML. */
#include "kernel.h"

struct __attribute__((packed)) rsdp {
    char sig[8]; uint8_t csum; char oem[6]; uint8_t rev; uint32_t rsdt;
    uint32_t length; uint64_t xsdt; uint8_t ext_csum; uint8_t res[3];
};
struct __attribute__((packed)) sdt {
    char sig[4]; uint32_t len; uint8_t rev, csum; char oem[6], oemtab[8]; uint32_t oemrev, creator, crev;
};

struct acpi_info g_acpi;

/* Tables normally live in ACPI reclaim/NVS or usable RAM, all direct-mapped; if
 * firmware put one in reserved space, fall back to an uncached mapping. */
void *acpi_map(paddr_t p, size_t len)
{
    for (uint32_t i = 0; i < g_mmap_count; i++) {
        uint32_t t = g_mmap[i].type;
        if ((t == NTOS_MEM_USABLE || t == NTOS_MEM_ACPI_RECLAIM || t == NTOS_MEM_ACPI_NVS || t == NTOS_MEM_LOADER ||
             t == NTOS_MEM_BOOTDATA) && p >= g_mmap[i].base && p + len <= g_mmap[i].base + g_mmap[i].length)
            return P2V(p);
    }
    if (p < MIB && p + len <= MIB) return P2V(p);       /* BIOS area is direct-mapped */
    return mmio_map(p, len);
}

static int csum_ok(const void *p, size_t n)
{
    uint8_t s = 0;
    for (size_t i = 0; i < n; i++) s = (uint8_t)(s + ((const uint8_t *)p)[i]);
    return s == 0;
}

static const struct sdt *map_sdt(paddr_t p)
{
    const struct sdt *h = acpi_map(p, sizeof(struct sdt));
    if (!h || h->len < sizeof *h || h->len > 16 * MIB) return 0;
    h = acpi_map(p, h->len);
    if (!h || !csum_ok(h, h->len)) return 0;
    return h;
}

static void parse_madt(const struct sdt *t)
{
    const uint8_t *p = (const uint8_t *)t + 44, *end = (const uint8_t *)t + t->len;
    g_acpi.lapic_addr = *(const uint32_t *)((const uint8_t *)t + 36);
    g_acpi.pic_compat = *(const uint32_t *)((const uint8_t *)t + 40) & 1;
    while (p + 2 <= end && p[1] >= 2) {
        uint8_t type = p[0], len = p[1];
        if (p + len > end) break;
        switch (type) {
        case 0: {                                       /* local APIC */
            uint32_t flags = *(const uint32_t *)(p + 4);
            if ((flags & 3) && g_acpi.ncpus < MAX_CPUS) {
                g_acpi.cpus[g_acpi.ncpus].uid = p[2];
                g_acpi.cpus[g_acpi.ncpus].apic_id = p[3];
                g_acpi.cpus[g_acpi.ncpus].enabled = 1;
                g_acpi.ncpus++;
            }
            break;
        }
        case 1:                                         /* I/O APIC */
            if (g_acpi.nioapics < ACPI_MAX_IOAPIC) {
                g_acpi.ioapics[g_acpi.nioapics].id = p[2];
                g_acpi.ioapics[g_acpi.nioapics].addr = *(const uint32_t *)(p + 4);
                g_acpi.ioapics[g_acpi.nioapics].gsi_base = *(const uint32_t *)(p + 8);
                g_acpi.nioapics++;
            }
            break;
        case 2:                                         /* interrupt source override */
            if (g_acpi.niso < ACPI_MAX_ISO) {
                g_acpi.iso[g_acpi.niso].bus = p[2];
                g_acpi.iso[g_acpi.niso].source = p[3];
                g_acpi.iso[g_acpi.niso].gsi = *(const uint32_t *)(p + 4);
                g_acpi.iso[g_acpi.niso].flags = *(const uint16_t *)(p + 8);
                g_acpi.niso++;
            }
            break;
        case 5:                                         /* local APIC address override */
            g_acpi.lapic_addr = *(const uint64_t *)(p + 4);
            break;
        case 9: {                                       /* x2APIC */
            uint32_t flags = *(const uint32_t *)(p + 8);
            if ((flags & 3) && g_acpi.ncpus < MAX_CPUS) {
                g_acpi.cpus[g_acpi.ncpus].apic_id = *(const uint32_t *)(p + 4);
                g_acpi.cpus[g_acpi.ncpus].uid = *(const uint32_t *)(p + 12);
                g_acpi.cpus[g_acpi.ncpus].enabled = 1;
                g_acpi.ncpus++;
            }
            break;
        }
        }
        p += len;
    }
}

static void parse_table(const struct sdt *t)
{
    if (!memcmp(t->sig, "APIC", 4)) parse_madt(t);
    else if (!memcmp(t->sig, "HPET", 4) && t->len >= 44) g_acpi.hpet_addr = *(const uint64_t *)((const uint8_t *)t + 44);
    else if (!memcmp(t->sig, "FACP", 4)) g_acpi.have_fadt = 1;
    else if (!memcmp(t->sig, "MCFG", 4)) {
        for (const uint8_t *e = (const uint8_t *)t + 44; e + 16 <= (const uint8_t *)t + t->len && g_acpi.nmcfg < ACPI_MAX_MCFG; e += 16) {
            g_acpi.mcfg[g_acpi.nmcfg].base = *(const uint64_t *)e;
            g_acpi.mcfg[g_acpi.nmcfg].seg = *(const uint16_t *)(e + 8);
            g_acpi.mcfg[g_acpi.nmcfg].bus_start = e[10];
            g_acpi.mcfg[g_acpi.nmcfg].bus_end = e[11];
            g_acpi.nmcfg++;
        }
    }
}

void acpi_init(void)
{
    memset(&g_acpi, 0, sizeof g_acpi);
    g_acpi.lapic_addr = 0xFEE00000;
    if (!g_bi.rsdp_addr) { kprintf("NTOS: acpi: no RSDP\n"); goto fallback; }
    const struct rsdp *r = acpi_map(g_bi.rsdp_addr, sizeof *r);
    if (memcmp(r->sig, "RSD PTR ", 8) || !csum_ok(r, 20)) { kprintf("NTOS: acpi: bad RSDP\n"); goto fallback; }

    int use_xsdt = r->rev >= 2 && r->xsdt && csum_ok(r, r->length);
    const struct sdt *root = map_sdt(use_xsdt ? r->xsdt : r->rsdt);
    if (!root) { kprintf("NTOS: acpi: bad root table\n"); goto fallback; }
    size_t esz = use_xsdt ? 8 : 4;
    for (const uint8_t *e = (const uint8_t *)root + sizeof *root; e + esz <= (const uint8_t *)root + root->len; e += esz) {
        paddr_t p = use_xsdt ? *(const uint64_t *)e : *(const uint32_t *)e;
        const struct sdt *t = map_sdt(p);
        if (t) parse_table(t);
    }
    g_acpi.ok = g_acpi.ncpus > 0;
fallback:
    if (!g_acpi.ncpus) {                    /* no MADT: assume the boot CPU only, default LAPIC */
        g_acpi.cpus[0].apic_id = apic_id_early();
        g_acpi.cpus[0].enabled = 1;
        g_acpi.ncpus = 1;
    }
    kprintf("NTOS: acpi %s cpus=%u ioapics=%u\n", g_acpi.ok ? "ok" : "FALLBACK", g_acpi.ncpus, g_acpi.nioapics);
}
