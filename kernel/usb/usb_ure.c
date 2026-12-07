/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Realtek RTL8152 / RTL8153 / RTL8153B USB Ethernet adapters (USB 2.0 fast ethernet and USB 3.0 gigabit dongles, many docks) on the
 * USB core. Register meanings and the init sequences follow OpenBSD ure(4) (ISC) and the Realtek data sheets; the code is our own.
 * NOT TESTED ON HARDWARE (QEMU cannot emulate these chips): every init step logs a line so a failure shows where it stopped.
 *
 * The chip has two register spaces reached by vendor control requests (request 5, wValue = register, wIndex = space | byte enables):
 * PLA (the MAC/PHY side) and USB (the bus side); the PHY sits behind an "OCP" window in PLA space. One bulk-in endpoint carries
 * several received packets per transfer (framing and its parser: drivers/net/ure_frame.c, fuzzed on the host), one bulk-out the frames
 * to send, each with an 8-byte header. Link changes are found by polling PLA_PHYSTATUS twice a second. The device registers as an
 * ntos_netdev; unplugging unregisters it. Not covered: RTL8153D, RTL8156/8157/8159 (2.5/5/10 GbE), VLAN and checksum offload, multicast
 * filtering (all multicast is accepted), firmware patches for the PHY. */
#include "usb.h"
#include <ntos/netdev.h>
#include "../vfs.h"                                 /* random_bytes */
#include "../../drivers/net/ure_frame.h"
#include "../../drivers/net/ure_ids.h"

#define NRX    2
#define RXSZ   16384
#define NTX    4
#define TXSZ   2048

/* register spaces and byte-enable masks */
#define PLA 0x0100
#define USBS 0x0000
#define BE_DWORD 0xff
#define BE_WORD  0x33
#define BE_BYTE  0x11
#define BE_SIX   0x3f

/* PLA space */
#define PLA_IDR 0xc000
#define PLA_RCR 0xc010
#define PLA_RMS 0xc016
#define PLA_RXFIFO_CTRL0 0xc0a0
#define PLA_RXFIFO_CTRL1 0xc0a4
#define PLA_RXFIFO_CTRL2 0xc0a8
#define PLA_DMY_REG0 0xc0b0
#define PLA_FMC 0xc0b4
#define PLA_TEREDO_CFG 0xc0bc
#define PLA_MAR 0xcd00
#define PLA_BACKUP 0xd000
#define PLA_TEREDO_TIMER 0xd2cc
#define PLA_REALWOW_TIMER 0xd2e8
#define PLA_SUSPEND_FLAG 0xd38a
#define PLA_INDICATE_FLAG 0xd38c
#define PLA_EXTRA_STATUS 0xd398
#define PLA_LED_FEATURE 0xdd92
#define PLA_BOOT_CTRL 0xe004
#define PLA_LWAKE_CTRL 0xe007
#define PLA_GPHY_INTR_IMR 0xe022
#define PLA_MAC_PWR_CTRL 0xe0c0
#define PLA_MAC_PWR_CTRL2 0xe0ca
#define PLA_MAC_PWR_CTRL3 0xe0cc
#define PLA_MAC_PWR_CTRL4 0xe0ce
#define PLA_WDT6_CTRL 0xe428
#define PLA_TCR0 0xe610
#define PLA_TCR1 0xe612
#define PLA_MTPS 0xe615
#define PLA_TXFIFO_CTRL 0xe618
#define PLA_RSTTALLY 0xe800
#define PLA_CR 0xe813
#define PLA_CRWECR 0xe81c
#define PLA_CONFIG34 0xe820
#define PLA_PHY_PWR 0xe84c
#define PLA_OOB_CTRL 0xe84f
#define PLA_MISC_1 0xe85a
#define PLA_OCP_GPHY_BASE 0xe86c
#define PLA_SFF_STS_7 0xe8de
#define PLA_PHYSTATUS 0xe908
#define PLA_CONFIG6 0xe90a
/* USB space */
#define USB_USB2PHY 0xb41e
#define USB_SSPHYLINK1 0xb426
#define USB_SSPHYLINK2 0xb428
#define USB_U2P3_CTRL 0xb460
#define USB_CSR_DUMMY1 0xb464
#define USB_CSR_DUMMY2 0xb466
#define USB_CONNECT_TIMER 0xcbf8
#define USB_MSC_TIMER 0xcbfc
#define USB_BURST_SIZE 0xcfc0
#define USB_LPM_CONFIG 0xcfd8
#define USB_MISC_2 0xcfff
#define USB_USB_CTRL 0xd406
#define USB_TX_AGG 0xd40a
#define USB_RX_BUF_TH 0xd40c
#define USB_LPM_CTRL 0xd41a
#define USB_RX_EARLY_AGG 0xd42c
#define USB_RX_EARLY_SIZE 0xd42e
#define USB_PM_CTRL_STATUS 0xd432
#define USB_TX_DMA 0xd434
#define USB_UPT_RXDMA_OWN 0xd437
#define USB_TOLERANCE 0xd490
#define USB_BMU_RESET 0xd4b0
#define USB_UPS_CTRL 0xd800
#define USB_POWER_CUT 0xd80a
#define USB_MISC_0 0xd81a
#define USB_AFE_CTRL2 0xd824
#define USB_WDT11_CTRL 0xe43c
/* PHY (OCP) addresses */
#define OCP_ALDPS_CONFIG 0x2010
#define OCP_BASE_MII 0xa400
#define OCP_PHY_STATUS 0xa420
#define OCP_POWER_CFG 0xa430
#define OCP_ADC_CFG 0xbc06

