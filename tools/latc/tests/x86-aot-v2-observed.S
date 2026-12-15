.global _start, extra_path
.section .text
_start:
    cmpq $1,(%rsp)
    jne extra_path
    mov $11,%edi
    jmp finish
    .balign 64
extra_path:
    mov $23,%edi
    jmp finish
    .balign 64
finish:
    xor %edi,%edi
    mov $60,%eax
    syscall
