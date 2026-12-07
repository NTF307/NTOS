/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Host test for the Realtek NIC id table (drivers/net/rtl_ids.h). */
#include <stdio.h>
#include <string.h>
#include "../drivers/net/rtl_ids.h"

static int g_pass, g_fail;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void)
{
    for (int i = 0; i < RTL_NIDS; i++) {
        CHECK(rtl_ids_tab[i].gen == RTL_GEN_1G || rtl_ids_tab[i].gen == RTL_GEN_2G5);
        CHECK(rtl_ids_tab[i].name && rtl_ids_tab[i].name[0]);
        CHECK(rtl_ids_tab[i].device != 0x8139 && rtl_ids_tab[i].device != 0x8129);      /* rtl8139.c owns these */
        for (int j = i + 1; j < RTL_NIDS; j++) CHECK(rtl_ids_tab[i].device != rtl_ids_tab[j].device);
    }
    const struct rtl_id *p;
    CHECK((p = rtl_lookup(0x8169)) && p->gen == RTL_GEN_1G);
    CHECK((p = rtl_lookup(0x8168)) && p->gen == RTL_GEN_1G);
    CHECK((p = rtl_lookup(0x8125)) && p->gen == RTL_GEN_2G5 && !strcmp(p->name, "RTL8125"));
    CHECK((p = rtl_lookup(0x3000)) && p->gen == RTL_GEN_2G5);
    CHECK((p = rtl_lookup(0x8126)) && p->gen == RTL_GEN_5G && !strcmp(p->name, "RTL8126"));
    CHECK(!rtl_lookup(0x8127) && !rtl_lookup(0x8125 + 2));
    CHECK(!rtl_lookup(0x8139) && !rtl_lookup(0x10D3) && !rtl_lookup(0));
    printf("rtl ids: %d ids, %d passed, %d failed\n", RTL_NIDS, g_pass, g_fail);
    return g_fail != 0;
}
