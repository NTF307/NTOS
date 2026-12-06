; SPDX-License-Identifier: GPL-3.0-or-later
; Copyright (C) 2026 NTF307 and NTOS contributors
; NTOS BIOS stage 2 (real mode half). Loaded by stage1 at 0000:8000, DL = boot drive.
; Does: CPU check, A20, unreal mode, E820, FAT12 + INT 13h (CHS or EDD), load
; NTOS.SYS and RAMDISK.IMG to high memory, VBE LFB mode, then enters long mode
; and calls the C half (boot/bios/main.c, flat binary appended at C_BLOB).
;
; Low-memory map (all LOADER memory in the final map):
;   0x07C00  stage1 + live BPB        0x07E00  PARAMS (struct bios_params)
;   0x08000  this file                0x0B000  C blob (stage2c.bin, linked at 0xB000)
;   0x02000  FAT1 (9 sectors)         0x03400  root directory (14 sectors)
;   0x07000  real-mode stack top      0x10000  64 KiB bounce buffer (64K aligned)
;   0x24000  raw E820 (24 B each)     0x25000  VBE controller info (512 B)
;   0x25200  VBE mode info (256 B)    0x30000  bootinfo, 0x31000 memory map (C)
;   0x38000  temporary page tables    0x40000  final page tables (C, 32 pages)
;   0x60000  C bss                    0x80000  kernel entry stack top
; High memory: NTOS.SYS staged at 0x1000000, RAMDISK.IMG at 0x1200000.
bits 16
org 0x8000

BPB          equ 0x7C00
PARAMS       equ 0x7E00
P_DRIVE      equ 0
P_E820_ADDR  equ 4
P_E820_CNT   equ 8
P_VBE_OK     equ 12
P_MODEINFO   equ 16
P_PITCH      equ 20
P_KADDR      equ 24
P_KSIZE      equ 28
P_RADDR      equ 32
P_RSIZE      equ 36
P_CADDR      equ 40
P_CSIZE      equ 44

FAT_BUF      equ 0x2000
ROOT_BUF     equ 0x3400
BOUNCE_SEG   equ 0x1000
E820_SEG     equ 0x2400
E820_ADDR    equ 0x24000
VBEC_SEG     equ 0x2500
VBEM_SEG     equ 0x2520
VBEM_ADDR    equ 0x25200
EDID_SEG     equ 0x2540                  ; 0x25400: EDID block (128 B)
KERNEL_STAGE equ 0x1000000
RAMDISK_STAGE equ 0x1200000
CMDLINE_STAGE equ 0x1400000
MAX_CMDLINE  equ 1024
MAX_FILE     equ 0x200000
TMP_PT       equ 0x38000
C_BLOB       equ 0xB000

stage2_entry:
        cli
        xor ax, ax
        mov ds, ax
        mov es, ax
        mov ss, ax
        mov sp, 0x7000
        cld
        sti
        mov [boot_drive], dl

        ; clear PARAMS
        mov di, PARAMS
        mov cx, 24
        rep stosw
        movzx ax, byte [boot_drive]
        mov [PARAMS + P_DRIVE], ax

        mov si, msg_banner
        call puts

        call check_cpu
        call enable_a20

        ; INT 13h extensions only for hard-disk style drives
        cmp byte [boot_drive], 0x80
        jb .no_edd
        mov ah, 0x41
        mov bx, 0x55AA
        mov dl, [boot_drive]
        int 0x13
        jc .no_edd
        cmp bx, 0xAA55
        jne .no_edd
        test cl, 1
        jz .no_edd
        mov byte [use_edd], 1
.no_edd:
        xor ax, ax
        mov es, ax

        call get_e820
        call fat_init

        ; ---- load NTOS.SYS ----
        mov si, name_kernel
        call find_file
        jc .nokernel
        cmp edx, MAX_FILE
        ja .toobig
        mov [PARAMS + P_KSIZE], edx
        mov dword [PARAMS + P_KADDR], KERNEL_STAGE
        mov edi, KERNEL_STAGE
        call load_file
        ; ---- load RAMDISK.IMG (optional) ----
        xor ax, ax
        mov es, ax
        mov si, name_ramdisk
        call find_file
        jc .noramdisk
        cmp edx, MAX_FILE
        ja .toobig
        mov [PARAMS + P_RSIZE], edx
        mov dword [PARAMS + P_RADDR], RAMDISK_STAGE
        mov edi, RAMDISK_STAGE
        call load_file
