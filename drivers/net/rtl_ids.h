/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Realtek PCIe NIC ids that rtl8169.c claims, as one X-macro list shared by the driver's id table and the host test
 * (host/test_rtl.c). Pure C. Generation: G1 = 8169/8168/8111/8101-class gigabit (and fast ethernet) with the classic register
 * map; G25 = RTL8125 2.5 GbE, a different interrupt/doorbell/PHY-access layout.
 * G5 = RTL8126 (10EC:8126, 5 GbE): the RTL8125 path plus its own reset wait, interrupt-config and link-speed bits.
 * Not covered: RTL8127 (10 GbE) and the 8139/8129 families (rtl8139.c). */
#ifndef NTOS_RTL_IDS_H
#define NTOS_RTL_IDS_H
#include <stdint.h>

enum { RTL_GEN_1G = 1, RTL_GEN_2G5 = 2, RTL_GEN_5G = 3 };

#define RTL_IDS(X) \
    X(0x8169, 1G,  "RTL8169")   X(0x8168, 1G, "RTL8168/8111") X(0x8161, 1G, "RTL8168 (8161)") \
    X(0x8136, 1G,  "RTL8101/8102") \
    X(0x8125, 2G5, "RTL8125")   X(0x3000, 2G5, "RTL8125 (Killer E3000)") \
    X(0x8126, 5G,  "RTL8126")

struct rtl_id { uint16_t device; uint8_t gen; const char *name; };

static const struct rtl_id rtl_ids_tab[] = {
#define X(id, g, n) { id, RTL_GEN_##g, n },
    RTL_IDS(X)
#undef X
};
#define RTL_NIDS ((int)(sizeof rtl_ids_tab / sizeof rtl_ids_tab[0]))

static inline const struct rtl_id *rtl_lookup(uint16_t device)
{
    for (int i = 0; i < RTL_NIDS; i++) if (rtl_ids_tab[i].device == device) return &rtl_ids_tab[i];
    return 0;
}
#endif
