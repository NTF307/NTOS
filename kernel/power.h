/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Power off / restart (SYS_POWER): FADT + \_S5 data from acpi.c, the sequences in power.c. */
#ifndef NTOS_KERNEL_POWER_H
#define NTOS_KERNEL_POWER_H

#include <ntos/types.h>

struct proc;

/* ACPI generic address (only what the power code needs) */
struct acpi_gas { uint8_t space, width; uint64_t addr; };          /* space: 0 memory, 1 I/O port, 2 PCI config */

struct acpi_fadt_info {
    int valid;
    uint32_t smi_cmd;
    uint8_t acpi_enable, acpi_disable;
    struct acpi_gas pm1a, pm1b;                                    /* PM1x_CNT: addr == 0 when absent */
    uint32_t flags;                                                /* FADT flags; bit 10: RESET_REG_SUP */
    struct acpi_gas reset; uint8_t reset_value;
    uint64_t dsdt;                                                 /* physical address, 0 = none */
};

const struct acpi_fadt_info *acpi_fadt(void);
const uint8_t *acpi_dsdt(size_t *len);                             /* whole table including its header; NULL if unusable */

/* Pure AML scan (hosted unit tests): finds `Name (_S5_, Package () { SLP_TYPa, SLP_TYPb, ... })`.
 * 0 and the two 3-bit values on success, -1 if there is no usable _S5 object. aml/len: the table body. */
int acpi_find_s5(const uint8_t *aml, size_t len, uint8_t *typa, uint8_t *typb);

int64_t power_syscall(struct proc *p, uint64_t action);           /* SYS_POWER */

#endif
