/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* PCI class / vendor names and the device-list line format (see include/devnames.h). */
#include <string.h>
#include "include/devnames.h"

static const struct { uint16_t id; const char *name; } VENDORS[] = {
    { 0x8086, "Intel" }, { 0x1022, "AMD" }, { 0x1002, "AMD/ATI" }, { 0x10DE, "NVIDIA" }, { 0x10EC, "Realtek" },
    { 0x14E4, "Broadcom" }, { 0x168C, "Qualcomm Atheros" }, { 0x17CB, "Qualcomm" }, { 0x14C3, "MediaTek" },
    { 0x15AD, "VMware" }, { 0x1234, "QEMU" }, { 0x1AF4, "Virtio" }, { 0x1B36, "QEMU/Red Hat" }, { 0x80EE, "VirtualBox" },
    { 0x1414, "Microsoft" }, { 0x144D, "Samsung" }, { 0x15B7, "SanDisk/WD" }, { 0x2646, "Kingston" }, { 0x1987, "Phison" },
    { 0x1B4B, "Marvell" }, { 0x1B21, "ASMedia" }, { 0x1106, "VIA" }, { 0x104C, "Texas Instruments" }, { 0x1102, "Creative" },
    { 0x1274, "Ensoniq" }, { 0x126F, "Silicon Motion" }, { 0x1344, "Micron" }, { 0x1179, "Toshiba" }, { 0x1E0F, "Kioxia" },
    { 0x1C5C, "SK hynix" }, { 0x106B, "Apple" }, { 0x1013, "Cirrus Logic" }, { 0x102B, "Matrox" }, { 0x1D6A, "Aquantia" },
    { 0x15B3, "Mellanox" }, { 0x1912, "Renesas" }, { 0x1217, "O2 Micro" }, { 0x10B9, "ALi" }, { 0x1039, "SiS" },
    { 0x11AB, "Marvell" }, { 0x1180, "Ricoh" }, { 0x197B, "JMicron" }, { 0x1D0F, "Amazon" }, { 0x1AE0, "Google" },
};

static const struct { uint16_t id; const char *name; } USB_VENDORS[] = {
    { 0x046D, "Logitech" }, { 0x045E, "Microsoft" }, { 0x05AC, "Apple" }, { 0x0781, "SanDisk" }, { 0x0951, "Kingston" },
    { 0x090C, "Silicon Motion" }, { 0x13FE, "Phison" }, { 0x058F, "Alcor" }, { 0x0BDA, "Realtek" }, { 0x8087, "Intel" },
    { 0x8086, "Intel" }, { 0x1532, "Razer" }, { 0x1B1C, "Corsair" }, { 0x1038, "SteelSeries" }, { 0x04D9, "Holtek" },
    { 0x04F2, "Chicony" }, { 0x0627, "QEMU" }, { 0x0E0F, "VMware" }, { 0x04E8, "Samsung" }, { 0x054C, "Sony" },
    { 0x057E, "Nintendo" }, { 0x0A12, "CSR" }, { 0x0CF3, "Qualcomm Atheros" }, { 0x0B05, "ASUS" }, { 0x1D6B, "Linux" },
    { 0x2109, "VIA Labs" }, { 0x05E3, "Genesys Logic" }, { 0x0424, "Microchip" }, { 0x0BC2, "Seagate" },
    { 0x1058, "Western Digital" }, { 0x152D, "JMicron" }, { 0x174C, "ASMedia" }, { 0x0D8C, "C-Media" },
    { 0x046A, "Cherry" }, { 0x03F0, "HP" }, { 0x413C, "Dell" }, { 0x17EF, "Lenovo" }, { 0x04CA, "Lite-On" },
    { 0x0489, "Foxconn" }, { 0x13D3, "AzureWave" }, { 0x0E8D, "MediaTek" }, { 0x2357, "TP-Link" }, { 0x0B95, "ASIX" },
    { 0x1A86, "QinHeng" }, { 0x10C4, "Silicon Labs" }, { 0x0403, "FTDI" }, { 0x067B, "Prolific" }, { 0x2DC8, "8BitDo" },
    { 0x28DE, "Valve" }, { 0x0738, "Mad Catz" }, { 0x1050, "Yubico" }, { 0x0C45, "Microdia" }, { 0x1BCF, "Sunplus" },
};

const char *ntos_usb_vendor_name(uint16_t vendor)
{
    for (size_t i = 0; i < sizeof USB_VENDORS / sizeof USB_VENDORS[0]; i++) if (USB_VENDORS[i].id == vendor) return USB_VENDORS[i].name;
    return NULL;
}