.noramdisk:
        ; ---- CMDLINE.TXT (optional, <= 1 KiB) ----
        xor ax, ax
        mov es, ax
        mov si, name_cmdline
        call find_file
        jc .nocmdline
        cmp edx, MAX_CMDLINE
        ja .nocmdline
        mov [PARAMS + P_CSIZE], edx
        mov dword [PARAMS + P_CADDR], CMDLINE_STAGE
        mov edi, CMDLINE_STAGE
        call load_file
.nocmdline:
        call vbe_setup
        jmp go_long

.nokernel:
        mov si, msg_nokernel
        jmp die16
.toobig:
        mov si, msg_toobig
        jmp die16

; --------------------------------------------------------------------------
die16:  call puts
.h:     cli
        hlt
        jmp .h

puts:                                   ; DS:SI -> NUL string (BIOS teletype)
        pusha
.l:     lodsb
        test al, al
        jz .d
        mov ah, 0x0E
        mov bx, 7
        int 0x10
        jmp .l
.d:     popa
        ret

; --------------------------------------------------------------------------
check_cpu:
        pushfd                          ; CPUID available? (EFLAGS.ID toggles)
        pop eax
        mov ecx, eax
        xor eax, 0x200000
        push eax
        popfd
        pushfd
        pop eax
        push ecx
        popfd
        xor eax, ecx
        jz .bad
        mov eax, 0x80000000
        cpuid
        cmp eax, 0x80000001
        jb .bad
        mov eax, 0x80000001
        cpuid
        test edx, 1 << 29               ; long mode
        jz .bad
        ret
.bad:   mov si, msg_no64
        jmp die16

; --------------------------------------------------------------------------
; A20: BIOS, then fast gate (port 92h), then keyboard controller
enable_a20:
        call a20_on
        jnz .ok
        mov ax, 0x2401
        int 0x15
        call a20_on
        jnz .ok
        in al, 0x92
        test al, 2
        jnz .kbc
        or al, 2
        and al, 0xFE
        out 0x92, al
        mov cx, 0x4000
.w:     call a20_on
        jnz .ok
        loop .w
.kbc:   call kbc_wait
        mov al, 0xD1
        out 0x64, al
        call kbc_wait
        mov al, 0xDF
        out 0x60, al
        call kbc_wait
        mov cx, 0xFFFF
.w2:    call a20_on
        jnz .ok
        loop .w2
        mov si, msg_a20
        jmp die16
.ok:    ret

kbc_wait:
        in al, 0x64
        test al, 2
        jnz kbc_wait
        ret

a20_on:                                 ; ZF clear = A20 enabled
        push ds
        push es
        push si
        push di
        xor ax, ax
        mov ds, ax
        dec ax
        mov es, ax
        mov si, 0x0500
        mov di, 0x0510
        mov al, [ds:si]
        mov ah, [es:di]
        push ax
        mov byte [ds:si], 0x00
        mov byte [es:di], 0xFF
        cmp byte [ds:si], 0xFF          ; equal -> memory wrapped -> A20 off
        pop ax
        mov [ds:si], al
        mov [es:di], ah
        pop di
        pop si
        pop es
        pop ds
        ret

; --------------------------------------------------------------------------
; Unreal mode: FS/GS get 4 GiB limits and keep them in real mode.
enter_unreal:
        pushf
        cli
        push eax
        push bx
        lgdt [gdtr]
        mov eax, cr0
        or al, 1
        mov cr0, eax
        jmp short $ + 2
        mov bx, 0x10
        mov fs, bx
        mov gs, bx
        and al, 0xFE
        mov cr0, eax
        jmp short $ + 2
        pop bx
        pop eax
        popf
        ret

