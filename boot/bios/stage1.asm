; SPDX-License-Identifier: GPL-3.0-or-later
; Copyright (C) 2026 NTF307 and NTOS contributors
; NTOS BIOS stage 1: 512-byte FAT12 boot sector.
; Loads sectors 1..63 (stage2) to 0000:8000 and jumps there with DL = boot drive.
;   - DL >= 0x80 and INT 13h extensions present: one AH=42h LBA read
;   - otherwise: CHS reads (geometry from AH=08h, falling back to the BPB), one
;     call per track so no read crosses a track end; 0x8000..0xFDFF never
;     crosses a 64 KiB DMA boundary.
; The live BPB at 0x7C00 is kept: SPT/heads are overwritten with the BIOS
; geometry so stage2 can reuse them for its own CHS reads.
bits 16
org 0x7C00

STAGE2_SEG_OFF equ 0x8000
STAGE2_SECTORS equ 63

        jmp short start
        nop
; ---- BPB (mkfloppy.py rewrites these bytes; keep identical) ----------------
        db 'NTOS    '          ; 03 OEM
        dw 512                 ; 0B bytes/sector
        db 1                   ; 0D sectors/cluster
        dw 64                  ; 0E reserved sectors
        db 2                   ; 10 FATs
        dw 224                 ; 11 root entries
        dw 2880                ; 13 total sectors
        db 0xF0                ; 15 media
        dw 9                   ; 16 sectors/FAT
bpb_spt: dw 18                 ; 18 sectors/track
bpb_heads: dw 2                ; 1A heads
        dd 0                   ; 1C hidden sectors
        dd 0                   ; 20 total sectors (32)
drive:  db 0                   ; 24 drive number (set at run time)
        db 0                   ; 25
        db 0x29                ; 26 ext boot signature
        dd 0x4E544F53          ; 27 volume id
        db 'NTOS       '       ; 2B label
        db 'FAT12   '          ; 36 fs type
; ---- code at 0x3E ------------------------------------------------------------
start:
        cli
        xor ax, ax
        mov ds, ax
        mov es, ax
        mov ss, ax
        mov sp, 0x7C00
        sti
        cld
        mov [drive], dl

        mov ah, 0x08                    ; get drive geometry
        int 0x13
        jc .geom_done
        mov al, cl
        and al, 0x3F                    ; sectors per track
        jz .geom_done
        xor ah, ah
        mov [bpb_spt], ax
        movzx ax, dh
        inc ax
        mov [bpb_heads], ax
.geom_done:
        xor ax, ax
        mov es, ax                      ; AH=08 trashes ES:DI
        mov dl, [drive]

        cmp dl, 0x80
        jb .chs
        mov ah, 0x41                    ; INT 13h extensions?
        mov bx, 0x55AA
        int 0x13
        jc .chs
        cmp bx, 0xAA55
        jne .chs
        test cl, 1
        jz .chs
        mov dl, [drive]
        push dword 0                    ; DAP: LBA high
        push dword 1                    ;      LBA low
        push word 0                     ;      segment
        push word STAGE2_SEG_OFF        ;      offset
        push word STAGE2_SECTORS        ;      count
        push word 0x0010                ;      size
        mov si, sp
        mov ah, 0x42
        int 0x13
        jc fail
        jmp go

.chs:
        mov bx, STAGE2_SEG_OFF
        mov di, 1                       ; current LBA
        mov bp, STAGE2_SECTORS          ; sectors left
.loop:
        mov ax, di
        xor dx, dx
        div word [bpb_spt]              ; ax = track number, dx = sector in track
        mov cl, dl
        inc cl                          ; CL = sector (1-based)
        mov si, [bpb_spt]
        sub si, dx                      ; sectors left in this track
        cmp si, bp
        jbe .n_ok
        mov si, bp
.n_ok:
        xor dx, dx
        div word [bpb_heads]            ; ax = cylinder, dx = head
        mov dh, dl
        mov ch, al
        shl ah, 6
        or cl, ah                       ; cylinder bits 8-9 into CL 6-7
        mov dl, [drive]
        mov ax, si
        mov ah, 0x02
        mov [cnt], si
        mov byte [tries], 3
.retry:
        push ax
        int 0x13
        jnc .ok
        xor ax, ax                      ; reset controller
        int 0x13
        pop ax
        dec byte [tries]
        jnz .retry
        jmp fail
.ok:
        pop ax
        mov si, [cnt]
        add di, si
        sub bp, si
        shl si, 9
        add bx, si
        jnz .loop_chk
.loop_chk:
        test bp, bp
        jnz .loop
go:
        mov dl, [drive]
        jmp 0x0000:STAGE2_SEG_OFF

fail:
        mov si, msg
.p:     lodsb
        test al, al
        jz .h
        mov ah, 0x0E
        mov bx, 7
        int 0x10
        jmp .p
.h:     cli
        hlt
        jmp .h

msg:    db 'NTOS: disk error', 0
cnt:    dw 0
tries:  db 0

        times 510-($-$$) db 0
        dw 0xAA55