enum { CH_8152 = 1, CH_8153, CH_8153B };

struct ure {
    struct usb_dev *d;
    struct ntos_netdev nd;
    struct usb_pipe *in, *out;
    uint8_t ch;
    uint16_t ver;
    volatile int gone, registered, thread_started, thread_done;
    volatile int ioerr;
    uint8_t *rx; paddr_t rx_phys;
    uint8_t *tx; paddr_t tx_phys;
    uint32_t rx_next, tx_next;
    volatile int tx_inflight;
    ntos_spinlock txlock;
    uint32_t errors, rx_drops;
};

/* ---- register access ------------------------------------------------------------------------------------------------ */
static void ctl(struct ure *e, int wr, uint16_t reg, uint16_t idx, void *buf, uint16_t len)
{
    if (usb_control(e->d, wr ? 0x40 : 0xC0, 5, reg, idx, buf, len) < 0) e->ioerr = 1;
}
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static uint32_t rd4(struct ure *e, uint16_t reg, uint16_t sp) { uint8_t t[4] = { 0, 0, 0, 0 }; ctl(e, 0, reg, sp, t, 4); return get32(t); }
static uint16_t rd2(struct ure *e, uint16_t reg, uint16_t sp)
{
    uint8_t t[4] = { 0, 0, 0, 0 };
    unsigned sh = (reg & 2) << 3;
    ctl(e, 0, (uint16_t)(reg & ~3), sp, t, 4);
    return (uint16_t)(get32(t) >> sh);
}
static uint8_t rd1(struct ure *e, uint16_t reg, uint16_t sp)
{
    uint8_t t[4] = { 0, 0, 0, 0 };
    unsigned sh = (reg & 3) << 3;
    ctl(e, 0, (uint16_t)(reg & ~3), sp, t, 4);
    return (uint8_t)(get32(t) >> sh);
}
static void wr4(struct ure *e, uint16_t reg, uint16_t sp, uint32_t v) { uint8_t t[4]; put32(t, v); ctl(e, 1, reg, (uint16_t)(sp | BE_DWORD), t, 4); }
static void wr2(struct ure *e, uint16_t reg, uint16_t sp, uint32_t v)
{
    uint8_t t[4];
    uint16_t be = BE_WORD;
    v &= 0xffff;
    if (reg & 2) { be = (uint16_t)(be << 2); v <<= 16; reg = (uint16_t)(reg & ~3); }
    put32(t, v);
    ctl(e, 1, reg, (uint16_t)(sp | be), t, 4);
}
static void wr1(struct ure *e, uint16_t reg, uint16_t sp, uint32_t v)
{
    uint8_t t[4];
    uint16_t be = BE_BYTE;
    unsigned sh = reg & 3;
    v &= 0xff;
    if (sh) { be = (uint16_t)(be << sh); v <<= sh << 3; reg = (uint16_t)(reg & ~3); }
    put32(t, v);
    ctl(e, 1, reg, (uint16_t)(sp | be), t, 4);
}
static void set1(struct ure *e, uint16_t r, uint16_t sp, uint32_t x) { wr1(e, r, sp, rd1(e, r, sp) | x); }
static void clr1(struct ure *e, uint16_t r, uint16_t sp, uint32_t x) { wr1(e, r, sp, rd1(e, r, sp) & ~x); }
static void set2(struct ure *e, uint16_t r, uint16_t sp, uint32_t x) { wr2(e, r, sp, rd2(e, r, sp) | x); }
static void clr2(struct ure *e, uint16_t r, uint16_t sp, uint32_t x) { wr2(e, r, sp, rd2(e, r, sp) & ~x); }
static void clr4(struct ure *e, uint16_t r, uint16_t sp, uint32_t x) { wr4(e, r, sp, rd4(e, r, sp) & ~x); }