; --------------------------------------------------------------------------
get_e820:
        push es
        mov ax, E820_SEG
        mov es, ax
        xor di, di
        xor ebx, ebx
        xor bp, bp
.next:
        mov dword [es:di + 20], 1
        mov eax, 0xE820
        mov edx, 0x534D4150
        mov ecx, 24
        int 0x15
        jc .end
        cmp eax, 0x534D4150
        jne .end
        jcxz .skip
        cmp cl, 20
        jb .skip
        test dword [es:di + 20], 1      ; ACPI 3.0 "ignore" bit
        jz .skip
        mov eax, [es:di + 8]
        or eax, [es:di + 12]
        jz .skip                        ; zero length
        inc bp
        add di, 24
        cmp bp, 128
        jae .end
.skip:  test ebx, ebx
        jnz .next
.end:
        pop es
        test bp, bp
        jz .fail
        mov [PARAMS + P_E820_CNT], bp
        mov dword [PARAMS + P_E820_ADDR], E820_ADDR
        ret
.fail:  mov si, msg_e820
        jmp die16

; --------------------------------------------------------------------------
; read_sectors: EAX = LBA, CX = count, ES:BX = destination (must not cross 64 KiB)
read_sectors:
        pusha
        add eax, [BPB + 0x1C]           ; the volume's first sector: BPB hidden sectors (0 on a floppy or a superfloppy; set by the hybrid ISO's MBR)
        mov [rs_lba], eax
        mov [rs_cnt], cx
        mov byte [tries], 3
.next:
        cmp word [rs_cnt], 0
        je .done
        cmp byte [use_edd], 0
        je .chs
        mov ax, [rs_cnt]
        cmp ax, 64
        jbe .e1
        mov ax, 64
.e1:    mov [rs_n], ax
        mov [dap_cnt], ax
        mov [dap_off], bx
        mov [dap_seg], es
        mov eax, [rs_lba]
        mov [dap_lba], eax
        mov si, dap
        mov dl, [boot_drive]
        mov ah, 0x42
        int 0x13
        jnc .adv
        jmp .err
.chs:
        mov eax, [rs_lba]
        xor edx, edx
        movzx ecx, word [BPB + 0x18]    ; sectors per track (BIOS geometry from stage1)
        div ecx                         ; eax = track, edx = sector index
        mov si, cx
        sub si, dx
        mov di, [rs_cnt]
        cmp di, si
        jbe .c1
        mov di, si
.c1:    mov [rs_n], di
        inc dx
        mov [rs_sec], dl
        xor edx, edx
        movzx ecx, word [BPB + 0x1A]    ; heads
        div ecx                         ; eax = cylinder, edx = head
        mov dh, dl
        mov ch, al
        mov cl, [rs_sec]
        shl ah, 6
        or cl, ah
        mov dl, [boot_drive]
        mov al, [rs_n]
        mov ah, 0x02
        int 0x13
        jnc .adv
.err:
        xor ax, ax                      ; reset, retry the same chunk
        mov dl, [boot_drive]
        int 0x13
        dec byte [tries]
        jnz .next
        mov si, msg_disk
        jmp die16
.adv:
        mov byte [tries], 3
        movzx eax, word [rs_n]
        add [rs_lba], eax
        sub [rs_cnt], ax
        shl ax, 9
        add bx, ax
        jmp .next
.done:
        popa
        ret

; --------------------------------------------------------------------------
fat_init:
        xor ax, ax
        mov es, ax
        movzx eax, word [BPB + 0x0E]            ; reserved sectors
        mov cx, [BPB + 0x16]                    ; sectors per FAT
        mov bx, FAT_BUF
        call read_sectors
        movzx eax, word [BPB + 0x0E]
        movzx ecx, word [BPB + 0x16]
        movzx edx, byte [BPB + 0x10]
        imul ecx, edx
        add eax, ecx                            ; root dir LBA
        movzx ecx, word [BPB + 0x11]
        add ecx, 15
        shr ecx, 4                              ; root dir sectors (32-byte entries)
        mov [root_secs], cx
        push eax
        mov bx, ROOT_BUF
        call read_sectors
        pop eax
        movzx ecx, word [root_secs]
        add eax, ecx
        mov [data_lba], eax
        ; run cap in clusters: 64 / sectors-per-cluster
        movzx cx, byte [BPB + 0x0D]
        mov ax, 64
        xor dx, dx
        div cx
        mov [run_cap], ax
        ret

