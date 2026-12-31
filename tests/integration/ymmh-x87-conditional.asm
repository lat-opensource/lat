; SPDX-License-Identifier: GPL-2.0-only
; Each bit of the exit status identifies a failed YMM upper-half check.
%if __BITS__ = 64
default rel
%endif
global _start
section .text
%macro prepare 0
    vmovdqu ymm0, [ones]
    vzeroupper
%endmacro

%macro check_zero 1
    vextracti128 xmm1, ymm0, 1
    vptest xmm1, xmm1
    setnz al
    movzx eax, al
    shl eax, %1
    or ebx, eax
%endmacro

_start:
    xor ebx, ebx
    ; Check a live upper half before another helper can save matching bits.
    vmovdqu ymm0, [ones]
    fldz
    fsin
    fstp st0
    vextracti128 xmm1, ymm0, 1
    vpmovmskb eax, xmm1
    cmp eax, 0xffff
    setne bl
    shl ebx, 6

    prepare
    fild qword [ones]       ; -1 takes the hardware path
    check_zero 0
    fstp st0

    prepare
    fild qword [large]      ; requires the software helper
    check_zero 1
    fstp st0

    fld1
    prepare
    fist dword [result]
    check_zero 2
    fstp st0

    fld1
    prepare
    fistp qword [result]
    check_zero 3

    ; A single pending clear must not affect an unrelated live register.
    vmovdqu ymm7, [ones]
    vmovdqu ymm0, [ones]
    vpaddd xmm0, xmm0, xmm0
    fild qword [ones]
    check_zero 4
    vextracti128 xmm1, ymm7, 1
    vpmovmskb eax, xmm1
    cmp eax, 0xffff
    setne al
    movzx eax, al
    shl eax, 5
    or ebx, eax
    fstp st0

%if __BITS__ = 64
    mov edi, ebx
    mov eax, 60
    syscall
%else
    mov eax, 1
    int 0x80
%endif
section .rodata
ones: times 4 dq -1
large: dq 0x4000000000000001
section .bss
result: resq 1
