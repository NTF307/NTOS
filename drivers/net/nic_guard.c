/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Probe guards shared by the NIC drivers (see nic_guard.h). */
#include "nic_guard.h"

/* pure check: class code, BAR kind/address/size, the smallest window the driver needs */
int nic_check(uint8_t class_code, int bar_is_io, uint64_t bar, uint64_t size, uint64_t min_size, int want_io)
{
    if (class_code != NIC_PCI_CLASS_NETWORK) return NIC_BAD_CLASS;
    if (!bar) return NIC_NO_BAR;
    if (!!bar_is_io != !!want_io) return NIC_BAR_KIND;
    if (size && size < min_size) return NIC_BAR_SMALL;
    if (size > NIC_BAR_MAX) return NIC_BAR_HUGE;
    return NIC_OK;
}

/* 0 = go on; otherwise logs why the device is left alone and returns -NTOS_ENOENT (probe: not mine) */
int nic_guard(const struct ntos_pci_dev *pd, int bar, int want_io, uint64_t min_size, const char *who)
{
    static const char *const why[] = { "ok", "not a network controller (PCI class)", "BAR missing", "BAR is the wrong kind",
                                       "BAR too small", "BAR implausibly large" };
    int r = bar < 0 || bar > 5 ? NIC_NO_BAR : nic_check(pd->class_code, pd->bar_is_io[bar], pd->bar[bar], pd->bar_size[bar], min_size, want_io);
    if (!r) return 0;
    kprintf("%s: %04x:%04x at %02x:%02x.%x ignored: %s (class %02x, BAR%d %llx size %llx)\n", who, pd->vendor, pd->device,
            pd->bus, pd->slot, pd->func, why[r], pd->class_code, bar, (unsigned long long)(bar >= 0 && bar < 6 ? pd->bar[bar] : 0),
            (unsigned long long)(bar >= 0 && bar < 6 ? pd->bar_size[bar] : 0));
    return -NTOS_ENOENT;
}
