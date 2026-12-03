/*
 * Linux clears DF and TF on signal-handler entry while preserving the
 * interrupted flags in ucontext_t.  Wine relies on DF being clear before
 * running rep-string instructions in its SIGSEGV handler.
 */

.equ __NR_exit, 1
.equ __NR_rt_sigaction, 174
.equ SIGSEGV, 11
.equ SA_SIGINFO, 4
.equ UC_MCONTEXT, 0x14
.equ UC_EFLAGS, UC_MCONTEXT + 0x40
.equ DF_MASK, 0x400

.section .text
.global _start
.type _start, @function
_start:
    and $-16, %esp
    sub $32, %esp

    mov $__NR_rt_sigaction, %eax
    mov $SIGSEGV, %ebx
    mov $signal_action, %ecx
    xor %edx, %edx
    mov $8, %esi
    int $0x80
    test %eax, %eax
    jnz .Lfail_install

    std
    xor %edx, %edx
.Lfault:
    movl $1, (%edx)
    mov $6, %edi
    jmp .Lexit

.Lfail_install:
    mov $2, %edi
    jmp .Lexit
.Lfail_entry:
    mov $3, %edi
    jmp .Lexit
.Lfail_context:
    mov $4, %edi
    jmp .Lexit
.Lexit:
    mov %edi, %ebx
    mov $__NR_exit, %eax
    int $0x80
.size _start, .-_start

.type signal_handler, @function
signal_handler:
    pushfl
    pop %eax
    test $DF_MASK, %eax
    jnz .Lfail_entry

    testl $DF_MASK, UC_EFLAGS(%ecx)
    jz .Lfail_context

    cld
    xor %edi, %edi
    jmp .Lexit
.size signal_handler, .-signal_handler

.section .data
.align 4
signal_action:
    .long signal_handler
    .long SA_SIGINFO
    .long 0
    .long 0
    .long 0

.section .note.GNU-stack,"",@progbits
