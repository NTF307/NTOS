/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Host test for the Intel 2.5 GbE id table (drivers/net/igc_ids.h): no duplicates, no overlap with the other Intel/Realtek NIC tables. */
#include <stdio.h>
#include <string.h>
#include "../drivers/net/igc_ids.h"
#include "../drivers/net/e1000_ids.h"
#include "../drivers/net/rtl_ids.h"

static int g_pass, g_fail;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void)
{
    for (int i = 0; i < IGC_NIDS; i++) {
        CHECK(igc_ids_tab[i].part == IGC_PART_I225 || igc_ids_tab[i].part == IGC_PART_I226);
        CHECK(igc_ids_tab[i].name && igc_ids_tab[i].name[0]);
        CHECK(!e1k_pch_lookup(igc_ids_tab[i].device));                 /* the e1000 PCH path owns those */
        CHECK(!rtl_lookup(igc_ids_tab[i].device));
        for (int j = i + 1; j < IGC_NIDS; j++) CHECK(igc_ids_tab[i].device != igc_ids_tab[j].device);
    }
    CHECK(IGC_NIDS >= 13);
    const struct igc_id *p;
    CHECK((p = igc_lookup(0x15F3)) && p->part == IGC_PART_I225 && !strcmp(p->name, "I225-V"));
    CHECK((p = igc_lookup(0x125C)) && p->part == IGC_PART_I226 && !strcmp(p->name, "I226-V"));
    CHECK((p = igc_lookup(0x3102)) && p->part == IGC_PART_I226);
    CHECK(!igc_lookup(0x15F4) && !igc_lookup(0x10D3) && !igc_lookup(0x1533) && !igc_lookup(0x8125) && !igc_lookup(0));
    CHECK(igc_status_speed(0) == 10 && igc_status_speed(1u << 6) == 100 && igc_status_speed(2u << 6) == 1000);
    CHECK(igc_status_speed((2u << 6) | (1u << 22)) == 2500);
    printf("igc ids: %d ids, %d passed, %d failed\n", IGC_NIDS, g_pass, g_fail);
    return g_fail != 0;
}