static uint16_t phy_rd(struct ure *e, uint16_t a)
{
    wr2(e, PLA_OCP_GPHY_BASE, PLA, a & 0xf000);
    return rd2(e, (uint16_t)((a & 0x0fff) | 0xb000), PLA);
}
static void phy_wr(struct ure *e, uint16_t a, uint16_t v)
{
    wr2(e, PLA_OCP_GPHY_BASE, PLA, a & 0xf000);
    wr2(e, (uint16_t)((a & 0x0fff) | 0xb000), PLA, v);
}

/* ---- init steps (each logged) ----------------------------------------------------------------------------------------- */
static void step(const char *what) { kprintf("NTOS: usb ure: %s\n", what); }

static int wait_autoload(struct ure *e)
{
    for (int i = 0; i < 500 && !e->ioerr && !e->gone; i++) {
        if (rd2(e, PLA_BOOT_CTRL, PLA) & 0x0002) return 0;
        sleep_ms(20);
    }
    return -1;
}

static int wait_phy(struct ure *e, int desired)
{
    for (int i = 0; i < 500 && !e->ioerr && !e->gone; i++) {
        uint16_t r = phy_rd(e, OCP_PHY_STATUS) & 7;
        if (desired ? r == desired : (r == 3 || r == 5 || r == 2)) return 0;
        sleep_ms(20);
    }
    return -1;
}

static void tolerance(struct ure *e, uint8_t v)
{
    uint8_t u[8];
    for (int i = 0; i < 8; i++) u[i] = v;
    ctl(e, 1, USB_TOLERANCE, BE_SIX, u, 8);
}

static void init_8152(struct ure *e)
{
    phy_wr(e, OCP_ALDPS_CONFIG, 0x0200 | 0x0100 | 0x0010);            /* ALDPS off: ENPDNPS | LINKENA | DIS_SDSAVE */
    sleep_ms(20);
    if (e->ver == 0x4c00) clr2(e, PLA_LED_FEATURE, PLA, 0x0700);
    clr2(e, USB_UPS_CTRL, USBS, 0x0100);                              /* POWER_CUT */
    clr2(e, USB_PM_CTRL_STATUS, USBS, 0x0001);                        /* RESUME_INDICATE */
    set2(e, PLA_PHY_PWR, PLA, 0x0080 | 0x0040);
    uint32_t pc = rd4(e, PLA_MAC_PWR_CTRL, PLA);
    pc &= ~0x0f0f0f0fu;
    pc |= 0x07010f07u | 0x00004000u;
    wr4(e, PLA_MAC_PWR_CTRL, PLA, pc);
    wr2(e, PLA_GPHY_INTR_IMR, PLA, 0x0001 | 0x0002 | 0x0004 | 0x0008);
    set2(e, PLA_RSTTALLY, PLA, 0x0001);                               /* TALLY_RESET */
    clr2(e, USB_USB_CTRL, USBS, 0x0010 | 0x0080);                     /* Rx aggregation on */
}

