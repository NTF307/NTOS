; SPDX-License-Identifier: GPL-3.0-or-later
; Copyright (C) 2026 NTF307 and NTOS contributors
; Interrupt stubs, context switch, stack switching helpers.
bits 64
default rel

extern trap_dispatch
extern sched_finish_new
extern thread_exit

section .text

; ---- 256 interrupt stubs; each normalises the frame to (error, vector) -------
%assign i 0
%rep 256
  %if (i == 8) || (i == 10) || (i == 11) || (i == 12) || (i == 13) || (i == 14) || (i == 17) || (i == 21) || (i == 29) || (i == 30)
isr_ %+ i:
        push i
  %else
isr_ %+ i:
        push 0
        push i
  %endif
        jmp isr_common
%assign i i+1
%endrep

isr_common:
        test byte [rsp+24], 3          ; interrupted ring 3? then switch to the kernel GS base
        jz .gs_ok
        swapgs
.gs_ok:
        push rax
        push rbx
        push rcx
        push rdx
        push rsi
        push rdi
        push rbp
        push r8
        push r9
        push r10
        push r11
        push r12
        push r13
        push r14
        push r15
        cld
        mov rdi, rsp
        call trap_dispatch
global isr_return
isr_return:
        cli                            ; nothing may interrupt us once GS is swapped back to the user value below:
                                       ; an IRQ between swapgs and iretq would enter the kernel (CS=8, no swapgs)
                                       ; with the user GS base and fault on the first gs: access. Callers can
                                       ; arrive with IF=1 (enter_user after sched_finish_new's sti); iretq restores
                                       ; the interrupted context's IF from the frame, so this changes nothing else.
        pop r15
        pop r14
        pop r13
        pop r12
        pop r11
        pop r10
        pop r9
        pop r8
        pop rbp
        pop rdi
        pop rsi
        pop rdx
        pop rcx
        pop rbx
        pop rax
        add rsp, 16
        test byte [rsp+8], 3           ; returning to ring 3: restore the user GS base
        jz .iret
        swapgs
.iret:
        iretq

; void enter_user(struct regs *r /*rdi*/): never returns; leaves the kernel through the interrupt-return path
global enter_user
enter_user:
        mov rsp, rdi
        jmp isr_return

; ---- syscall entry (LSTAR). rax = nr, args rdi rsi rdx r10 r8 r9; rcx = user rip, r11 = user rflags.
; Builds a struct regs frame so the dispatcher, kill/exit paths and the iretq fallback share one layout.
global syscall_entry
extern syscall_dispatch
syscall_entry:
        swapgs
        mov [gs:16], rsp
        mov rsp, [gs:8]
        push qword 0x23                ; ss  (SEL_UDATA|3)
        push qword [gs:16]             ; rsp
        push r11                       ; rflags
        push qword 0x2b                ; cs  (SEL_UCODE|3)
        push rcx                       ; rip
        push qword 0                   ; error
        push qword 0x80                ; vector (pseudo)
        push rax
        push rbx
        push rcx
        push rdx
        push rsi
        push rdi
        push rbp
        push r8
        push r9
        push r10
        push r11
        push r12
        push r13
        push r14
        push r15
        cld
        mov rdi, rsp
        call syscall_dispatch
        cli
        pop r15
        pop r14
        pop r13
        pop r12
        pop r11
        pop r10
        pop r9
        pop r8
        pop rbp
        pop rdi
        pop rsi
        pop rdx
        pop rcx
        pop rbx
        pop rax
        add rsp, 16
        mov rcx, [rsp]                 ; user rip
        mov r11, rcx
        shr r11, 47                    ; sysret #GPs (in ring 0!) on a non-canonical RIP: only use it for user-half RIPs
        jnz .slow
        cmp qword [rsp+8], 0x2b        ; frame still describes 64-bit user mode
        jne .slow
        mov r11, [rsp+16]              ; user rflags
        mov rsp, [rsp+24]
        swapgs
        o64 sysret
.slow:
        swapgs
        iretq

; long uaccess_copy(void *dst, const void *src, size_t n): 0, or -1 if the access faulted.
; The page-fault handler recognises a kernel-mode fault at uaccess_copy_insn and resumes at uaccess_fixup.
global uaccess_copy
global uaccess_copy_insn
global uaccess_fixup
extern g_smap
uaccess_copy:
        mov rcx, rdx
        cld
        cmp byte [rel g_smap], 0
        je .go
        stac                           ; SMAP: allow supervisor access to user pages for this one instruction
.go:
uaccess_copy_insn:
        rep movsb
        cmp byte [rel g_smap], 0
        je .done
        clac
.done:
        xor eax, eax
        ret
uaccess_fixup:
        cmp byte [rel g_smap], 0
        je .bad
        clac
.bad:
        mov eax, -1
        ret

; void ctx_switch(uint64_t *old_rsp /*rdi*/, uint64_t new_rsp /*rsi*/)
global ctx_switch
ctx_switch:
        push rbp
        push rbx
        push r12
        push r13
        push r14
        push r15
        mov [rdi], rsp
        mov rsp, rsi
        pop r15
        pop r14
        pop r13
        pop r12
        pop rbx
        pop rbp
        ret

; First code a new thread runs (reached by ctx_switch's ret). r12 = fn, r13 = arg.
global thread_start_asm
thread_start_asm:
        call sched_finish_new
        mov rdi, r13
        call r12
        call thread_exit
        ud2

; void switch_stack_call(void *stack_top /*rdi*/, void (*fn)(void) /*rsi*/)
global switch_stack_call
switch_stack_call:
        mov rsp, rdi
        xor ebp, ebp
        call rsi
        ud2

; void vmm_switch_asm(uint64_t cr3 /*rdi*/, void *stack_top /*rsi*/, void (*fn)(void) /*rdx*/)
global vmm_switch_asm
vmm_switch_asm:
        mov cr3, rdi
        mov rsp, rsi
        xor ebp, ebp
        call rdx
        ud2

section .rodata
align 8
global isr_stub_table
isr_stub_table:
%assign i 0
%rep 256
        dq isr_ %+ i
%assign i i+1
%endrep
