/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS kernel entry and boot sequence. */
#include "proc.h"
#include "blk.h"
#include "input.h"
#include "power.h"

struct ntos_bootinfo g_bi;
struct ntos_mem_region g_mmap[1024];
uint32_t g_mmap_count;
char g_cmdline[256];

void kernel_halt_forever(void) { cpu_halt_forever(); }

int cmdline_has(const char *word)
{
    size_t n = strlen(word);
    for (const char *p = g_cmdline; *p;) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        if ((size_t)(e - p) >= n && !strncmp(p, word, n) && (p[n] == 0 || p[n] == ' ' || p[n] == '=')) return 1;
        p = e;
    }
    return 0;
}

const char *cmdline_get(const char *key)
{
    size_t n = strlen(key);
    for (const char *p = g_cmdline; *p;) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        if ((size_t)(e - p) > n && !strncmp(p, key, n) && p[n] == '=') return p + n + 1;
        p = e;
    }
    return 0;
}

/* One hook point per boot stage; the splash progress bar will be driven from here.
 * Override by providing a non-weak kernel_stage_hook() elsewhere. */
__attribute__((weak)) void kernel_stage_hook(const char *stage, unsigned permille) { (void)stage; (void)permille; }
#define STAGE(name, permille) kernel_stage_hook(name, permille)

static void kmain(void)
{
    STAGE("cpu", 50);
    heap_init();
    struct cpu *bsp = cpu_alloc(0, apic_id_early());
    idt_init();
    gdt_init_cpu(bsp);
    idt_load();

    /* our own page tables and stack are live: the loader's memory is ours now */
    pmm_reclaim_loader(g_mmap, g_mmap_count);
    kprintf("NTOS: mem total=%llu free=%llu\n", (unsigned long long)(pmm_total_pages() * PAGE_SIZE / MIB),
            (unsigned long long)(pmm_free_pages() * PAGE_SIZE / MIB));
    STAGE("mem", 150);
    fb_init(&g_bi.fb);
    gfx_early_init();
    if (!gfx_available()) fb_splash("NTOS");

    STAGE("acpi", 250);
    acpi_init();
    apic_init_bsp();
    ioapic_init();
    apic_calibrate();
    kprintf("NTOS: hardening: SMEP=%d SMAP=%d UMIP=%d\n", !!(g_cr4_hard & CR4_SMEP), !!(g_cr4_hard & CR4_SMAP), !!(g_cr4_hard & CR4_UMIP));
    STAGE("time", 400);
    sched_init_bsp();
    apic_timer_start();
    __asm__ volatile("sti");
    workq_init();
    STAGE("smp", 550);
    smp_init();
    STAGE("pci", 750);
    pci_init();
    net_start();
    STAGE("sched", 900);
    sched_selftest();
    irq_selftest();
    STAGE("done", 1000);

    const char *pt = cmdline_get("panictest");
    if (pt) panic_test(pt);

    /* userspace: file system, console, input, then PID 1 */
    vfs_init();
    kprintf(vfs_sys_files() > 0 ? "NTOS: vfs ok files=%d\n" : "NTOS: vfs FAIL files=%d\n", vfs_sys_files());
    blk_init();
    diskfs_mount_boot();
    media_start();
    diskfs_cdpoll_start();
    persist_restore();                                         /* /config comes back before the first process starts */
    logdisk_start();                                           /* log=disk: boot log to /disk/LOG.TXT */
    const char *dt = cmdline_get("disktest");
    if (dt && !strncmp(dt, "usbio", 5)) diskfs_usbio_start();
    else if (dt && !strncmp(dt, "mmcio", 5)) diskfs_mmcio_start();
    else if (dt && !strncmp(dt, "usbmulti", 8)) diskfs_usbmulti_start();
    else if (dt && !strncmp(dt, "bootback", 8)) diskfs_bootback_start();
    else if (dt && !strncmp(dt, "home", 4)) diskfs_home_test(!strcmp(dt, "homefull") ? 1 : !strcmp(dt, "homedisk") ? 2 : !strcmp(dt, "homedel") ? 3 : 0);
    else if (dt && !strncmp(dt, "floppy", 6)) diskfs_floppytest_start();
    else if (dt && !strncmp(dt, "usbmedia", 8)) diskfs_usbmedia_start();
    else if (dt && !strncmp(dt, "usbhot", 6)) diskfs_usbhot_start();
    else if (dt && !strcmp(dt, "ahcihot")) diskfs_ahcihot_start();
    else if (dt && !strncmp(dt, "blkbench", 8)) diskfs_blkbench_start();
    else if (dt && !strcmp(dt, "cdrom")) diskfs_cdtest();
    else if (dt && !strcmp(dt, "cdchange")) diskfs_cdchange_start();
    else if (dt && !strcmp(dt, "cdstore")) diskfs_cdstore_test();
    else if (dt && !strcmp(dt, "cdstick")) diskfs_cdstick_test();
    else if (dt && !strncmp(dt, "configq", 7)) diskfs_configq_test();
    else if (dt && !strncmp(dt, "config", 6)) diskfs_config_test();
    else if (dt && !strncmp(dt, "churn", 5)) diskfs_churn();
    else if (dt && !strncmp(dt, "persist", 7)) diskfs_persist_test(strcmp(dt, "persist-nosync") != 0);
    else if (cmdline_has("disktest")) diskfs_selftest();
    const char *plate = cmdline_get("latepanic");          /* after the disks are up (log=disk panic dump test) */
    if (plate) {
        sleep_ms(3000);
        if (cmdline_has("log")) for (int i = 0; i < 360 && !logdisk_armed(); i++) sleep_ms(500);     /* the panic file takes a while on a floppy */
        panic_test(plate);
    }
    int gui = gfx_available() && !cmdline_has("console");
    if (!gui) console_init();                                  /* console=1 (or no framebuffer): text console + shell */
    if (input_init() == 0) kprintf("NTOS: input ok\n");
    else kprintf("NTOS: input FAIL\n");
    if (!gui) tty_start();
    proc_start_init(gui);
    pwrbtn_start(gui);                                         /* ACPI power / sleep button (fixed events) */
    for (;;) sleep_ms(1000);
}