static int init_8153(struct ure *e)
{
    tolerance(e, 0x00);
    step("waiting for the chip to load its configuration");
    if (wait_autoload(e) < 0) return -1;
    wait_phy(e, 0);
    if (e->ver == 0x5c00 || e->ver == 0x5c10 || e->ver == 0x5c20) phy_wr(e, OCP_ADC_CFG, 0x0100 | 0x0080 | 0x0040);
    if (wait_phy(e, 3) < 0) step("PHY did not settle, going on");
    clr2(e, USB_U2P3_CTRL, USBS, 0x0001);
    if (e->ver == 0x5c10) {
        uint16_t r = rd2(e, USB_SSPHYLINK2, USBS);
        r = (uint16_t)((r & ~0x3ffe) | (96 << 1));
        wr2(e, USB_SSPHYLINK2, USBS, r);
        set1(e, USB_USB2PHY, USBS, 0x0002 | 0x0001);
    } else if (e->ver == 0x5c20) {
        clr1(e, PLA_DMY_REG0, PLA, 0x0002);
    }
    if (e->ver == 0x5c20 || e->ver == 0x5c30) {
        if (rd2(e, USB_BURST_SIZE, USBS)) set1(e, USB_CSR_DUMMY1, USBS, 0x0001);
        else clr1(e, USB_CSR_DUMMY1, USBS, 0x0001);
    }
    set1(e, USB_CSR_DUMMY2, USBS, 0x0001);
    clr2(e, USB_WDT11_CTRL, USBS, 0x0001);
    clr2(e, PLA_LED_FEATURE, PLA, 0x0700);
    wr1(e, USB_LPM_CTRL, USBS, 0x30 | 0x02 | ((e->ver == 0x5c10 && e->d->speed < 4) ? 0x04 : 0x0c));
    uint16_t r = rd2(e, USB_AFE_CTRL2, USBS);
    r = (uint16_t)((r & ~0xf800) | 0xa000 | 0x0100);
    wr2(e, USB_AFE_CTRL2, USBS, r);
    wr2(e, USB_CONNECT_TIMER, USBS, 0x0001);
    clr2(e, USB_POWER_CUT, USBS, 0x0001 | 0x0008);
    clr2(e, USB_MISC_0, USBS, 0x0001);
    tolerance(e, 0xff);
    wr2(e, PLA_MAC_PWR_CTRL, PLA, 0);
    wr2(e, PLA_MAC_PWR_CTRL2, PLA, 0);
    wr2(e, PLA_MAC_PWR_CTRL3, PLA, 0);
    wr2(e, PLA_MAC_PWR_CTRL4, PLA, 0);
    clr2(e, USB_USB_CTRL, USBS, 0x0010 | 0x0080);
    set2(e, PLA_RSTTALLY, PLA, 0x0001);
    return 0;
}

static int init_8153b(struct ure *e)
{
    clr2(e, USB_LPM_CONFIG, USBS, 0x0001);
    step("waiting for the chip to load its configuration");
    if (wait_autoload(e) < 0) return -1;
    wait_phy(e, 0);
    if (wait_phy(e, 3) < 0) step("PHY did not settle, going on");
    clr2(e, USB_U2P3_CTRL, USBS, 0x0001);
    wr2(e, USB_MSC_TIMER, USBS, 4095);
    clr2(e, USB_POWER_CUT, USBS, 0x0001);
    clr2(e, USB_MISC_0, USBS, 0x0001);
    clr1(e, USB_POWER_CUT, USBS, 0x0010 | 0x0020);
    clr1(e, USB_MISC_2, USBS, 0x01 | 0x80);
    clr1(e, PLA_INDICATE_FLAG, PLA, 0x01);
    clr1(e, PLA_SUSPEND_FLAG, PLA, 0x01);
    clr2(e, PLA_EXTRA_STATUS, PLA, 0x0100);
    wr1(e, PLA_CRWECR, PLA, 0xc0);
    clr2(e, PLA_CONFIG34, PLA, 0x0008);
    wr1(e, PLA_CRWECR, PLA, 0x00);
    uint16_t r = rd2(e, PLA_EXTRA_STATUS, PLA);
    if (rd2(e, PLA_PHYSTATUS, PLA) & 0x0002) r |= 0x8000; else r &= (uint16_t)~0x8000;
    wr2(e, PLA_EXTRA_STATUS, PLA, r | 0x0001);
    if (e->d->speed >= 4) set2(e, USB_LPM_CONFIG, USBS, 0x0001);
    set2(e, PLA_MAC_PWR_CTRL2, PLA, 0x8000);
    clr2(e, USB_USB_CTRL, USBS, 0x0010 | 0x0080);
    set2(e, PLA_RSTTALLY, PLA, 0x0001);
    return 0;
}

static void disable_teredo(struct ure *e)
{
    if (e->ch == CH_8153B) wr1(e, PLA_TEREDO_CFG, PLA, 0xff);
    else clr2(e, PLA_TEREDO_CFG, PLA, 0x8000 | 0x00fe | 0x0001);
    wr2(e, PLA_WDT6_CTRL, PLA, 0x0010);
    wr2(e, PLA_REALWOW_TIMER, PLA, 0);
    wr4(e, PLA_TEREDO_TIMER, PLA, 0);
}

static void reset_mac(struct ure *e)
{
    wr1(e, PLA_CR, PLA, 0x10);                                        /* CR_RST */
    for (int i = 0; i < 1000 && !e->ioerr; i++) {
        if (!(rd1(e, PLA_CR, PLA) & 0x10)) return;
        sleep_ms(1);
    }
    step("MAC reset never completed");
}

