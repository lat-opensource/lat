/* SPDX-License-Identifier: GPL-2.0-only */

    .text
    .global _start
_start:
    mov $13, %eax                 /* rt_sigaction(SIGALRM, &action, 0, 8) */
    mov $14, %edi
    lea action(%rip), %rsi
    xor %edx, %edx
    mov $8, %r10d
    syscall
    test %eax, %eax
    js fail

    mov $38, %eax                 /* setitimer(ITIMER_REAL, &timer, 0) */
    xor %edi, %edi
    lea timer(%rip), %rsi
    xor %edx, %edx
    syscall
    test %eax, %eax
    js fail

    lea spin(%rip), %r8
spin:
    cmpl $256, ticks(%rip)
    jae done
    jmp *%r8

done:
    xor %edi, %edi
    jmp finish
fail:
    mov $1, %edi
finish:
    mov $60, %eax
    syscall

handle_alarm:
    incl ticks(%rip)
    ret

restore:
    mov $15, %eax                 /* rt_sigreturn */
    syscall
    ud2

    .data
    .balign 8
action:
    .quad handle_alarm, 0x04000000, restore, 0
timer:
    .quad 0, 250, 0, 250
ticks:
    .long 0

    .section .note.GNU-stack,"",@progbits
