/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* USB ids that the Realtek RTL8152/RTL8153 driver (kernel/usb/usb_ure.c) claims, as one X-macro list shared by the driver's
 * match hook and the host test (host/test_ure.c). Pure C. The list is the set of RTL8152/RTL8153-family products in the
 * OpenBSD usbdevs table (ure(4)); the chip itself is identified at start by PLA_TCR1, not by the id. RTL8156/8157/8159 (2.5/5/10 GbE)
 * and the RTL8153D are not covered. */
#ifndef NTOS_URE_IDS_H
#define NTOS_URE_IDS_H
#include <stdint.h>

#define URE_IDS(X) \
    X(0x0bda, 0x8152, "Realtek RTL8152")        X(0x0bda, 0x8050, "Realtek RTL8152B")      X(0x0bda, 0x8153, "Realtek RTL8153") \
    X(0x050d, 0x047a, "Belkin RTL8152B")        X(0x050d, 0x048a, "Belkin RTL8153") \
    X(0x30da, 0x5101, "CLEVO RTL8153B") \
    X(0x2d1c, 0x8153, "Club 3D RTL8153") \
    X(0x2001, 0x7e34, "D-Link RTL8153")         X(0x2001, 0xa710, "D-Link RTL8153") \
    X(0x30f3, 0x0419, "Dynabook RTL8153B")      X(0x30f3, 0x0425, "Dynabook RTL8153B") \
    X(0x056e, 0x4013, "Elecom RTL8153B") \
    X(0x0f21, 0x8153, "IOI RTL8153") \
    X(0x17ef, 0x3069, "Lenovo RTL8153B")        X(0x17ef, 0x3098, "Lenovo RTL8153B")       X(0x17ef, 0x309b, "Lenovo RTL8153B") \
    X(0x17ef, 0x309c, "Lenovo RTL8153B")        X(0x17ef, 0x309d, "Lenovo RTL8153B")       X(0x17ef, 0x7205, "Lenovo RTL8153") \
    X(0x17ef, 0x720b, "Lenovo RTL8153")         X(0x17ef, 0x720c, "Lenovo RTL8153")        X(0x17ef, 0x7214, "Lenovo RTL8153B") \
    X(0x17ef, 0x721e, "Lenovo RTL8153B")        X(0x17ef, 0x8153, "Lenovo RTL8153B")       X(0x17ef, 0xa359, "Lenovo RTL8153B") \
    X(0x043e, 0x9819, "LG RTL8153")             X(0x043e, 0x9820, "LG RTL8153") \
    X(0x208e, 0xd003, "Luxshare RTL8153") \
    X(0x2b73, 0x0007, "Pioneer DJ RTL8152B")    X(0x2b73, 0x0031, "Pioneer DJ RTL8153B") \
    X(0x04e8, 0xa101, "Samsung RTL8153") \
    X(0x0930, 0x0416, "Toshiba RTL8153B") \
    X(0x2357, 0x0602, "TP-Link RTL8152B")       X(0x2357, 0x0603, "TP-Link RTL8152B") \
    X(0x1025, 0x104e, "TTL RTL8153") \
    X(0x14ff, 0x1400, "Twinhead RTL8153B") \
    X(0x2717, 0x0011, "Xiaomi RTL8152B") \
    X(0x045e, 0x07ab, "Microsoft Surface Dock Ethernet") X(0x045e, 0x07c6, "Microsoft Surface Dock Ethernet") \
    X(0x045e, 0x0927, "Microsoft Surface Ethernet")       X(0x045e, 0x0c5e, "Microsoft Ethernet") \
    X(0x0955, 0x09ff, "NVIDIA Tegra Ethernet") \
    X(0x2357, 0x0601, "TP-Link EU300") \
    X(0x13b1, 0x0041, "Linksys USB3GIGV1") \
    X(0x17ef, 0x3052, "Lenovo Tablet Dock")        X(0x17ef, 0x3057, "Lenovo WiGig Dock")    X(0x17ef, 0x3062, "Lenovo USB-C Dock Ethernet") \
    X(0x17ef, 0x3065, "Lenovo TB3 Graphics Dock")  X(0x17ef, 0x3082, "Lenovo TB3 Dock Gen 2") X(0x17ef, 0x304f, "Lenovo OneLink Pro") \
    X(0x17ef, 0x3054, "Lenovo OneLink+ Dock")      X(0x17ef, 0x720a, "Lenovo OneLink")       X(0x17ef, 0xa387, "Lenovo USB-C Dock Gen 2") \
    X(0x17ef, 0xa3c1, "Lenovo TB3 Dock")

struct ure_id { uint16_t vid, pid; const char *name; };

static const struct ure_id ure_ids_tab[] = {
#define X(v, p, n) { v, p, n },
    URE_IDS(X)
#undef X
};
#define URE_NIDS ((int)(sizeof ure_ids_tab / sizeof ure_ids_tab[0]))

static inline const struct ure_id *ure_lookup(uint16_t vid, uint16_t pid)
{
    for (int i = 0; i < URE_NIDS; i++)
        if (ure_ids_tab[i].vid == vid && ure_ids_tab[i].pid == pid) return &ure_ids_tab[i];
    return 0;
}

#endif