static int wait_oob(struct ure *e)
{
    for (int i = 0; i < 1000 && !e->ioerr && !e->gone; i++) {
        if (rd1(e, PLA_OOB_CTRL, PLA) & 0x02) return 0;               /* LINK_LIST_READY */
        sleep_ms(1);
    }
    return -1;
}

/* what ure_init() does before the pipes start: quiesce the MAC, reset the packet engine, set the FIFO thresholds */
static int nic_reset(struct ure *e)
{
    if (e->ch == CH_8152) {
        phy_wr(e, OCP_ALDPS_CONFIG, 0x0200 | 0x0100 | 0x0010);
        sleep_ms(20);
    } else {
        if (e->ch == CH_8153B) clr2(e, USB_LPM_CONFIG, USBS, 0x0001); else tolerance(e, 0x00);
        clr2(e, USB_U2P3_CTRL, USBS, 0x0001);
        phy_wr(e, OCP_POWER_CFG, phy_rd(e, OCP_POWER_CFG) & ~0x0004);   /* ALDPS off */
        for (int i = 0; i < 20; i++) { sleep_ms(1); if (rd2(e, 0xe000, PLA) & 0x0100) break; }
    }
    clr4(e, PLA_RCR, PLA, 0x0f);                                       /* no receive filter while we reconfigure */
    set2(e, PLA_MISC_1, PLA, 0x0008);                                  /* RXDY_GATED_EN */
    disable_teredo(e);
    if (e->ch == CH_8152) { wr1(e, PLA_CRWECR, PLA, 0); wr1(e, PLA_CR, PLA, 0); }
    else { reset_mac(e); uint8_t b = rd1(e, USB_BMU_RESET, USBS) & ~0x03; wr1(e, USB_BMU_RESET, USBS, b); wr1(e, USB_BMU_RESET, USBS, b | 0x03u); }
    clr1(e, PLA_OOB_CTRL, PLA, 0x80);                                  /* NOW_IS_OOB */
    clr2(e, PLA_SFF_STS_7, PLA, 0x4000);                               /* MCU_BORW_EN */
    if (wait_oob(e) < 0) { step("timeout waiting for the OOB control"); return -1; }
    set2(e, PLA_SFF_STS_7, PLA, 0x8000);                               /* RE_INIT_LL */
    if (wait_oob(e) < 0) { step("timeout waiting for the OOB control"); return -1; }
    if (e->ch == CH_8152) {
        reset_mac(e);
        wr4(e, PLA_RXFIFO_CTRL0, PLA, 0x00080002);
        int full = e->d->speed == 1;
        wr4(e, PLA_RXFIFO_CTRL1, PLA, full ? 0x60 : 0x38);
        wr4(e, PLA_RXFIFO_CTRL2, PLA, full ? 0x78 : 0x48);
        wr4(e, PLA_TXFIFO_CTRL, PLA, 0x00400008);
        wr1(e, USB_TX_AGG, USBS, 0x03);
        wr4(e, USB_RX_BUF_TH, USBS, 0x7a120180);
        wr4(e, USB_TX_DMA, USBS, 0x00000001 | 0x00000100);
        wr2(e, PLA_RMS, PLA, 1522);
        set2(e, PLA_TCR0, PLA, 0x0080);                                /* AUTO_FIFO */
        phy_wr(e, OCP_ALDPS_CONFIG, 0x8000 | 0x0200 | 0x0100 | 0x0010);
        return 0;
    }
    wr2(e, PLA_RMS, PLA, 1522);
    wr1(e, PLA_MTPS, PLA, 192);
    set2(e, PLA_TCR0, PLA, 0x0080);
    reset_mac(e);
    wr4(e, PLA_RXFIFO_CTRL0, PLA, 0x00080002);
    wr2(e, PLA_RXFIFO_CTRL1, PLA, 0x00a0);
    wr2(e, PLA_RXFIFO_CTRL2, PLA, 0x0110);
    wr4(e, PLA_TXFIFO_CTRL, PLA, 0x01000008);
    if (e->ch == CH_8153B) {
        wr4(e, USB_RX_BUF_TH, USBS, 0x00010001);
        clr2(e, PLA_MAC_PWR_CTRL3, PLA, 0x4000);
    } else {
        set1(e, PLA_CONFIG6, PLA, 0x01);
        clr1(e, PLA_LWAKE_CTRL, PLA, 0x80);
        clr2(e, USB_SSPHYLINK1, USBS, 0x0002);
    }
    phy_wr(e, OCP_POWER_CFG, phy_rd(e, OCP_POWER_CFG) | 0x0004);        /* ALDPS on */
    if (e->ver == 0x5c20 || e->ver == 0x5c30) set2(e, USB_U2P3_CTRL, USBS, 0x0001);
    if (e->ch == CH_8153B) { if (e->d->speed >= 4) set2(e, USB_LPM_CONFIG, USBS, 0x0001); }
    else tolerance(e, 0xff);
    return 0;
}

