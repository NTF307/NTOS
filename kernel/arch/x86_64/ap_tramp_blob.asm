; SPDX-License-Identifier: GPL-3.0-or-later
; Copyright (C) 2026 NTF307 and NTOS contributors
bits 64
section .rodata
global ap_tramp_start
global ap_tramp_end
ap_tramp_start:
        incbin "ap_tramp.bin"
ap_tramp_end:
