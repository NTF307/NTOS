/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS kernel: linked at -2 GiB, loaded at 1 MiB physical.
 * Three page-aligned segments so the kernel can enforce W^X:
 *   text (R X) | rodata (R, NX) | data+bss (RW, NX) */
ENTRY(kernel_entry)

KERNEL_VMA = 0xFFFFFFFF80000000;
KERNEL_LMA = 0x100000;

PHDRS
{
    text   PT_LOAD FLAGS(5);   /* R X */
    rodata PT_LOAD FLAGS(4);   /* R   */
    data   PT_LOAD FLAGS(6);   /* R W */
}

SECTIONS
{
    . = KERNEL_VMA;
    __kernel_start = .;

    __text_start = .;
    .text : AT(KERNEL_LMA) {
        *(.text.entry)
        *(.text .text.*)
    } :text
    . = ALIGN(4096);
    __text_end = .;

    __rodata_start = .;
    .rodata : {
        *(.rodata .rodata.*)
        . = ALIGN(8);
        __start_ntos_drivers = .;
        KEEP(*(.ntos_drivers))
        __stop_ntos_drivers = .;
    } :rodata
    . = ALIGN(4096);
    __rodata_end = .;

    __data_start = .;
    .data : {
        *(.data .data.*)
    } :data
    .bss : {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    } :data
    . = ALIGN(4096);
    __data_end = .;
    __kernel_end = .;

    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.llvm_addrsig) }
}