/* receive buffer thresholds, MAC address, filter, enable (what ure_ifmedia_init() does) */
static void mac_up(struct ure *e)
{
    wr1(e, PLA_CRWECR, PLA, 0xc0);
    uint8_t m[8];
    for (int i = 0; i < 6; i++) m[i] = e->nd.mac[i];
    m[6] = m[7] = 0;
    ctl(e, 1, PLA_IDR, (uint16_t)(PLA | BE_SIX), m, 8);
    wr1(e, PLA_CRWECR, PLA, 0x00);
    if (e->ch != CH_8152) {
        uint32_t reg = RXSZ - (1500 + 14 + 4 + 4) - URE_RXHDR_LEN - URE_RX_ALIGN;
        if (e->ch == CH_8153B) {
            wr2(e, USB_RX_EARLY_SIZE, USBS, reg / URE_RX_ALIGN);
            wr2(e, USB_RX_EARLY_AGG, USBS, 158);
            wr2(e, USB_PM_CTRL_STATUS, USBS, 1875);
            if (e->d->speed == 3) { uint16_t l = rd2(e, 0xb45e, USBS); wr2(e, 0xb45e, USBS, (uint16_t)((l & ~0x0f) | 0x01)); }
        } else {
            wr2(e, USB_RX_EARLY_SIZE, USBS, reg / 4);
            uint32_t coal = e->d->speed >= 4 ? 85000u : e->d->speed == 3 ? 250000u : 524280u;
            wr2(e, USB_RX_EARLY_AGG, USBS, coal / 8);
        }
    }
    uint8_t h[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };                 /* all multicast */
    ctl(e, 1, PLA_MAR, (uint16_t)(PLA | BE_DWORD), h, 8);
    uint32_t rcr = rd4(e, PLA_RCR, PLA) & ~0x0fu;
    wr4(e, PLA_RCR, PLA, rcr | 0x02 | 0x08 | 0x04);                                    /* directed, broadcast, multicast */
    clr2(e, PLA_FMC, PLA, 0x0001);
    set2(e, PLA_FMC, PLA, 0x0001);
    set1(e, PLA_CR, PLA, 0x08 | 0x04);                                                 /* RE | TE */
    if (e->ch == CH_8153B) wr1(e, USB_UPT_RXDMA_OWN, USBS, 0x01 | 0x02);
    clr2(e, PLA_MISC_1, PLA, 0x0008);
}

static void phy_autoneg(struct ure *e)
{
    phy_wr(e, OCP_BASE_MII + 4 * 2, 0x01e1 | 0x0400 | 0x0800);       /* ANAR: 10/100 half/full, pause */
    if (e->ch != CH_8152) phy_wr(e, OCP_BASE_MII + 9 * 2, 0x0300);   /* 1000T full/half */
    phy_wr(e, OCP_BASE_MII, 0x1000 | 0x0200);                        /* BMCR: autoneg enable, restart */
}

static int link_state(struct ure *e, uint32_t *mbps)
{
    uint16_t s = rd2(e, PLA_PHYSTATUS, PLA);
    if (e->ioerr) return -1;
    *mbps = (s & 0x0010) ? 1000 : (s & 0x0008) ? 100 : (s & 0x0004) ? 10 : 100;
    return (s & 0x0002) ? 1 : 0;
}

/* ---- receive / transmit ---------------------------------------------------------------------------------------------- */
static void rx_done(struct usb_pipe *p, int status, uint32_t len)
{
    struct ure *e = p->ctx;
    if (e->gone || !e->registered) return;
    uint32_t i = e->rx_next;
    e->rx_next = (i + 1) % NRX;
    uint8_t *buf = e->rx + (size_t)i * RXSZ;
    if (status == USB_OK && len <= RXSZ) {
        uint32_t pos = 0, flen;
        const uint8_t *f;
        int r;
        while ((r = ure_rx_next(buf, len, &pos, &f, &flen, &e->rx_drops)) == 1) netdev_rx(&e->nd, f, flen);
        if (r < 0) e->errors++;
    } else if (status != USB_OK) e->errors++;
    usb_submit(p, e->rx_phys + (paddr_t)i * RXSZ, RXSZ);
}