; SI -> 11-char name. Returns CF=0, AX = first cluster, EDX = size; CF=1 if absent.
find_file:
        xor ax, ax
        mov es, ax
        mov bx, ROOT_BUF
        mov cx, [BPB + 0x11]
.l:     cmp byte [bx], 0
        je .nf
        cmp byte [bx], 0xE5
        je .skip
        test byte [bx + 11], 0x18               ; volume label / directory
        jnz .skip
        push si
        push cx
        mov di, bx
        mov cx, 11
        repe cmpsb
        pop cx
        pop si
        je .found
.skip:  add bx, 32
        loop .l
.nf:    stc
        ret
.found: mov ax, [bx + 26]
        mov edx, [bx + 28]
        clc
        ret

fat_next:                                       ; AX = cluster -> AX = next entry
        push bx
        mov bx, ax
        shr bx, 1
        add bx, ax
        mov bx, [bx + FAT_BUF]
        test al, 1
        jz .even
        shr bx, 4
        jmp .d
.even:  and bx, 0x0FFF
.d:     mov ax, bx
        pop bx
        ret

; AX = first cluster, EDX = size, EDI = destination (physical). Follows the cluster
; chain in runs of consecutive clusters, one bounce-buffer read + copy per run.
load_file:
        mov [cur_dst], edi
        test edx, edx
        jz .ret
.run:
        mov [run_first], ax
        mov [run_last], ax
        mov word [run_len], 1
.ext:
        mov ax, [run_last]
        call fat_next
        mov [next_c], ax
        cmp ax, 2
        jb .flush
        cmp ax, 0xFF8
        jae .flush
        mov bx, [run_last]
        inc bx
        cmp ax, bx
        jne .flush
        mov bx, [run_len]
        cmp bx, [run_cap]
        jae .flush
        inc word [run_len]
        mov [run_last], ax
        jmp .ext
.flush:
        movzx eax, word [run_first]
        sub eax, 2
        movzx ecx, byte [BPB + 0x0D]
        imul eax, ecx
        add eax, [data_lba]
        movzx ecx, word [run_len]
        movzx edx, byte [BPB + 0x0D]
        imul ecx, edx                           ; sectors in run
        mov [run_secs], cx
        mov bx, BOUNCE_SEG
        mov es, bx
        xor bx, bx
        call read_sectors
        xor ax, ax
        mov es, ax
        call copy_up
        mov ax, [next_c]
        cmp ax, 2
        jb .ret
        cmp ax, 0xFF8
        jb .run
.ret:   ret

copy_up:                                        ; bounce buffer -> [cur_dst], run_secs sectors
        call enter_unreal
        push ds
        mov ax, BOUNCE_SEG
        mov ds, ax
        xor esi, esi
        mov edi, [cs:cur_dst]
        movzx ecx, word [cs:run_secs]
        shl ecx, 7                              ; dwords
.c:     lodsd
        mov [fs:edi], eax
        add edi, 4
        dec ecx
        jnz .c
        pop ds
        mov [cur_dst], edi
        ret

; --------------------------------------------------------------------------
; VBE mode choice. Target (exact match wins): res=WxH from CMDLINE.TXT, else the monitor's preferred
; mode from EDID (VBE/DDC 4F15h). Otherwise the largest mode within a limit: res=, or the EDID mode capped at
; 1920x1200 (software compositing), or 1024x768 with no EDID; the monitor's aspect ratio first, then the largest.
; 32 bpp beats 24 bpp. Direct colour + LFB only.
vbe_setup:
        mov dword [best_score], 0xFFFFFFFF
        mov dword [want_w], 0                   ; want_w, want_h (words): the monitor's / res= size, for the aspect
        mov dword [ex_w], 0                     ; ex_w, ex_h: the exact mode to take if offered
        mov word [lim_w], 1024
        mov word [lim_h], 768
        call parse_res
        cmp word [want_w], 0
        jne .haveres
        call read_edid
        cmp word [want_w], 0
        je .limits_done
        mov ax, [want_w]                        ; EDID: limit = min(native, 1920x1200); exact only within it
        mov bx, [want_h]
        mov [ex_w], ax
        mov [ex_h], bx
        cmp ax, 1920
        jbe .lw
        mov ax, 1920
        mov word [ex_w], 0
