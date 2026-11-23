.text
.global _start
.type _start,@function
_start:
    pxor %xmm0, %xmm0
    pxor %xmm1, %xmm1
    # SHA helper calls expand to enough host code to cross 65535 bytes
    # before reaching the guest instruction limit for one TB.
    .rept 144
    sha1msg1 %xmm1, %xmm0
    .endr
    movd %xmm0, %edi
    test %edi, %edi
    jne fail
    mov $42, %edi
    jmp exit
fail:
    mov $1, %edi
exit:
    mov $60, %eax
    syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