static void tx_done(struct usb_pipe *p, int status, uint32_t len)
{
    struct ure *e = p->ctx;
    (void)len;
    if (status != USB_OK) e->errors++;
    __atomic_fetch_sub(&e->tx_inflight, 1, __ATOMIC_SEQ_CST);
}

static int ure_xmit(struct ntos_netdev *nd, const void *frame, size_t len)
{
    struct ure *e = nd->priv;
    if (e->gone || len == 0 || len > NTOS_ETH_FRAME_MAX) { nd->tx_dropped++; return -NTOS_EAGAIN; }
    spin_lock(&e->txlock);
    if (__atomic_load_n(&e->tx_inflight, __ATOMIC_SEQ_CST) >= NTX) { spin_unlock(&e->txlock); nd->tx_dropped++; return -NTOS_EAGAIN; }
    uint32_t i = e->tx_next;
    e->tx_next = (i + 1) % NTX;
    uint32_t n = ure_tx_build(e->tx + (size_t)i * TXSZ, TXSZ, frame, (uint32_t)len, e->out->ep.maxpkt);
    if (!n) { spin_unlock(&e->txlock); nd->tx_dropped++; return -NTOS_EAGAIN; }
    __atomic_fetch_add(&e->tx_inflight, 1, __ATOMIC_SEQ_CST);
    int r = usb_submit(e->out, e->tx_phys + (paddr_t)i * TXSZ, n);
    if (r < 0) __atomic_fetch_sub(&e->tx_inflight, 1, __ATOMIC_SEQ_CST);
    spin_unlock(&e->txlock);
    if (r < 0) { nd->tx_dropped++; return -NTOS_EAGAIN; }
    nd->tx_packets++;
    return 0;
}
static const struct ntos_netdev_ops ure_ops = { ure_xmit, 0 };

/* link watcher: PLA_PHYSTATUS twice a second; ends when the device goes away */
static void ure_poll(void *arg)
{
    struct ure *e = arg;
    int last = -1;
    while (!e->gone) {
        for (int i = 0; i < 5 && !e->gone; i++) sleep_ms(100);
        if (e->gone) break;
        uint32_t mb;
        int l = link_state(e, &mb);
        if (l < 0) { e->ioerr = 0; continue; }
        if (l != last && e->registered) {
            last = l;
            netdev_link_changed(&e->nd, l != 0, mb);
            kprintf("NTOS: usb ure: %s link %s %u Mbit/s\n", e->nd.name, l ? "up" : "down", l ? mb : 0u);
        }
    }
    e->thread_done = 1;
    thread_exit();
}

/* ---- driver ---------------------------------------------------------------------------------------------------------- */
static int ure_match(uint16_t vid, uint16_t pid) { return ure_lookup(vid, pid) != 0; }

static int ure_probe(struct usb_dev *d, const struct usb_iface *ifc, void **priv)
{
    struct usb_ep ein, eout;
    if (ifc->cls != 0xff || usb_find_ep(ifc, 1, USB_EP_BULK, 0, &ein) || usb_find_ep(ifc, 0, USB_EP_BULK, 0, &eout)) return -1;
    struct ure *e = kzalloc(sizeof *e);
    if (!e) return -1;
    e->d = d;
    e->rx = dma_alloc((size_t)NRX * RXSZ, RXSZ, &e->rx_phys);                  /* aligned: a transfer never crosses a 64 KiB boundary */
    e->tx = dma_alloc((size_t)NTX * TXSZ, 4096, &e->tx_phys);
    e->in = usb_pipe_open(d, &ein, rx_done, e);
    e->out = usb_pipe_open(d, &eout, tx_done, e);
    if (!e->rx || !e->tx || !e->in || !e->out) {
        if (e->rx) dma_free(e->rx, (size_t)NRX * RXSZ);
        if (e->tx) dma_free(e->tx, (size_t)NTX * TXSZ);
        kfree(e);
        return -1;
    }
    *priv = e;
    return 0;
}

static void fail(struct ure *e, const char *why) { kprintf("NTOS: usb ure: %s: giving up on this device\n", why); e->gone = 1; }