.lw:    mov [lim_w], ax
        cmp bx, 1200
        jbe .lh
        mov bx, 1200
        mov word [ex_w], 0
.lh:    mov [lim_h], bx
        jmp .limits_done
.haveres:
        mov ax, [want_w]
        mov [lim_w], ax
        mov [ex_w], ax
        mov ax, [want_h]
        mov [lim_h], ax
        mov [ex_h], ax
.limits_done:
        mov ax, VBEC_SEG
        mov es, ax
        xor di, di
        mov dword [es:0], 0x32454256            ; 'VBE2'
        mov ax, 0x4F00
        int 0x10
        cmp ax, 0x004F
        jne .none
        cmp dword [es:0], 0x41534556            ; 'VESA'
        jne .none
        cmp word [es:4], 0x0200
        jb .none
        mov si, [es:14]
        mov ax, [es:16]
        mov gs, ax
.scan:
        mov cx, [gs:si]
        add si, 2
        cmp cx, 0xFFFF
        je .scanned
        mov [cur_mode], cx
        mov ax, VBEM_SEG
        mov es, ax
        xor di, di
        mov ax, 0x4F01
        int 0x10
        cmp ax, 0x004F
        jne .scan
        mov ax, [es:0]
        and ax, 0x0091                          ; supported, graphics, LFB
        cmp ax, 0x0091
        jne .scan
        cmp byte [es:27], 6                     ; direct colour
        jne .scan
        xor ebx, ebx                            ; ebx = 1 if 24 bpp
        cmp byte [es:25], 32
        je .bppok
        cmp byte [es:25], 24
        jne .scan
        inc ebx
.bppok: mov ax, [es:18]                         ; width
        mov dx, [es:20]                         ; height
        cmp ax, [ex_w]
        jne .notexact
        cmp dx, [ex_h]
        jne .notexact
        mov eax, ebx                            ; exact: score 0 / 1
        jmp .rk
.notexact:
        cmp ax, 640
        jb .scan
        cmp ax, [lim_w]
        ja .scan
        cmp dx, [lim_h]
        ja .scan
        movzx eax, ax
        movzx edx, dx
        push eax
        push edx
        imul eax, edx                           ; area
        neg eax
        add eax, 0x10000000
        shl eax, 1
        add eax, ebx                            ; (2^28 - area) * 2 + bpp24
        mov ebp, eax
        pop edx                                 ; h
        pop eax                                 ; w
        cmp word [want_w], 0
        je .aspok
        movzx ecx, word [want_h]
        imul eax, ecx                           ; w * want_h
        movzx ecx, word [want_w]
        imul edx, ecx                           ; h * want_w
        cmp eax, edx
        je .aspok
        add ebp, 0x40000000                     ; other aspect ratio than the monitor: only if nothing matches
.aspok: mov eax, ebp
.rk:    cmp eax, [best_score]
        jae .scan
        mov [best_score], eax
        mov ax, [cur_mode]
        mov [best_mode], ax
        jmp .scan
.scanned:
        cmp dword [best_score], 0xFFFFFFFF
        je .none
        mov ax, VBEM_SEG
        mov es, ax
        xor di, di
        mov cx, [best_mode]
        mov ax, 0x4F01
        int 0x10
        cmp ax, 0x004F
        jne .none
        mov bx, [best_mode]
        or bx, 0x4000                           ; linear framebuffer
        mov ax, 0x4F02
        int 0x10
        cmp ax, 0x004F
        jne .none
        mov dword [PARAMS + P_VBE_OK], 1
        mov dword [PARAMS + P_MODEINFO], VBEM_ADDR
        mov ax, 0x4F06                          ; get logical scan line length
        mov bl, 1
        int 0x10
        cmp ax, 0x004F
        jne .out
        movzx ebx, bx
        mov [PARAMS + P_PITCH], ebx
