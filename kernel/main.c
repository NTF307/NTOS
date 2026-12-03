/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS kernel stub: proves the boot path. Real kernel replaces this file. */
#include "kernel.h"

NTOS_NORETURN void halt_forever(void)
{
    for (;;) __asm__ volatile("cli; hlt");
}

__attribute__((section(".text.entry")))
NTOS_NORETURN void kernel_entry(struct ntos_bootinfo *bi)
{
    serial_init();

    if (!bi || bi->magic != NTOS_BOOTINFO_MAGIC || bi->version != NTOS_BOOTINFO_VERSION) {
        kprintf("NTOS: bad bootinfo (bi=%p magic=%llx version=%u)\r\n", (void *)bi,
                bi ? (unsigned long long)bi->magic : 0ull, bi ? bi->version : 0u);
        halt_forever();
    }

    const char *src = bi->boot_source == NTOS_BOOT_BIOS ? "bios"
                    : bi->boot_source == NTOS_BOOT_UEFI ? "uefi" : "unknown";
    kprintf("NTOS: kernel ok source=%s fb=%ux%u mmap=%u ramdisk=%llu\r\n", src,
            bi->fb.phys_addr ? bi->fb.width : 0, bi->fb.phys_addr ? bi->fb.height : 0,
            bi->mmap_count, (unsigned long long)bi->ramdisk_size);

    kprintf("NTOS (C) 2026 NTF307 - GPLv3\r\n");
    fb_splash(&bi->fb, "NTOS");
    halt_forever();
}