const char *ntos_usb_class_name(uint8_t cls, uint8_t sub, uint8_t proto)
{
    switch (cls) {
    case 0x01: return "USB audio device";
    case 0x02: return "USB modem/network (CDC)";
    case 0x03: return proto == 1 ? "USB keyboard" : proto == 2 ? "USB mouse" : "USB input device";
    case 0x05: return "USB physical interface device";
    case 0x06: return "USB camera (still image)";
    case 0x07: return "USB printer";
    case 0x08: return "USB storage";
    case 0x09: return "USB hub";
    case 0x0A: return "USB CDC data";
    case 0x0B: return "USB smart card reader";
    case 0x0E: return "USB webcam";
    case 0x10: return "USB audio/video device";
    case 0xE0: return sub == 1 && proto == 1 ? "USB Bluetooth adapter" : "USB wireless controller";
    case 0xEF: return "USB composite device";
    case 0xFE: return "USB application-specific device";
    case 0xFF: return "USB vendor-specific device";
    default: return "USB device";
    }
}

const char *ntos_usb_speed_name(uint8_t speed)
{
    switch (speed) {
    case 1: return "full speed";
    case 2: return "low speed";
    case 3: return "high speed";
    case 0: return "";
    default: return "SuperSpeed";
    }
}

const char *ntos_pci_vendor_name(uint16_t vendor)
{
    for (size_t i = 0; i < sizeof VENDORS / sizeof VENDORS[0]; i++) if (VENDORS[i].id == vendor) return VENDORS[i].name;
    return NULL;
}

const char *ntos_pci_class_name(uint8_t c, uint8_t s, uint8_t p)
{
    switch (c) {
    case 0x01:
        switch (s) {
        case 0x00: return "SCSI controller";
        case 0x01: return "IDE controller";
        case 0x02: return "Floppy controller";
        case 0x04: return "RAID controller";
        case 0x05: return "ATA controller";
        case 0x06: return "SATA controller";
        case 0x07: return "SAS controller";
        case 0x08: return "NVMe controller";
        default: return "Storage controller";
        }
    case 0x02: return s == 0x00 ? "Ethernet controller" : s == 0x80 ? "Network controller (Wi-Fi?)" : "Network controller";
    case 0x03: return s == 0x00 ? "VGA graphics" : s == 0x02 ? "3D graphics" : "Display controller";
    case 0x04: return s == 0x03 ? "HD Audio" : s == 0x01 ? "Audio device" : s == 0x00 ? "Video device" : "Multimedia device";
    case 0x05: return "Memory controller";
    case 0x06:
        switch (s) {
        case 0x00: return "Host bridge";
        case 0x01: return "ISA bridge";
        case 0x04: return "PCI bridge";
        case 0x80: return "Bridge";
        default: return "Bridge";
        }
    case 0x07: return "Communication controller";
    case 0x08: return s == 0x05 ? "SD card reader" : "System device";
    case 0x09: return "Input controller";
    case 0x0C:
        if (s == 0x03) return p == 0x30 ? "USB 3 controller (xHCI)" : p == 0x20 ? "USB 2 controller (EHCI)" :
                              p == 0x10 ? "USB 1 controller (OHCI)" : p == 0x00 ? "USB 1 controller (UHCI)" :
                              p == 0x40 ? "USB4 controller" : "USB controller";
        if (s == 0x05) return "SMBus controller";
        if (s == 0x00) return "FireWire controller";
        if (s == 0x80) return "Serial bus controller";
        return "Serial bus controller";
    case 0x0D: return "Wireless controller";
    case 0x10: return "Encryption controller";
    case 0x11: return "Signal processing controller";
    case 0x12: return "Processing accelerator";
    case 0x13: return "Instrumentation";
    default: return "Device";
    }
}

int ntos_dev_group(const struct ntos_dev_info *d)
{
    if (d->kind == NTOS_DEV_DISK) return NTOS_DEVGRP_DISK;
    if (d->kind == NTOS_DEV_USB) return NTOS_DEVGRP_USBDEV;
    switch (d->class_code) {
    case 0x03: return NTOS_DEVGRP_DISPLAY;
    case 0x02: case 0x0D: return NTOS_DEVGRP_NETWORK;
    case 0x04: return NTOS_DEVGRP_SOUND;
    case 0x01: return NTOS_DEVGRP_STORAGE;
    case 0x0C: return d->subclass == 0x03 ? NTOS_DEVGRP_USB : NTOS_DEVGRP_OTHER;
    default: return NTOS_DEVGRP_OTHER;
    }
}