static void ure_start(struct usb_dev *d, const struct usb_iface *ifc, void *priv)
{
    struct ure *e = priv;
    (void)ifc;
    kprintf("NTOS: usb ure: port=%u dev=%04x:%04x speed=%u: starting\n", d->port + 1, d->vid, d->pid, d->speed);
    e->ver = rd2(e, PLA_TCR1, PLA) & 0x7cf0;
    if (e->ioerr) { fail(e, "chip version unreadable"); return; }
    switch (e->ver) {
    case 0x4c00: case 0x4c10: e->ch = CH_8152; break;
    case 0x5c00: case 0x5c10: case 0x5c20: case 0x5c30: e->ch = CH_8153; break;
    case 0x6000: case 0x6010: e->ch = CH_8153B; break;
    default: kprintf("NTOS: usb ure: chip version %04x is not supported (RTL8152/8153/8153B only)\n", e->ver); e->gone = 1; return;
    }
    kprintf("NTOS: usb ure: chip RTL%s (version %04x)\n", e->ch == CH_8152 ? "8152" : e->ch == CH_8153 ? "8153" : "8153B", e->ver);
    step("chip init");
    if (e->ch == CH_8152) init_8152(e);
    else if ((e->ch == CH_8153 ? init_8153(e) : init_8153b(e)) < 0) { fail(e, "chip init timed out"); return; }
    if (e->ioerr) { fail(e, "control transfer failed during chip init"); return; }
    step("reading the MAC address");
    uint8_t m[8];
    ctl(e, 0, e->ver == 0x4c00 ? PLA_IDR : PLA_BACKUP, PLA, m, 8);
    int ok = 0;
    for (int i = 0; i < 6; i++) { e->nd.mac[i] = m[i]; if (m[i]) ok = 1; }
    if (!ok || (m[0] & 1) || e->ioerr) {
        e->ioerr = 0;
        step("no valid MAC address in the chip: using a random one");
        random_bytes(e->nd.mac, 6);
        e->nd.mac[0] = (uint8_t)((e->nd.mac[0] & 0xFE) | 0x02);
    }
    step("PHY autonegotiation");
    phy_autoneg(e);
    step("MAC and packet engine reset");
    if (nic_reset(e) < 0) { fail(e, "MAC reset"); return; }
    step("MAC address, receive thresholds, filter, enable");
    mac_up(e);
    if (e->ioerr) { fail(e, "control transfer failed during setup"); return; }
    e->nd.mtu = NTOS_ETH_MTU;
    e->nd.ops = &ure_ops;
    e->nd.priv = e;
    uint32_t mb = 100;
    int l = link_state(e, &mb);
    e->nd.link_up = l > 0;
    e->nd.speed_mbps = mb;
    e->registered = 1;
    if (netdev_register(&e->nd) < 0) { e->registered = 0; fail(e, "no free network device slot"); return; }
    for (uint32_t i = 0; i < NRX; i++) usb_submit(e->in, e->rx_phys + (paddr_t)i * RXSZ, RXSZ);
    e->thread_started = 1;
    thread_create("usb-ure", ure_poll, e);
    kprintf("NTOS: usb net ok port=%u dev=%04x:%04x %s mac=%02x:%02x:%02x:%02x:%02x:%02x link=%s\n", d->port + 1, d->vid, d->pid, e->nd.name,
            e->nd.mac[0], e->nd.mac[1], e->nd.mac[2], e->nd.mac[3], e->nd.mac[4], e->nd.mac[5], l > 0 ? "up" : "down");
}

static void ure_disconnect(struct usb_dev *d, void *priv)
{
    struct ure *e = priv;
    (void)d;
    e->gone = 1;
    if (e->in) e->in->done = 0;
    if (e->out) e->out->done = 0;
    if (e->registered) { e->registered = 0; netdev_unregister(&e->nd); }
    while (e->thread_started && !e->thread_done) sleep_ms(10);                 /* the link watcher leaves within 100 ms */
    if (e->rx) dma_free(e->rx, (size_t)NRX * RXSZ);
    if (e->tx) dma_free(e->tx, (size_t)NTX * TXSZ);
    kfree(e);
}

static const struct usb_driver ure_driver = {
    .name = "rtl815x", .match = USB_M_IDFUNC | USB_M_CLASS, .cls = 0xff, .id_match = ure_match,
    .probe = ure_probe, .start = ure_start, .disconnect = ure_disconnect,
};

void usb_ure_register(void) { usb_register(&ure_driver); }
