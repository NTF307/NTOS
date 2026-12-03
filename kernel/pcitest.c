/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Tiny built-in driver that exercises the .ntos_drivers / probe() path:
 * binds to the PCI host bridge and only logs. */
#include "kernel.h"

static const struct ntos_pci_id ids[] = {
    { 0, 0, 0x06, 0x00, 0x00, 1 },
    { 0, 0, 0, 0, 0, 0 },
};

static int probe(struct ntos_pci_dev *d)
{
    kprintf("NTOS: driver pcitest bound to %02x:%02x.%u\n", d->bus, d->slot, d->func);
    return 0;
}

static const struct ntos_driver pcitest_driver = { "pcitest", ids, probe, 0 };
NTOS_DRIVER(pcitest_driver);
