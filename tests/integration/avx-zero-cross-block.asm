; SPDX-License-Identifier: GPL-2.0-only
; Run with legacy SSE preservation disabled. The same wide reader must
; accept both nonzero and cleared high halves across linked blocks.
%if __BITS__ = 64
default rel
%endif
global _start
section .text
_start:
    mov ecx, 2000
.again:
    vmovdqu ymm0, [ones]
    vmovdqu ymm7, [ones]
    call .read
    cmp dword [result+16], -1
    jne fail
    call .clear
    call .narrow
    call .read
    cmp dword [result], -1
    jne fail
    cmp dword [result+16], 0
    jne fail
    ; A wide write must leave the other cleared high halves intact.
    vmovdqu ymm7, [ones]
    vzeroupper
    call .overwrite
    call .read
    cmp dword [result+16], -1
    jne fail
    vextracti128 [result], ymm7, 1
    cmp dword [result], 0
    jne fail
    dec ecx
    jnz .again
%if __BITS__ = 64
    mov eax, 13
    mov edi, 11
    lea rsi, [action]
    xor edx, edx
    mov r10d, 8
    syscall
    test eax, eax
    jnz fail
    vmovdqu ymm7, [ones]
    call .clear
    xor eax, eax
.fault:
    mov eax, [rax]
.resume:
    vmovdqu [result], ymm7
    cmp dword [result+16], 0
    jne fail
%endif
    xor ebx, ebx
    jmp exit
.clear:
    vzeroupper
    ret
.narrow:
    vpxor xmm1, xmm1, xmm1
    pxor xmm2, xmm2
    ret
.overwrite:
    vmovdqu ymm0, [ones]
    ret
.read:
    vmovdqu [result], ymm0
    ret
fail:
    mov ebx, 1
exit:
%if __BITS__ = 64
    mov edi, ebx
    mov eax, 60
    syscall
handler:
    lea rax, [_start.fault]
    cmp [rdx+168], rax
    jne fail
    lea rax, [_start.resume]
    mov [rdx+168], rax
    ret
restorer:
    mov eax, 15
    syscall
    jmp fail
section .rodata align=8
action: dq handler, 0x04000004, restorer, 0
%else
    mov eax, 1
    int 0x80
%endif
section .rodata
ones: times 8 dd -1
section .bss
result: resb 32
