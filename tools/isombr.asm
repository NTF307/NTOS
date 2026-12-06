; SPDX-License-Identifier: GPL-3.0-or-later
; Copyright (C) 2026 NTF307 and NTOS contributors
; MBR code of the hybrid NTOS ISO (tools/mkiso.py puts it into the ISO's system area, sector 0, together with a partition table
; whose active partition is the FAT12 NTOS image inside the ISO). Written to a USB stick or a disk (dd / Rufus DD mode) it boots on BIOS.
; It does what stage 1 does for a floppy: loads the volume's boot sector to 0000:7C00 (the BPB stage 2 reads), stage 2 (sectors 1..63)
; to 0000:8000, tells stage 2 where the partition starts (BPB hidden sectors, offset 0x1C) and jumps to it with DL = boot drive.
; Needs INT 13h extensions (every BIOS that boots from a USB stick or a hard disk has them). 440 bytes of code at most.
bits 16
org 0x7C00

start:
        cli
        xor ax, ax
        mov ds, ax
        mov es, ax
        mov ss, ax
        mov sp, 0x7C00
        sti
        cld
        mov si, 0x7C00                  ; move out of the way: the boot sector goes to 0x7C00
        mov di, 0x0600
        mov cx, 256
        rep movsw
        jmp 0x0000:go - 0x7C00 + 0x0600
go:
        mov [drive - 0x7C00 + 0x0600], dl
        mov si, 0x0600 + 446            ; the active partition
        mov cx, 4
.find:  cmp byte [si], 0x80
        je .found
        add si, 16
        loop .find
        mov si, msg_part - 0x7C00 + 0x0600
        jmp die
.found:
        mov eax, [si + 8]               ; partition start LBA
        mov [lba - 0x7C00 + 0x0600], eax
        mov bx, 0x7C00                  ; the volume's boot sector (BPB)
        mov cx, 1
        call read
        mov bx, 0x8000                  ; stage 2: sectors 1..63
        mov cx, 63
        inc dword [lba - 0x7C00 + 0x0600]
        call read
        mov eax, [lba - 0x7C00 + 0x0600]
        dec eax
        mov [0x7C1C], eax               ; hidden sectors: stage 2 adds them to every LBA it reads
        mov dl, [drive - 0x7C00 + 0x0600]
        jmp 0x0000:0x8000

; read: CX sectors from [lba] to 0000:BX
read:
        push dword 0
        push dword [lba - 0x7C00 + 0x0600]
        push word 0
        push bx
        push cx
        push word 0x0010
        mov si, sp
        mov dl, [drive - 0x7C00 + 0x0600]
        mov ah, 0x42
        int 0x13
        jc .err
        add sp, 16
        ret
.err:   mov si, msg_disk - 0x7C00 + 0x0600
die:
        lodsb
        test al, al
        jz .halt
        mov ah, 0x0E
        mov bx, 7
        int 0x10
        jmp die
.halt:  cli
        hlt
        jmp .halt

drive:  db 0
lba:    dd 0
msg_part: db "NTOS: no active partition", 0
msg_disk: db "NTOS: disk read error", 0

        times 440 - ($ - $$) db 0
