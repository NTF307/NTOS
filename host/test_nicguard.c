/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Host test for the NIC probe guards (drivers/net/nic_guard.h): a device that is not a network controller, or whose
 * BAR is missing, of the wrong kind or implausible, must be left alone. */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include "../drivers/net/nic_guard.h"
#include "../drivers/net/nic_guard.c"

static int g_pass, g_fail, g_logged;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

void kprintf(const char *fmt, ...) { (void)fmt; g_logged++; }

int main(void)
{
    /* pure check: class, BAR address, kind, size */
    CHECK(nic_check(0x02, 0, 0xFEB00000, 0x20000, 0x10000, 0) == NIC_OK);
    CHECK(nic_check(0x02, 0, 0xFEB00000, 0, 0x10000, 0) == NIC_OK);                  /* size not decoded: let through */
    CHECK(nic_check(0x01, 0, 0xFEB00000, 0x20000, 0x10000, 0) == NIC_BAD_CLASS);     /* mass storage with a NIC's id */
    CHECK(nic_check(0x03, 0, 0xFEB00000, 0x20000, 0x10000, 0) == NIC_BAD_CLASS);     /* display */
    CHECK(nic_check(0x02, 0, 0, 0x20000, 0x10000, 0) == NIC_NO_BAR);
    CHECK(nic_check(0x02, 1, 0xC000, 0x100, 0x10000, 0) == NIC_BAR_KIND);            /* I/O where memory is needed */
    CHECK(nic_check(0x02, 0, 0xFEB00000, 0x100, 0x100, 1) == NIC_BAR_KIND);          /* memory where I/O is needed */
    CHECK(nic_check(0x02, 0, 0xFEB00000, 0x1000, 0x10000, 0) == NIC_BAR_SMALL);
    CHECK(nic_check(0x02, 0, 0xFEB00000, NIC_BAR_MAX + 1, 0x10000, 0) == NIC_BAR_HUGE);
    CHECK(nic_check(0x02, 0, 0xFEB00000, NIC_BAR_MAX, 0x10000, 0) == NIC_OK);
    CHECK(nic_check(0x02, 1, 0xC000, 0x100, 0x100, 1) == NIC_OK);                    /* rtl8139: I/O BAR */

    /* the wrapper: the right errors, and it logs when it refuses */
    struct ntos_pci_dev pd;
    memset(&pd, 0, sizeof pd);
    pd.vendor = 0x8086; pd.device = 0x10D3; pd.class_code = 0x02;
    pd.bar[0] = 0xFEB00000; pd.bar_size[0] = 0x20000;
    g_logged = 0;
    CHECK(nic_guard(&pd, 0, 0, 0x10000, "t") == 0 && g_logged == 0);
    pd.class_code = 0x0C;                                                           /* e.g. a USB controller */
    CHECK(nic_guard(&pd, 0, 0, 0x10000, "t") == -NTOS_ENOENT && g_logged == 1);
    pd.class_code = 0x02; pd.bar_is_io[0] = 1;
    CHECK(nic_guard(&pd, 0, 0, 0x10000, "t") == -NTOS_ENOENT && g_logged == 2);
    CHECK(nic_guard(&pd, 7, 0, 0x10000, "t") == -NTOS_ENOENT);                      /* a BAR number out of range */
    CHECK(nic_guard(&pd, -1, 0, 0x10000, "t") == -NTOS_ENOENT);
    printf("nic guard: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail != 0;
}
