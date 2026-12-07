/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Intel PCH integrated gigabit MACs (I217, I218, I219): the PCI device ids this driver claims, in one X-macro list so the
 * driver's id table, the generation lookup and the host unit test (host/test_e1000.c) cannot drift apart.
 * Pure C, no kernel includes.
 *
 * Generations: LPT = I217/I218 (Lynx Point / Wildcat Point), SPT = I219 on Sunrise Point / Kaby Lake,
 * CNP = I219 on Cannon Point and every later PCH (Comet Lake, Ice Lake, Tiger Lake, Alder/Raptor Lake, Meteor Lake 0x550A-0x550D,
 * Lunar Lake 0x550E-0x5511, Arrow Lake 0x57A0/0x57A1, Panther Lake 0x57B3-0x57B8). These newer ids run the CNP bring-up.
 * Not covered: I225/I226 (igc, a different driver). */
#ifndef NTOS_E1000_IDS_H
#define NTOS_E1000_IDS_H
#include <stdint.h>

enum { E1K_GEN_LEGACY = 0, E1K_GEN_LPT = 1, E1K_GEN_SPT = 2, E1K_GEN_CNP = 3 };

#define E1K_PCH_IDS(X) \
    X(0x153A, LPT, "I217-LM")   X(0x153B, LPT, "I217-V") \
    X(0x1559, LPT, "I218-V")    X(0x155A, LPT, "I218-LM")  X(0x15A0, LPT, "I218-LM2") \
    X(0x15A1, LPT, "I218-V2")   X(0x15A2, LPT, "I218-LM3") X(0x15A3, LPT, "I218-V3") \
    X(0x156F, SPT, "I219-LM")   X(0x1570, SPT, "I219-V")   X(0x15B7, SPT, "I219-LM2") \
    X(0x15B8, SPT, "I219-V2")   X(0x15B9, SPT, "I219-LM3") X(0x15D7, SPT, "I219-LM4") \
    X(0x15D8, SPT, "I219-V4")   X(0x15E3, SPT, "I219-LM5") X(0x15D6, SPT, "I219-V5") \
    X(0x15BD, CNP, "I219-LM6")  X(0x15BE, CNP, "I219-V6")  X(0x15BB, CNP, "I219-LM7") \
    X(0x15BC, CNP, "I219-V7")   X(0x15DF, CNP, "I219-LM8") X(0x15E0, CNP, "I219-V8") \
    X(0x15E1, CNP, "I219-LM9")  X(0x15E2, CNP, "I219-V9")  X(0x0D4E, CNP, "I219-LM10") \
    X(0x0D4F, CNP, "I219-V10")  X(0x0D4C, CNP, "I219-LM11") X(0x0D4D, CNP, "I219-V11") \
    X(0x0D53, CNP, "I219-LM12") X(0x0D55, CNP, "I219-V12") X(0x15FB, CNP, "I219-LM13") \
    X(0x15FC, CNP, "I219-V13")  X(0x15F9, CNP, "I219-LM14") X(0x15FA, CNP, "I219-V14") \
    X(0x15F4, CNP, "I219-LM15") X(0x15F5, CNP, "I219-V15") X(0x1A1E, CNP, "I219-LM16") \
    X(0x1A1F, CNP, "I219-V16")  X(0x1A1C, CNP, "I219-LM17") X(0x1A1D, CNP, "I219-V17") \
    X(0x0DC5, CNP, "I219-LM23") X(0x0DC6, CNP, "I219-V23") X(0x0DC7, CNP, "I219-LM22") \
    X(0x0DC8, CNP, "I219-V22") X(0x550A, CNP, "I219-LM18") X(0x550B, CNP, "I219-V18") \
    X(0x550C, CNP, "I219-LM19") X(0x550D, CNP, "I219-V19") X(0x550E, CNP, "I219-LM20") \
    X(0x550F, CNP, "I219-V20") X(0x5510, CNP, "I219-LM21") X(0x5511, CNP, "I219-V21") \
    X(0x57A0, CNP, "I219-LM24") X(0x57A1, CNP, "I219-V24") X(0x57B3, CNP, "I219-LM25") \
    X(0x57B4, CNP, "I219-V25") X(0x57B5, CNP, "I219-LM26") X(0x57B6, CNP, "I219-V26") \
    X(0x57B7, CNP, "I219-LM27") X(0x57B8, CNP, "I219-V27")

struct e1k_pch_id { uint16_t device; uint8_t gen; const char *name; };

static const struct e1k_pch_id e1k_pch_ids[] = {
#define X(id, g, n) { id, E1K_GEN_##g, n },
    E1K_PCH_IDS(X)
#undef X
};
#define E1K_PCH_NIDS ((int)(sizeof e1k_pch_ids / sizeof e1k_pch_ids[0]))

static inline const struct e1k_pch_id *e1k_pch_lookup(uint16_t device)
{
    for (int i = 0; i < E1K_PCH_NIDS; i++) if (e1k_pch_ids[i].device == device) return &e1k_pch_ids[i];
    return 0;
}

/* ICH/PCH register set differences the driver keys on */
#define E1K_IPGT_ICH 8u                 /* TIPG.IPGT for copper on ICH/PCH (10 on the discrete parts) */
#endif
