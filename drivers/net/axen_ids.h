/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* USB ids that the ASIX AX88179 / AX88178A driver (kernel/usb/usb_axen.c) claims, as one X-macro list shared by the driver's match
 * hook and the host test (host/test_axen.c). Pure C. The AX88179 entries are the OpenBSD axen(4) table; 0b95:178a (AX88178A) is
 * in OpenBSD's source but switched off there as "not tested", and is as untested here. */
#ifndef NTOS_AXEN_IDS_H
#define NTOS_AXEN_IDS_H
#include <stdint.h>

#define AXEN_IDS(X) \
    X(0x0b95, 0x1790, "ASIX AX88179")      X(0x0b95, 0x178a, "ASIX AX88178A") \
    X(0x2001, 0x4a00, "D-Link DUB-1312")   X(0x17ef, 0x304b, "Lenovo AX88179 USB 3.0 Ethernet") \
    X(0x04e8, 0xa100, "Samsung AX88179")   X(0x0df6, 0x0072, "Sitecom LN-032")

struct axen_id { uint16_t vid, pid; const char *name; };

static const struct axen_id axen_ids_tab[] = {
#define X(v, p, n) { v, p, n },
    AXEN_IDS(X)
#undef X
};
#define AXEN_NIDS ((int)(sizeof axen_ids_tab / sizeof axen_ids_tab[0]))

static inline const struct axen_id *axen_lookup(uint16_t vid, uint16_t pid)
{
    for (int i = 0; i < AXEN_NIDS; i++)
        if (axen_ids_tab[i].vid == vid && axen_ids_tab[i].pid == pid) return &axen_ids_tab[i];
    return 0;
}

#endif
