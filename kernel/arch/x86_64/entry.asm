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
        iretq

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
