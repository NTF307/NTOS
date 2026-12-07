/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Intel 2.5 GbE MACs (I225, I226): the PCI device ids igc.c claims, as one X-macro list shared by the driver's id table
 * and the host test (host/test_igc.c). Pure C, no kernel includes.
 * Parts: I225 = first generation (steppings with early silicon bugs), I226 = second generation. "Blank NVM" ids come up
 * without a MAC address in the NVM: the driver still claims them and falls back to a random locally administered address. */
#ifndef NTOS_IGC_IDS_H
#define NTOS_IGC_IDS_H
#include <stdint.h>

enum { IGC_PART_I225 = 1, IGC_PART_I226 = 2 };

#define IGC_IDS(X) \
    X(0x15F2, I225, "I225-LM")      X(0x15F3, I225, "I225-V")      X(0x0D9F, I225, "I225-IT") \
    X(0x15F8, I225, "I225-I")       X(0x3100, I225, "I225-K")      X(0x3101, I225, "I225-K2") \
    X(0x5502, I225, "I225-LMVP")    X(0x15FD, I225, "I225 (blank NVM)") \
    X(0x125B, I226, "I226-LM")      X(0x125C, I226, "I226-V")      X(0x125D, I226, "I226-IT") \
    X(0x3102, I226, "I226-K")       X(0x5503, I226, "I226-LMVP")   X(0x125E, I226, "I226 (blank NVM)")

struct igc_id { uint16_t device; uint8_t part; const char *name; };

static const struct igc_id igc_ids_tab[] = {
#define X(id, p, n) { id, IGC_PART_##p, n },
    IGC_IDS(X)
#undef X
};
#define IGC_NIDS ((int)(sizeof igc_ids_tab / sizeof igc_ids_tab[0]))

static inline const struct igc_id *igc_lookup(uint16_t device)
{
    for (int i = 0; i < IGC_NIDS; i++) if (igc_ids_tab[i].device == device) return &igc_ids_tab[i];
    return 0;
}

/* STATUS speed field: bits 7:6 = 10/100/1000, bit 22 = 2500 Mb/s */
static inline int igc_status_speed(uint32_t status)
{
    if (status & (1u << 22)) return 2500;
    switch ((status >> 6) & 3) { case 0: return 10; case 1: return 100; default: return 1000; }
}
#endif