.out:   xor ax, ax
        mov es, ax
        ret
.none:  xor ax, ax
        mov es, ax
        mov dword [PARAMS + P_VBE_OK], 0
        ret

; --------------------------------------------------------------------------
; res=WxH anywhere in CMDLINE.TXT (at the start or after a space) -> want_w/want_h. Reads it through FS (unreal).
parse_res:
        mov ecx, [PARAMS + P_CSIZE]
        cmp dword [PARAMS + P_CADDR], 0
        je .done
        mov esi, CMDLINE_STAGE
        lea edi, [esi + ecx]                    ; end
.find:  lea eax, [esi + 4]
        cmp eax, edi
        ja .done
        cmp dword [fs:esi], 0x3D736572          ; "res="
        jne .next
        cmp esi, CMDLINE_STAGE
        je .hit
        cmp byte [fs:esi - 1], ' '
        je .hit
.next:  inc esi
        jmp .find
.hit:   add esi, 4
        call .num
        jc .done
        mov bx, ax
        cmp esi, edi
        jae .done
        mov al, [fs:esi]
        or al, 0x20
        cmp al, 'x'
        jne .done
        inc esi
        call .num
        jc .done
        cmp bx, 320                             ; sane: 320x200 .. 8192x8192
        jb .done
        cmp ax, 200
        jb .done
        mov [want_w], bx
        mov [want_h], ax
.done:  ret
.num:   xor eax, eax                            ; decimal at fs:esi -> ax, CF if none or > 8192
        xor edx, edx
.d:     cmp esi, edi
        jae .de
        movzx edx, byte [fs:esi]
        sub dl, '0'
        cmp dl, 9
        ja .de
        imul eax, 10
        add eax, edx
        cmp eax, 8192
        ja .bad
        inc esi
        jmp .d
.de:    test eax, eax
        jz .bad
        clc
        ret
.bad:   stc
        ret

; --------------------------------------------------------------------------
; EDID block 0 via VBE/DDC (4F15h) -> want_w/want_h from the first detailed timing (the preferred mode).
read_edid:
        mov ax, 0x4F15                          ; capabilities first: some BIOSes lack DDC
        xor bx, bx
        xor cx, cx
        xor di, di
        push es
        mov dx, EDID_SEG
        mov es, dx
        int 0x10
        cmp ax, 0x004F
        jne .out
        mov ax, 0x4F15
        mov bl, 1                               ; read EDID
        xor cx, cx
        xor dx, dx
        xor di, di
        int 0x10
        cmp ax, 0x004F
        jne .out
        cmp dword [es:0], 0xFFFFFF00            ; header 00 FF FF FF FF FF FF 00
        jne .out
        cmp dword [es:4], 0x00FFFFFF
        jne .out
        cmp word [es:54], 0                     ; pixel clock 0: not a timing descriptor
        je .out
        movzx ax, byte [es:58]
        and al, 0xF0
        shl ax, 4
        mov al, [es:56]                         ; width = byte 56 | (byte 58 & 0xF0) << 4
        movzx dx, byte [es:61]
        and dl, 0xF0
        shl dx, 4
        mov dl, [es:59]                         ; height = byte 59 | (byte 61 & 0xF0) << 4
        cmp ax, 640
        jb .out
        cmp dx, 400
        jb .out
        mov [want_w], ax
        mov [want_h], dx
.out:   pop es
        ret

; --------------------------------------------------------------------------
; Enter long mode with a temporary identity map of 4 GiB (2 MiB pages) and call C.
go_long:
        xor ax, ax
        mov ds, ax
        mov es, ax
        call enter_unreal
        cli
        mov edi, TMP_PT                         ; 6 zeroed pages
        mov ecx, 6 * 1024
        xor eax, eax
.z:     mov [fs:edi], eax
        add edi, 4
        dec ecx
        jnz .z
        mov edi, TMP_PT
        mov dword [fs:edi], (TMP_PT + 0x1000) | 3
        mov ecx, 4
        xor ebx, ebx
