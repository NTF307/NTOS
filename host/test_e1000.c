/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Host test for the Intel PCH NIC id table (drivers/net/e1000_ids.h). */
#include <stdio.h>
#include <string.h>
#include "../drivers/net/e1000_ids.h"

static int g_pass, g_fail;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void)
{
    /* no duplicate ids, none of the ids the legacy path owns, names non-empty, generation valid */
    for (int i = 0; i < E1K_PCH_NIDS; i++) {
        CHECK(e1k_pch_ids[i].gen >= E1K_GEN_LPT && e1k_pch_ids[i].gen <= E1K_GEN_CNP);
        CHECK(e1k_pch_ids[i].name && e1k_pch_ids[i].name[0]);
        CHECK(e1k_pch_ids[i].device != 0x100E && e1k_pch_ids[i].device != 0x100F && e1k_pch_ids[i].device != 0x10D3);   /* 82540EM, 82545EM-ish, 82574L stay on the old path */
        for (int j = i + 1; j < E1K_PCH_NIDS; j++) CHECK(e1k_pch_ids[i].device != e1k_pch_ids[j].device);
    }
    CHECK(E1K_PCH_NIDS >= 60);
    /* spot checks */
    const struct e1k_pch_id *p;
    CHECK((p = e1k_pch_lookup(0x153A)) && p->gen == E1K_GEN_LPT && !strcmp(p->name, "I217-LM"));
    CHECK((p = e1k_pch_lookup(0x15A3)) && p->gen == E1K_GEN_LPT);
    CHECK((p = e1k_pch_lookup(0x156F)) && p->gen == E1K_GEN_SPT && !strcmp(p->name, "I219-LM"));
    CHECK((p = e1k_pch_lookup(0x15D6)) && p->gen == E1K_GEN_SPT);
    CHECK((p = e1k_pch_lookup(0x15BD)) && p->gen == E1K_GEN_CNP);
    CHECK((p = e1k_pch_lookup(0x1A1F)) && p->gen == E1K_GEN_CNP && !strcmp(p->name, "I219-V16"));
    CHECK((p = e1k_pch_lookup(0x0DC8)) && p->gen == E1K_GEN_CNP);
    CHECK((p = e1k_pch_lookup(0x550A)) && p->gen == E1K_GEN_CNP && !strcmp(p->name, "I219-LM18"));      /* Meteor Lake */
    CHECK((p = e1k_pch_lookup(0x5511)) && !strcmp(p->name, "I219-V21"));                                /* Lunar Lake */
    CHECK((p = e1k_pch_lookup(0x57A1)) && !strcmp(p->name, "I219-V24"));                                /* Arrow Lake */
    CHECK((p = e1k_pch_lookup(0x57B8)) && !strcmp(p->name, "I219-V27"));                                /* Panther Lake */
    CHECK(!e1k_pch_lookup(0x5512) && !e1k_pch_lookup(0x57A2) && !e1k_pch_lookup(0x57B2) && !e1k_pch_lookup(0x57B9));
    /* not ours */
    CHECK(!e1k_pch_lookup(0x10D3) && !e1k_pch_lookup(0x100E) && !e1k_pch_lookup(0x1533) && !e1k_pch_lookup(0x15F2) && !e1k_pch_lookup(0));
    printf("e1000 pch ids: %d ids, %d passed, %d failed\n", E1K_PCH_NIDS, g_pass, g_fail);
    return g_fail != 0;
}