const char *ntos_dev_group_name(int g)
{
    static const char *const N[NTOS_DEVGRP_COUNT] = { "Display", "Network", "Sound", "Storage controllers", "USB controllers",
                                                      "USB devices", "Disks", "Other devices" };
    return g >= 0 && g < NTOS_DEVGRP_COUNT ? N[g] : "";
}

static void cat(char *o, size_t n, const char *s) { size_t l = strlen(o); while (*s && l + 1 < n) o[l++] = *s++; o[l] = 0; }
static void hex(char *o, size_t n, unsigned v, int digits)
{
    char b[9];
    for (int i = digits - 1; i >= 0; i--) { b[i] = "0123456789abcdef"[v & 15]; v >>= 4; }
    b[digits] = 0;
    cat(o, n, b);
}
static void size_text(char *o, size_t n, uint64_t bytes)
{
    static const char *const U[] = { " B", " KB", " MB", " GB", " TB" };
    int u = 0;
    uint64_t whole = bytes, tenth = 0;
    while (whole >= 1024 && u < 4) { tenth = (whole % 1024) * 10 / 1024; whole /= 1024; u++; }
    char b[24], *p = b + sizeof b;
    *--p = 0;
    if (u) { *--p = (char)('0' + tenth); *--p = '.'; }
    do { *--p = (char)('0' + whole % 10); whole /= 10; } while (whole);
    cat(o, n, p);
    cat(o, n, U[u]);
}

void ntos_dev_title(const struct ntos_dev_info *d, char *o, size_t n)
{
    if (!n) return;
    o[0] = 0;
    int usb = d->kind == NTOS_DEV_USB;
    const char *v = usb ? ntos_usb_vendor_name(d->vendor) : ntos_pci_vendor_name(d->vendor);
    if (v) { cat(o, n, v); cat(o, n, " "); }
    cat(o, n, usb ? ntos_usb_class_name(d->class_code, d->subclass, d->prog_if) : ntos_pci_class_name(d->class_code, d->subclass, d->prog_if));
}

void ntos_dev_line(const struct ntos_dev_info *d, char *o, size_t n)
{
    if (!n) return;
    o[0] = 0;
    if (d->kind == NTOS_DEV_DISK) {
        cat(o, n, d->name);
        cat(o, n, "  disk  ");
        size_text(o, n, d->size);
        if (d->flags & NTOS_DEVF_REMOVABLE) cat(o, n, "  removable");
        if (d->flags & NTOS_DEVF_RO) cat(o, n, "  read-only");
        return;
    }
    if (d->kind == NTOS_DEV_USB) {
        char t[64];
        cat(o, n, "usb port "); hex(o, n, d->bus, 2); cat(o, n, "  "); hex(o, n, d->vendor, 4); cat(o, n, ":"); hex(o, n, d->device, 4);
        cat(o, n, "  "); ntos_dev_title(d, t, sizeof t); cat(o, n, t);
        if (d->func) { cat(o, n, "  "); cat(o, n, ntos_usb_speed_name(d->func)); }
        cat(o, n, d->driver[0] ? "  [" : "  [no driver]");
        if (d->driver[0]) { cat(o, n, d->driver); cat(o, n, "]"); }
        return;
    }
    hex(o, n, d->bus, 2); cat(o, n, ":"); hex(o, n, d->slot, 2); cat(o, n, "."); hex(o, n, d->func, 1);
    cat(o, n, "  "); hex(o, n, d->vendor, 4); cat(o, n, ":"); hex(o, n, d->device, 4);
    cat(o, n, "  class "); hex(o, n, d->class_code, 2); cat(o, n, "."); hex(o, n, d->subclass, 2); cat(o, n, "."); hex(o, n, d->prog_if, 2);
    cat(o, n, "  ");
    const char *v = ntos_pci_vendor_name(d->vendor);
    if (v) { cat(o, n, v); cat(o, n, " "); }
    cat(o, n, ntos_pci_class_name(d->class_code, d->subclass, d->prog_if));
    cat(o, n, d->driver[0] ? "  [" : "  [no driver]");
    if (d->driver[0]) { cat(o, n, d->driver); cat(o, n, "]"); }
    if (d->flags & NTOS_DEVF_RAIDMODE) cat(o, n, "  RAID mode hides the disks: set SATA/NVMe mode to AHCI in the firmware setup");
}