__attribute__((section(".text.entry")))
NTOS_NORETURN void kernel_entry(struct ntos_bootinfo *bi)
{
    serial_init();

    if (!bi || bi->magic != NTOS_BOOTINFO_MAGIC || bi->version != NTOS_BOOTINFO_VERSION) {
        kprintf("NTOS: bad bootinfo (bi=%p magic=%llx version=%u)\r\n", (void *)bi,
                bi ? (unsigned long long)bi->magic : 0ull, bi ? bi->version : 0u);
        cpu_halt_forever();
    }
    g_bi = *bi;                                   /* loader memory goes away: keep our own copy */
    g_mmap_count = bi->mmap_count < 1024 ? bi->mmap_count : 1024;
    memcpy(g_mmap, (const void *)(uintptr_t)bi->mmap_addr, g_mmap_count * sizeof g_mmap[0]);
    if (bi->bootlog_addr && bi->bootlog_len) {            /* the loader's lines ("NTOS stage2: ..."): only from a BOOTDATA region, at most 2 KiB */
        uint64_t a = bi->bootlog_addr, l = bi->bootlog_len < NTOS_BOOTLOG_MAX ? bi->bootlog_len : NTOS_BOOTLOG_MAX;
        for (uint32_t i = 0; i < g_mmap_count; i++)
            if (g_mmap[i].type == NTOS_MEM_BOOTDATA && a >= g_mmap[i].base && a + l <= g_mmap[i].base + g_mmap[i].length) {
                klog_prepend((const char *)(uintptr_t)a, (size_t)l);
                break;
            }
    }
    if (bi->cmdline_addr) {
        const char *s = (const char *)(uintptr_t)bi->cmdline_addr;
        size_t i = 0;
        for (; i < sizeof g_cmdline - 1 && s[i] && s[i] != '\r' && s[i] != '\n'; i++) g_cmdline[i] = s[i];
        g_cmdline[i] = 0;
    }

    const char *src = bi->boot_source == NTOS_BOOT_BIOS ? "bios"
                    : bi->boot_source == NTOS_BOOT_UEFI ? "uefi" : "unknown";
    kprintf("NTOS: kernel ok source=%s fb=%ux%u mmap=%u ramdisk=%llu\r\n", src,
            bi->fb.phys_addr ? bi->fb.width : 0, bi->fb.phys_addr ? bi->fb.height : 0,
            bi->mmap_count, (unsigned long long)bi->ramdisk_size);
    kprintf("NTOS (C) 2026 NTF307 - GPLv3\r\n");
    if (g_cmdline[0]) kprintf("NTOS: cmdline: %s\n", g_cmdline);

    pmm_init(g_mmap, g_mmap_count);
    vmm_init_and_switch(kmain);
}