.pdpt:  mov eax, ebx
        shl eax, 12
        add eax, TMP_PT + 0x2000
        or eax, 3
        mov [fs:TMP_PT + 0x1000 + ebx * 8], eax
        inc ebx
        loop .pdpt
        xor ebx, ebx                            ; 2048 entries
.pd:    mov eax, ebx
        shl eax, 21                             ; low 32 bits of 2 MiB * n (4 GiB: high part below)
        or eax, 0x83
        mov [fs:TMP_PT + 0x2000 + ebx * 8], eax
        mov eax, ebx
        shr eax, 11                             ; always 0 for n < 2048 (kept for clarity)
        mov [fs:TMP_PT + 0x2000 + ebx * 8 + 4], eax
        inc ebx
        cmp ebx, 2048
        jb .pd

        lgdt [gdtr]
        mov eax, cr0
        or al, 1
        mov cr0, eax
        jmp dword 0x18:pm32

bits 32
pm32:
        mov ax, 0x10
        mov ds, ax
        mov es, ax
        mov fs, ax
        mov gs, ax
        mov ss, ax
        mov esp, 0x7000
        mov eax, cr4
        or eax, 0x20                            ; PAE
        mov cr4, eax
        mov eax, TMP_PT
        mov cr3, eax
        mov ecx, 0xC0000080                     ; EFER
        rdmsr
        or eax, 0x100                           ; LME
        wrmsr
        mov eax, cr0
        or eax, 0x80000000                      ; PG
        mov cr0, eax
        jmp 0x08:lm64

bits 64
lm64:
        mov ax, 0x10
        mov ds, ax
        mov es, ax
        mov fs, ax
        mov gs, ax
        mov ss, ax
        mov rsp, 0x80000
        mov edi, PARAMS
        mov eax, C_BLOB
        call rax
.h:     cli
        hlt
        jmp .h

bits 16
; --------------------------------------------------------------------------
align 8
gdt:    dq 0
        dq 0x00AF9A000000FFFF                   ; 0x08 code64
        dq 0x00CF92000000FFFF                   ; 0x10 data, 4 GiB
        dq 0x00CF9A000000FFFF                   ; 0x18 code32
gdt_end:
gdtr:   dw gdt_end - gdt - 1
        dd gdt

boot_drive: db 0
use_edd:    db 0
tries:      db 0
rs_sec:     db 0
best_rank:  db 0xFF
            db 0
rs_cnt:     dw 0
rs_n:       dw 0
root_secs:  dw 0
run_cap:    dw 64
run_first:  dw 0
run_last:   dw 0
run_len:    dw 0
run_secs:   dw 0
next_c:     dw 0
cur_mode:   dw 0
want_w:     dw 0
want_h:     dw 0
ex_w:       dw 0
ex_h:       dw 0
lim_w:      dw 0
lim_h:      dw 0
best_mode:  dw 0
rs_lba:     dd 0
best_score: dd 0
data_lba:   dd 0
cur_dst:    dd 0

align 4
dap:        db 0x10, 0
dap_cnt:    dw 0
dap_off:    dw 0
dap_seg:    dw 0
dap_lba:    dq 0

name_kernel:  db 'NTOS    SYS'
name_ramdisk: db 'RAMDISK IMG'
name_cmdline: db 'CMDLINE TXT'
msg_banner:   db 'NTOS stage2', 13, 10, 0
msg_no64:     db 'NTOS: 64-bit CPU required', 0
msg_a20:      db 'NTOS: cannot enable A20', 0
msg_e820:     db 'NTOS: no E820 memory map', 0
msg_disk:     db 'NTOS: disk read error', 0
msg_nokernel: db 'NTOS: NTOS.SYS not found', 0
msg_toobig:   db 'NTOS: file too large', 0

; ---- C half --------------------------------------------------------------
        times 0x3000 - ($ - $$) db 0
%ifndef NO_CBLOB
        incbin "stage2c.bin"
%endif
        times 63 * 512 - ($ - $$) db 0
