/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* ACPI fixed-hardware power and sleep buttons, without an AML interpreter.
 *
 * The FADT names the PM1 event block: a status half and an enable half (16 bits each, PM1a and maybe PM1b). A press of the
 * power button sets PWRBTN_STS (bit 8) when PWRBTN_EN is on and ACPI mode is enabled (SCI_EN); the sleep button is bit 9.
 * Buttons that firmware implements as control methods (FADT flags bit 4 / bit 5 set) are not visible this way.
 * The status is polled every 100 ms by a kernel thread: no SCI interrupt is unmasked, so a level-triggered SCI that
 * stays asserted for a source we cannot service (embedded controller, GPE) can never storm. All GPE enables are switched
 * off for the same reason: nothing here runs AML to service them.
 *
 * A press (debounced at 300 ms): with a desktop, NTOS_KEY_POWER / NTOS_KEY_SLEEP go through the normal input path (the
 * desktop routes them to its shell); in the text shell the kernel shuts down cleanly itself. There is no hard-off on a
 * held button: firmware cuts the power after about 4 seconds anyway. S3 sleep is not implemented. */
#include "kernel.h"
#include "power.h"
#include "input.h"
#include "arch/x86_64/arch.h"
#include <ntos/gfx.h>
#include <ntos/syscall.h>

#define PWRBTN_STS 0x0100u
#define SLPBTN_STS 0x0200u
#define PWRBTN_EN  0x0100u
#define SLPBTN_EN  0x0200u
#define SCI_EN     0x0001u
#define DEBOUNCE_MS 300

static int g_gui;

void udelay(uint32_t us);

static uint16_t rd16(const struct acpi_gas *g, uint32_t off) { return g->addr ? inw((uint16_t)(g->addr + off)) : 0; }
static void wr16(const struct acpi_gas *g, uint32_t off, uint16_t v) { if (g->addr) outw((uint16_t)(g->addr + off), v); }

static void gpe_off(uint32_t base, uint8_t len)             /* enable half off, then clear the status half (write 1 to clear) */
{
    if (!base || len < 2) return;
    uint32_t half = len / 2;
    for (uint32_t i = 0; i < half; i++) outb((uint16_t)(base + half + i), 0);
    for (uint32_t i = 0; i < half; i++) outb((uint16_t)(base + i), 0xFF);
}

static void press(const char *what, uint8_t key)
{
    kprintf("NTOS: power: %s button pressed\n", what);
    if (g_gui) {
        input_key(key, 1);
        input_key(key, 0);
        return;
    }
    if (key == NTOS_KEY_POWER) {
        kprintf("NTOS: power: no desktop, shutting down\n");
        power_syscall(0, NTOS_POWER_OFF);
    } else {
        kprintf("NTOS: power: sleep is not supported\n");
    }
}

static void btn_thread(void *arg)
{
    (void)arg;
    const struct acpi_fadt_info *f = acpi_fadt();
    uint64_t last = 0;
    for (;;) {
        sleep_ms(100);
        uint16_t sa = rd16(&f->pm1a_evt, 0), sb = f->pm1b_evt.space == 1 ? rd16(&f->pm1b_evt, 0) : 0;
        uint16_t st = (uint16_t)(sa | sb);
        if (!(st & (PWRBTN_STS | SLPBTN_STS))) continue;
        if (sa & (PWRBTN_STS | SLPBTN_STS)) wr16(&f->pm1a_evt, 0, sa & (PWRBTN_STS | SLPBTN_STS));      /* write 1 to clear */
        if (sb & (PWRBTN_STS | SLPBTN_STS)) wr16(&f->pm1b_evt, 0, sb & (PWRBTN_STS | SLPBTN_STS));
        uint64_t now = time_ms();
        if (last && now - last < DEBOUNCE_MS) continue;
        last = now;
        if (st & PWRBTN_STS) press("power", NTOS_KEY_POWER);
        else press("sleep", NTOS_KEY_SLEEP);
    }
}

void pwrbtn_start(int gui)
{
    g_gui = gui;
    if (cmdline_has("noacpibtn")) return;
    const struct acpi_fadt_info *f = acpi_fadt();
    if (!f->valid || !f->pm1a_evt.addr || f->pm1a_evt.space != 1 || f->pm1_evt_len < 4 || f->pm1a.space != 1 || !f->pm1a.addr) { kprintf("NTOS: power: no ACPI fixed event block, power button unavailable\n"); return; }
    uint16_t en = 0;
    if (!(f->flags & (1u << 4))) en |= PWRBTN_EN;
    if (!(f->flags & (1u << 5))) en |= SLPBTN_EN;
    if (!en) { kprintf("NTOS: power: the power button is a control method (no AML interpreter), not handled\n"); return; }
    int sci = (inw((uint16_t)f->pm1a.addr) & SCI_EN) != 0;
    if (!sci && f->smi_cmd && f->acpi_enable) {
        outb((uint16_t)f->smi_cmd, f->acpi_enable);                         /* hand the hardware to the OS; never wait long for it */
        for (int i = 0; i < 300 && !sci; i++) { udelay(1000); sci = (inw((uint16_t)f->pm1a.addr) & SCI_EN) != 0; }
    }
    gpe_off(f->gpe0, f->gpe0_len);
    gpe_off(f->gpe1, f->gpe1_len);
    uint32_t half = f->pm1_evt_len / 2u;
    struct acpi_gas ea = f->pm1a_evt, eb = f->pm1b_evt;
    wr16(&ea, 0, 0xFFFF);                                                   /* clear what is pending, then enable only our two */
    wr16(&ea, half, en);
    if (eb.addr && eb.space == 1) { wr16(&eb, 0, 0xFFFF); wr16(&eb, half, en); }
    kprintf("NTOS: power: ACPI %s button%s%s (SCI_EN %s, polled)\n", (en & PWRBTN_EN) ? "power" : "", (en == (PWRBTN_EN | SLPBTN_EN)) ? " + " : "",
            (en & SLPBTN_EN) ? "sleep" : "", sci ? "set" : "clear");
    thread_create("pwrbtn", btn_thread, 0);
}
