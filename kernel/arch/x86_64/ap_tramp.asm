; SPDX-License-Identifier: GPL-3.0-or-later
; Copyright (C) 2026 NTF307 and NTOS contributors
; AP startup trampoline: real mode -> protected -> long mode, then jumps to the
; kernel's ap_entry. Assembled flat for physical address TRAMP_BASE (nasm -DTRAMP_BASE=...)
; and copied there before the SIPI. The BSP fills struct ap_data at +0x800
; (cr3, stack, entry, arg) for each AP in turn.
%ifndef TRAMP_BASE
%define TRAMP_BASE 0x8000
%endif
AP_DATA equ TRAMP_BASE + 0x800

default abs
org TRAMP_BASE
bits 16
ap_start:
        cli
        cld
        xor ax, ax
        mov ds, ax
        lgdt [gdtr]
        mov eax, cr0
        or eax, 1
        mov cr0, eax
        jmp dword 0x08:pm32

bits 32
pm32:
        mov ax, 0x10
        mov ds, ax
        mov es, ax
        mov ss, ax
        mov fs, ax
        mov gs, ax
        mov eax, cr4
        or eax, 0x20                    ; PAE
        mov cr4, eax
        mov eax, [AP_DATA]              ; low 32 bits of the boot PML4
        mov cr3, eax
        mov ecx, 0xC0000080
        rdmsr
        or eax, 0x900                   ; LME | NXE
        wrmsr
        mov eax, cr0
        or eax, 0x80000001              ; PG | PE
        mov cr0, eax
        jmp 0x18:lm64

bits 64
lm64:
        mov ax, 0x10
        mov ds, ax
        mov es, ax
        mov ss, ax
        xor eax, eax
        mov fs, ax
        mov gs, ax
        mov rsp, [AP_DATA + 8]
        mov rdi, [AP_DATA + 24]
        mov rax, [AP_DATA + 16]
        xor ebp, ebp
        call rax
.h:     cli
        hlt
        jmp .h

align 16
gdt:    dq 0
        dq 0x00CF9A000000FFFF           ; 0x08 code32
        dq 0x00CF92000000FFFF           ; 0x10 data
        dq 0x00AF9A000000FFFF           ; 0x18 code64
gdt_end:
gdtr:   dw gdt_end - gdt - 1
        dd gdt
