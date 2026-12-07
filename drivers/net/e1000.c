/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Intel e1000 (82540EM, QEMU's default NIC) and e1000e (82574L, QEMU `-device e1000e`): legacy
 * descriptors, one RX and one TX ring, interrupt-driven RX (MSI-X/MSI/INTx via irq_register).
 * Only the QEMU models have been exercised.
 *
 * Intel PCH parts (I217/I218/I219, ids in e1000_ids.h) share the register set but need their own bring-up: the
 * software-flag semaphore around PHY access, ULP exit, the SMBus/PCIe PHY mode switch (LANPHYPC toggle), and K1 off.
 * That path (pch_init) is gated on the device id, so the QEMU models run exactly the sequence they always did.
 * Every PCH step logs a line ("e1000: pch: ..."), so a boot log from a real machine shows where it stops.
 * Register sequences were written from Intel's public datasheets and the behaviour documented there; never run on silicon yet. */
#include <ntos/driver.h>
#include <ntos/netdev.h>
#include <string.h>
#include "e1000_ids.h"
#include "nic_guard.h"

#define R_CTRL   0x0000
#define R_STATUS 0x0008
#define R_EERD   0x0014
#define R_ICR    0x00C0
#define R_IMS    0x00D0
#define R_IMC    0x00D8
#define R_RCTL   0x0100
#define R_TCTL   0x0400
#define R_TIPG   0x0410
#define R_IVAR   0x00E4
#define R_RDBAL  0x2800
#define R_RDBAH  0x2804
#define R_RDLEN  0x2808
#define R_RDH    0x2810
#define R_RDT    0x2818
#define R_RXDCTL 0x2828
#define R_TDBAL  0x3800
#define R_TDBAH  0x3804
#define R_TDLEN  0x3808
#define R_TDH    0x3810
#define R_TDT    0x3818
#define R_TXDCTL 0x3828
#define R_MTA    0x5200
#define R_RAL0   0x5400
#define R_RAH0   0x5404
#define R_MDIC   0x0020
#define R_EECD   0x0010
#define R_CTRLEXT 0x0018
#define R_KMRN   0x0034              /* Kumeran control/status (PCH: K1 etc.) */
#define R_FEXTNVM3 0x003C
#define R_EXTCNF 0x0F00              /* extended configuration control: bit 5 = software flag (PHY/NVM semaphore) */
#define R_H2ME   0x5B50
#define R_FWSM   0x5B54
#define R_FEXTNVM11 0x5BBC
#define FEXTNVM11_DISABLE_MULR_FIX 0x00002000u
#define PCICFG_DESC_RING_STATUS 0xE4 /* PCI config: bit 8 = the MAC wants its descriptor rings flushed before it can be reset (I219 Tx hang) */
#define FLUSH_DESC_REQUIRED 0x100
#define TXD_CMD_IFCS 0x02000000u
#define RXDCTL_THRESH_UNIT_DESC 0x01000000u

#define CTRL_LANPHYPC_OVR (1u << 16)
#define CTRL_LANPHYPC_VAL (1u << 17)
#define CTRL_FRCSPD (1u << 11)
#define CEXT_LPCD  (1u << 14)        /* LAN PHY power-cycle done */
#define CEXT_SPDBYPS (1u << 15)
#define CEXT_FORCE_SMBUS (1u << 11)
#define EXTCNF_SWFLAG (1u << 5)
#define FWSM_ULP_DONE (1u << 10)
#define FWSM_FW_VALID (1u << 15)     /* manageability engine firmware is running */
#define H2ME_ULP  (1u << 11)
#define H2ME_ENFORCE (1u << 12)
#define EECD_AUTO_RD (1u << 9)
#define KMRN_K1_CONFIG 7

#define CTRL_ASDE (1u << 5)
#define CTRL_SLU  (1u << 6)
#define CTRL_RST  (1u << 26)
#define ST_LU     (1u << 1)
#define RCTL_EN   (1u << 1)
#define RCTL_BAM  (1u << 15)
#define RCTL_SECRC (1u << 26)
#define TCTL_EN   (1u << 1)
#define TCTL_PSP  (1u << 3)
#define IC_LSC    (1u << 2)
#define IC_RXDMT0 (1u << 4)
#define IC_RXO    (1u << 6)
#define IC_RXT0   (1u << 7)
#define IC_RXQ0   (1u << 20)         /* MSI-X causes (82574) */
#define IC_TXQ0   (1u << 22)
#define IC_OTHER  (1u << 24)

#define NRX 128
#define NTX 64
#define BUFSZ 2048

struct rxd { uint64_t addr; uint16_t len, csum; uint8_t status, errors; uint16_t special; };
struct txd { uint64_t addr; uint16_t len; uint8_t cso, cmd, status, css; uint16_t special; };

struct e1k {
    volatile uint8_t *mmio;
    struct ntos_pci_dev *pci;
    struct ntos_netdev dev;
    int e1000e;
    const struct e1k_pch_id *pch;                       /* non-NULL: Intel PCH integrated MAC (I217/I218/I219) */
    int phy_addr;                                       /* MDIC PHY address: 1 on the discrete parts, probed on the PCH */
    struct rxd *rx; uint8_t *rxbuf; paddr_t rx_phys, rxbuf_phys;
    struct txd *tx; uint8_t *txbuf; paddr_t tx_phys, txbuf_phys;
    uint32_t rx_next, tx_tail;
    ntos_spinlock tx_lock;
};

static inline uint32_t rd(struct e1k *e, uint32_t r) { return mmio_read32(e->mmio, r); }
static inline void wr(struct e1k *e, uint32_t r, uint32_t v) { mmio_write32(e->mmio, r, v); }

static int e1k_xmit(struct ntos_netdev *dev, const void *frame, size_t len)
{
    struct e1k *e = dev->priv;
    if (len < 14 || len > NTOS_ETH_FRAME_MAX) return -NTOS_EINVAL;
    spin_lock(&e->tx_lock);
    uint32_t i = e->tx_tail;
    volatile struct txd *d = &e->tx[i];
    if (!(d->status & 1)) { dev->tx_dropped++; spin_unlock(&e->tx_lock); return -NTOS_EAGAIN; }   /* hardware still owns it */
    memcpy(e->txbuf + (size_t)i * BUFSZ, frame, len);
    if (len < 60) { memset(e->txbuf + (size_t)i * BUFSZ + len, 0, 60 - len); len = 60; }
    d->addr = e->txbuf_phys + (uint64_t)i * BUFSZ;
    d->len = (uint16_t)len;
    d->cso = 0; d->css = 0; d->special = 0;
    d->status = 0;
    d->cmd = 0x01 | 0x02 | 0x08;                        /* EOP | IFCS | RS */
    e->tx_tail = (i + 1) % NTX;
    dev->tx_packets++;
    __asm__ volatile("mfence" ::: "memory");
    wr(e, R_TDT, e->tx_tail);
    spin_unlock(&e->tx_lock);
    return 0;
}

static void e1k_rx(struct e1k *e)
{
    for (;;) {
        volatile struct rxd *d = &e->rx[e->rx_next];
        if (!(d->status & 1)) break;                    /* DD */
        if ((d->status & 2) && !d->errors && d->len >= 14) netdev_rx(&e->dev, e->rxbuf + (size_t)e->rx_next * BUFSZ, d->len);
        else e->dev.rx_dropped++;
        d->status = 0;
        wr(e, R_RDT, e->rx_next);                       /* give the slot back */
        e->rx_next = (e->rx_next + 1) % NRX;
    }
}

static void e1k_irq(void *ctx)
{
    struct e1k *e = ctx;
    uint32_t icr = rd(e, R_ICR);                        /* read clears */
    if (icr & (IC_RXT0 | IC_RXDMT0 | IC_RXO | IC_RXQ0)) e1k_rx(e);
    if (icr & (IC_LSC | IC_OTHER)) netdev_link_changed(&e->dev, !!(rd(e, R_STATUS) & ST_LU), 1000);
}

static uint16_t eeprom_read(struct e1k *e, int word)
{
    wr(e, R_EERD, 1u | ((uint32_t)word << 8));
    for (int i = 0; i < 1000; i++) {
        uint32_t v = rd(e, R_EERD);
        if (v & (1u << 4)) return (uint16_t)(v >> 16);
        udelay(10);
    }
    return 0;
}

/* PHY register access through MDIC (PHY address e->phy_addr). Returns -1 on error/timeout. */
static int phy_rw(struct e1k *e, int reg, int write, uint16_t val)
{
    wr(e, R_MDIC, (write ? (1u << 26) : (2u << 26)) | ((uint32_t)e->phy_addr << 21) | ((uint32_t)reg << 16) | val);
    for (int i = 0; i < 1000; i++) {
        uint32_t v = rd(e, R_MDIC);
        if (v & (1u << 30)) return -1;
        if (v & (1u << 28)) return (int)(v & 0xFFFF);
        udelay(10);
    }
    return -1;
}

/* ---- Intel PCH (I217/I218/I219) bring-up. All steps log. ---- */
#define PL(...) kprintf("e1000: pch: " __VA_ARGS__)

static int swflag_get(struct e1k *e)                    /* the hardware/firmware semaphore around PHY and NVM access */
{
    for (int i = 0; i < 200 && (rd(e, R_EXTCNF) & EXTCNF_SWFLAG); i++) sleep_ms(1);
    if (rd(e, R_EXTCNF) & EXTCNF_SWFLAG) { PL("software flag stuck (firmware owns the PHY)\n"); return -1; }
    wr(e, R_EXTCNF, rd(e, R_EXTCNF) | EXTCNF_SWFLAG);
    for (int i = 0; i < 1000; i++) {
        if (rd(e, R_EXTCNF) & EXTCNF_SWFLAG) return 0;
        sleep_ms(1);
    }
    PL("software flag did not latch\n");
    return -1;
}
static void swflag_put(struct e1k *e) { wr(e, R_EXTCNF, rd(e, R_EXTCNF) & ~EXTCNF_SWFLAG); }

static int phy_id_ok(struct e1k *e)                     /* PHY ID registers 2/3: neither all-zero nor all-ones */
{
    int a = phy_rw(e, 2, 0, 0), b = phy_rw(e, 3, 0, 0);
    PL("phy addr %d id %04x:%04x\n", e->phy_addr, a < 0 ? 0xFFFF : a, b < 0 ? 0xFFFF : b);
    return a > 0 && a != 0xFFFF && b > 0 && b != 0xFFFF;
}

static int phy_find(struct e1k *e)
{
    for (int a = 1; a <= 2; a++) { e->phy_addr = a; if (phy_id_ok(e)) return 1; }
    e->phy_addr = 1;
    return 0;
}

static void lanphypc_toggle(struct e1k *e)             /* power-cycles the PHY; the SMBus-to-PCIe mode switch happens here */
{
    PL("LANPHYPC toggle (PHY power cycle)\n");
    wr(e, R_FEXTNVM3, (rd(e, R_FEXTNVM3) & ~0x0C000000u) | 0x08000000u);      /* PHY config counter: 50 ms */
    wr(e, R_CTRL, rd(e, R_CTRL) | CTRL_LANPHYPC_OVR);
    wr(e, R_CTRL, rd(e, R_CTRL) & ~CTRL_LANPHYPC_VAL);
    (void)rd(e, R_STATUS);
    sleep_ms(1);
    wr(e, R_CTRL, rd(e, R_CTRL) & ~CTRL_LANPHYPC_OVR);
    (void)rd(e, R_STATUS);
    int i = 0;
    for (; i < 20 && !(rd(e, R_CTRLEXT) & CEXT_LPCD); i++) sleep_ms(5);
    PL("LANPHYPC power-cycle done %s after %d ms\n", (rd(e, R_CTRLEXT) & CEXT_LPCD) ? "set" : "NOT set", i * 5);
    sleep_ms(30);
}

static void ulp_disable(struct e1k *e, int me)          /* leave the ultra-low-power state a previous OS or the firmware left the PHY in */
{
    if (me) {
        PL("ULP exit via the management engine\n");
        wr(e, R_H2ME, (rd(e, R_H2ME) & ~H2ME_ULP) | H2ME_ENFORCE);
        int i = 0;
        for (; i < 30 && (rd(e, R_FWSM) & FWSM_ULP_DONE); i++) sleep_ms(10);
        PL("ULP exit %s (%d ms)\n", (rd(e, R_FWSM) & FWSM_ULP_DONE) ? "timed out" : "done", i * 10);
        wr(e, R_H2ME, rd(e, R_H2ME) & ~H2ME_ENFORCE);
    } else {
        PL("no management engine: ULP exit by power-cycling the PHY, SMBus force cleared\n");
        lanphypc_toggle(e);
        wr(e, R_CTRLEXT, rd(e, R_CTRLEXT) & ~CEXT_FORCE_SMBUS);
    }
}

static void k1_off(struct e1k *e)                       /* K1 (the MAC-PHY link low-power state) makes gigabit links drop on several revisions: keep it off */
{
    wr(e, R_KMRN, ((uint32_t)KMRN_K1_CONFIG << 16) | 0x00200000u);             /* read request */
    udelay(2);
    uint32_t k1 = rd(e, R_KMRN) & 0xFFFF;
    wr(e, R_KMRN, ((uint32_t)KMRN_K1_CONFIG << 16) | (k1 & ~1u));
    udelay(2);
    uint32_t c = rd(e, R_CTRL), x = rd(e, R_CTRLEXT);                           /* briefly bypass the speed setting so the change takes */
    wr(e, R_CTRL, c | CTRL_FRCSPD);
    wr(e, R_CTRLEXT, x | CEXT_SPDBYPS);
    (void)rd(e, R_STATUS);
    udelay(20);
    wr(e, R_CTRL, c);
    wr(e, R_CTRLEXT, x);
    (void)rd(e, R_STATUS);
    udelay(20);
    PL("K1 config %04x -> %04x (disabled)\n", (unsigned)k1, (unsigned)(k1 & ~1u));
}

/* I219 (SPT and later) Tx hang workaround: if the MAC still has descriptor rings active from the firmware's / a previous driver's use and the PCI config
 * word 0xE4 asks for a flush, a reset hangs the transmitter. The cure is to give it our own ring, push one dummy descriptor through the Tx queue and, if the
 * request stays, cycle the Rx queue with fresh thresholds. Done before the reset; FEXTNVM11's MULR fix is switched off first (as the BSD drivers do). */
static void flush_desc_rings(struct e1k *e)
{
    wr(e, R_FEXTNVM11, rd(e, R_FEXTNVM11) | FEXTNVM11_DISABLE_MULR_FIX);
    uint32_t tdlen = rd(e, R_TDLEN), st = pci_read32(e->pci, PCICFG_DESC_RING_STATUS);
    if (!(st & FLUSH_DESC_REQUIRED) || !tdlen) return;
    PL("descriptor ring flush requested (cfg %08x, old tdlen %u): flushing Tx\n", (unsigned)st, (unsigned)tdlen);
    wr(e, R_TDBAL, (uint32_t)e->tx_phys); wr(e, R_TDBAH, (uint32_t)(e->tx_phys >> 32));          /* our own ring, not the old owner's memory */
    wr(e, R_TDLEN, NTX * sizeof(struct txd));
    wr(e, R_TDH, 0); wr(e, R_TDT, 0);
    wr(e, R_TXDCTL, 0x03010020u);
    wr(e, R_TCTL, rd(e, R_TCTL) | TCTL_EN);
    volatile struct txd *d = &e->tx[0];
    d->addr = e->tx_phys;                                  /* the ring itself serves as the dummy buffer */
    d->len = 512; d->cso = 0; d->cmd = (uint8_t)(TXD_CMD_IFCS >> 24); d->status = 0; d->css = 0; d->special = 0;
    __sync_synchronize();
    wr(e, R_TDT, 1);
    udelay(250);
    st = pci_read32(e->pci, PCICFG_DESC_RING_STATUS);
    if (st & FLUSH_DESC_REQUIRED) {
        PL("still requested (cfg %08x): flushing Rx\n", (unsigned)st);
        uint32_t rctl = rd(e, R_RCTL);
        wr(e, R_RCTL, rctl & ~RCTL_EN);
        (void)rd(e, R_STATUS);
        udelay(150);
        uint32_t x = rd(e, R_RXDCTL) & 0xFFFFC000u;
        wr(e, R_RXDCTL, x | 0x1F | (1u << 8) | RXDCTL_THRESH_UNIT_DESC);                         /* prefetch threshold 31, host threshold 1, units = descriptors */
        wr(e, R_RCTL, rctl | RCTL_EN);
        (void)rd(e, R_STATUS);
        udelay(150);
        wr(e, R_RCTL, rctl & ~RCTL_EN);
    }
    st = pci_read32(e->pci, PCICFG_DESC_RING_STATUS);
    PL("descriptor ring flush %s (cfg %08x)\n", (st & FLUSH_DESC_REQUIRED) ? "did not clear the request" : "done", (unsigned)st);
}

static int pch_init(struct e1k *e)
{
    static const char *const gen[] = { "", "LPT (I217/I218)", "SPT (I219)", "CNP+ (I219)" };
    int me = !!(rd(e, R_FWSM) & FWSM_FW_VALID);
    PL("%04x %s, %s, management engine %s, status %08x ctrl %08x ctrl_ext %08x\n", e->pch->device, e->pch->name, gen[e->pch->gen],
       me ? "running" : "absent", (unsigned)rd(e, R_STATUS), (unsigned)rd(e, R_CTRL), (unsigned)rd(e, R_CTRLEXT));
    e->phy_addr = 1;

    if (e->pch->gen >= E1K_GEN_SPT) flush_desc_rings(e);
    wr(e, R_IMC, 0xFFFFFFFFu);
    wr(e, R_RCTL, 0);
    wr(e, R_TCTL, rd(e, R_TCTL) | TCTL_PSP);
    (void)rd(e, R_STATUS);
    sleep_ms(10);
    PL("reset (software flag, CTRL.RST)\n");
    int have = swflag_get(e) == 0;
    wr(e, R_CTRL, rd(e, R_CTRL) | CTRL_RST);
    sleep_ms(20);
    if (have) swflag_put(e);
    int i = 0;
    for (; i < 100 && (rd(e, R_CTRL) & CTRL_RST); i++) sleep_ms(1);
    PL("reset %s (%d ms)\n", (rd(e, R_CTRL) & CTRL_RST) ? "did not complete" : "complete", i + 20);
    for (i = 0; i < 10 && !(rd(e, R_EECD) & EECD_AUTO_RD); i++) sleep_ms(1);
    PL("NVM auto-read %s\n", (rd(e, R_EECD) & EECD_AUTO_RD) ? "done" : "NOT done");
    wr(e, R_IMC, 0xFFFFFFFFu);
    (void)rd(e, R_ICR);

    if (!swflag_get(e)) {
        ulp_disable(e, me);
        int ok = phy_find(e);
        if (!ok && !me) {
            PL("PHY not reachable on PCIe: power-cycling it\n");
            lanphypc_toggle(e);
            ok = phy_find(e);
        }
        if (!ok) {
            PL("PHY not reachable on PCIe: forcing SMBus mode (no link until the firmware or ME hands the PHY over)\n");
            wr(e, R_CTRLEXT, rd(e, R_CTRLEXT) | CEXT_FORCE_SMBUS);
            sleep_ms(50);
            ok = phy_find(e);
        }
        PL("PHY %s at address %d\n", ok ? "found" : "NOT found", e->phy_addr);
        if (ok) k1_off(e);
        swflag_put(e);
    } else {
        PL("PHY setup skipped (no semaphore); continuing with the MAC only\n");
    }
    wr(e, R_CTRL, (rd(e, R_CTRL) | CTRL_SLU | CTRL_ASDE) & ~(1u << 31) & ~(1u << 3) & ~CTRL_LANPHYPC_OVR);
    PL("init done: status %08x ctrl %08x ctrl_ext %08x\n", (unsigned)rd(e, R_STATUS), (unsigned)rd(e, R_CTRL), (unsigned)rd(e, R_CTRLEXT));
    return 0;
}

static const struct ntos_netdev_ops ops = { e1k_xmit, 0 };

/* stop the device (no DMA into memory that is about to be freed) and give back everything the probe took */
static void e1k_release(struct e1k *e, int started)
{
    if (started && e->mmio) {
        wr(e, R_IMC, 0xFFFFFFFFu);
        wr(e, R_RCTL, 0); wr(e, R_TCTL, 0);
    }
    nic_dma_free(e->rx, NRX * sizeof(struct rxd));
    nic_dma_free(e->rxbuf, (size_t)NRX * BUFSZ);
    nic_dma_free(e->tx, NTX * sizeof(struct txd));
    nic_dma_free(e->txbuf, (size_t)NTX * BUFSZ);
    nic_unmap(e->mmio, e->pci->bar_size[0] ? e->pci->bar_size[0] : 0x20000);
    kfree(e);
}

static int e1k_probe(struct ntos_pci_dev *pd)
{
    int g = nic_guard(pd, 0, 0, 0x10000, "e1000");
    if (g) return g;
    struct e1k *e = kzalloc(sizeof *e);
    if (!e) return -NTOS_ENOMEM;
    e->pci = pd;
    e->pch = e1k_pch_lookup(pd->device);
    e->e1000e = pd->device == 0x10D3 || e->pch;
    e->phy_addr = 1;
    pci_enable_bus_master(pd);
    e->mmio = mmio_map(pd->bar[0], pd->bar_size[0] ? pd->bar_size[0] : 0x20000);
    if (!e->mmio) { kfree(e); return -NTOS_ENOMEM; }

    e->rx = dma_alloc(NRX * sizeof(struct rxd), 4096, &e->rx_phys);
    e->rxbuf = dma_alloc((size_t)NRX * BUFSZ, 4096, &e->rxbuf_phys);
    e->tx = dma_alloc(NTX * sizeof(struct txd), 4096, &e->tx_phys);
    e->txbuf = dma_alloc((size_t)NTX * BUFSZ, 4096, &e->txbuf_phys);
    if (!e->rx || !e->rxbuf || !e->tx || !e->txbuf) { e1k_release(e, 0); return -NTOS_ENOMEM; }

    if (e->pch) {
        pch_init(e);
    } else {
        wr(e, R_IMC, 0xFFFFFFFFu);
        wr(e, R_CTRL, rd(e, R_CTRL) | CTRL_RST);
        sleep_ms(10);
        wr(e, R_IMC, 0xFFFFFFFFu);
        (void)rd(e, R_ICR);
        wr(e, R_CTRL, (rd(e, R_CTRL) | CTRL_SLU | CTRL_ASDE) & ~(1u << 31) & ~(1u << 3));
    }
    /* Emulated copper PHYs (VMware's 82545EM) come out of reset with autonegotiation idle: link stays down until
     * BMCR is powered up and autoneg restarted. QEMU reports link up regardless. The LSC interrupt reports the result. */
    int bmcr = phy_rw(e, 0, 0, 0);
    if (bmcr >= 0) phy_rw(e, 0, 1, (uint16_t)((bmcr & ~(1 << 11)) | (1 << 12) | (1 << 9)));   /* ~PDOWN | ANENABLE | ANRESTART */

    uint32_t ral = rd(e, R_RAL0), rah = rd(e, R_RAH0);
    if (!ral && !(rah & 0xFFFF) && !e->pch) {           /* not preloaded: read the EEPROM (the PCH has none: its NVM is a flash behind the MAC) */
        uint16_t w0 = eeprom_read(e, 0), w1 = eeprom_read(e, 1), w2 = eeprom_read(e, 2);
        ral = w0 | ((uint32_t)w1 << 16); rah = w2;
    }
    e->dev.mac[0] = (uint8_t)ral; e->dev.mac[1] = (uint8_t)(ral >> 8); e->dev.mac[2] = (uint8_t)(ral >> 16);
    e->dev.mac[3] = (uint8_t)(ral >> 24); e->dev.mac[4] = (uint8_t)rah; e->dev.mac[5] = (uint8_t)(rah >> 8);
    if (e->pch) kprintf("e1000: pch: MAC %02x:%02x:%02x:%02x:%02x:%02x%s\n", e->dev.mac[0], e->dev.mac[1], e->dev.mac[2], e->dev.mac[3], e->dev.mac[4], e->dev.mac[5],
                        (ral | (rah & 0xFFFF)) ? "" : " (all zero: the NVM was not read, no usable address)");
    if (!e->pch) {                                      /* the PCH loads RAL0/RAH0 from its NVM and the firmware may lock them */
        wr(e, R_RAL0, ral);
        wr(e, R_RAH0, (rah & 0xFFFF) | (1u << 31));
    }
    for (int i = 0; i < 128; i++) wr(e, R_MTA + 4 * i, 0);

    for (int i = 0; i < NRX; i++) e->rx[i].addr = e->rxbuf_phys + (uint64_t)i * BUFSZ;
    for (int i = 0; i < NTX; i++) e->tx[i].status = 1;  /* DD: free */

    wr(e, R_RDBAL, (uint32_t)e->rx_phys); wr(e, R_RDBAH, (uint32_t)(e->rx_phys >> 32));
    wr(e, R_RDLEN, NRX * sizeof(struct rxd));
    wr(e, R_RDH, 0); wr(e, R_RDT, NRX - 1);
    wr(e, R_TDBAL, (uint32_t)e->tx_phys); wr(e, R_TDBAH, (uint32_t)(e->tx_phys >> 32));
    wr(e, R_TDLEN, NTX * sizeof(struct txd));
    wr(e, R_TDH, 0); wr(e, R_TDT, 0);
    if (e->e1000e) {
        wr(e, R_RXDCTL, 0x03010020u);                   /* queue enable | granularity | thresholds */
        wr(e, R_TXDCTL, 0x03010020u);
        if (!e->pch) wr(e, R_IVAR, 0x00080808u);        /* all causes on vector 0 (used when MSI-X is enabled; the PCH has MSI at most) */
    }
    wr(e, R_TIPG, e->pch ? 0x00602000u | E1K_IPGT_ICH : 0x0060200Au);
    wr(e, R_TCTL, TCTL_EN | TCTL_PSP | (0x10u << 4) | (0x40u << 12));
    wr(e, R_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);     /* 2048-byte buffers, broadcast + our unicast */

    e->dev.mtu = NTOS_ETH_MTU;
    e->dev.ops = &ops;
    e->dev.priv = e;
    e->dev.link_up = !!(rd(e, R_STATUS) & ST_LU);
    e->dev.speed_mbps = 1000;
    int r = irq_register(pd, e1k_irq, e);
    if (r) { kprintf("e1000: no interrupt (%d), driver disabled\n", r); e1k_release(e, 1); return r; }
    wr(e, R_IMS, IC_LSC | IC_RXDMT0 | IC_RXO | IC_RXT0 | (e->e1000e && !e->pch ? IC_RXQ0 | IC_OTHER : 0));
    pd->driver_data = e;
    r = netdev_register(&e->dev);
    if (r) { irq_unregister(pd); pd->driver_data = 0; e1k_release(e, 1); }
    return r;
}

static const struct ntos_pci_id e1k_ids[] = {
    { 0x8086, 0x100E, 0, 0, 0, 0 }, { 0x8086, 0x100F, 0, 0, 0, 0 }, { 0x8086, 0x10D3, 0, 0, 0, 0 },
#define X(id, g, n) { 0x8086, id, 0, 0, 0, 0 },
    E1K_PCH_IDS(X)
#undef X
    { 0, 0, 0, 0, 0, 0 },
};
static const struct ntos_driver e1k_driver = { "e1000", e1k_ids, e1k_probe, 0 };
NTOS_DRIVER(e1k_driver);
