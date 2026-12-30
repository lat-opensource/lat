; SPDX-License-Identifier: GPL-2.0-only
; Legacy XMM writes preserve YMM[255:128]; VEX.128 writes clear it.
%if __BITS__ = 64
default rel
%endif
global _start

%macro CHECK 3-4 initial
    vmovdqu [actual], ymm%1
%assign i 0
%rep 4
    mov eax, [actual + 4*i]
    cmp eax, [%2 + 4*i]
    jne fail
%assign i i+1
%endrep
%rep 4
    mov eax, [actual + 4*i]
%if %3
    test eax, eax
%else
    cmp eax, [%4 + 4*i]
%endif
    jne fail_high
%assign i i+1
%endrep
%endmacro

%macro CHECK_SCALAR 3
    vmovdqu ymm0, [scalar_seed_s]
    %1ss xmm0, [%2 %+ _s]
    CHECK 0, %3 %+ _s, 0, scalar_seed_s
    vmovdqu ymm0, [scalar_seed_d]
    %1sd xmm0, [%2 %+ _d]
    CHECK 0, %3 %+ _d, 0, scalar_seed_d
%endmacro

section .text
_start:
    mov ebx, 1
    CHECK_SCALAR add, roots, scalar_six
    CHECK_SCALAR sub, roots, scalar_two
    CHECK_SCALAR mul, roots, scalar_eight
    CHECK_SCALAR div, roots, scalar_two
    CHECK_SCALAR sqrt, squares, scalar_two
    CHECK_SCALAR min, roots, scalar_two
    CHECK_SCALAR max, roots, scalar_seed
    vmovdqu ymm0, [initial]
    movss xmm0, [scalar]
    CHECK 0, scalar, 0
    vmovdqu ymm7, [initial]
    movsd xmm7, [scalar]
    CHECK 7, scalar, 0
    vmovdqu ymm7, [initial]
    movsd xmm7, [other]
    CHECK 7, low_pair, 0
    mov eax, 0x5a
    vmovd xmm0, eax
    jmp .broadcast
.broadcast:
    vpbroadcastb ymm0, xmm0
    jmp .store_broadcast
.store_broadcast:
    CHECK 0, broadcast_bytes, 0, broadcast_bytes
    vzeroupper
    CHECK 0, broadcast_bytes, 1
    ; Enter the same returning SSE block with each upper-half owner.
    vmovdqu ymm0, [initial]
    vpand ymm0, ymm0, ymm0
    call .clear_low
    CHECK 0, zero_xmm, 0, initial
    vmovdqu ymm0, [other]
    pxor xmm1, xmm1
    call .clear_low
    CHECK 0, zero_xmm, 0, other
    ; Reuse the same SSE callee after VZEROUPPER and after a wide write.
    ; Both the modified and untouched registers must have zero high halves.
    vmovdqu ymm7, [other]
    vmovdqu ymm0, [initial]
    vpand ymm0, ymm0, ymm0
    vzeroupper
    call .clear_low
    vpand ymm7, ymm7, ymm7
    CHECK 7, other, 1
    CHECK 0, zero_xmm, 1
    vmovdqu ymm0, [initial]
    call .clear_low
    CHECK 0, zero_xmm, 0, initial
    vmovdqu ymm7, [initial]
    call .standalone_clear
    call .clear_low
    vmovdqu ymm1, [other]
    CHECK 1, other, 0, other
    CHECK 7, initial, 1
    ; The same standalone clear can enter with either upper-half owner.
    vmovdqu ymm0, [initial]
    vpand ymm0, ymm0, ymm0
    call .standalone_clear
    CHECK 0, initial, 1
    vmovdqu ymm0, [other]
    pxor xmm1, xmm1
    call .standalone_clear
    CHECK 0, other, 1
    jmp .after_clear
.clear_low:
    pxor xmm0, xmm0
    ret
.standalone_clear:
    vzeroupper
    ret
.after_clear:
    ; MMX mode changes must not overwrite the adjacent YMM owner or
    ; switch address. Cross both ownership boundaries after EMMS.
    vmovdqu ymm0, [initial]
    pxor xmm0, xmm0
    movq mm2, [other]
    emms
    vpand ymm0, ymm0, ymm0
    CHECK 0, zero_xmm, 0, initial
    movq mm2, [other]
    emms
    pxor xmm0, xmm0
    CHECK 0, zero_xmm, 0, initial
    ; A full pending clear can change owner without copying stale lanes.
%if __BITS__ = 64
%define LAST_YMM 15
%else
%define LAST_YMM 7
%endif
    vmovdqu ymm0, [initial]
    vmovdqu ymm%+LAST_YMM, [other]
    vpand ymm0, ymm0, ymm0
    vzeroupper
    pxor xmm2, xmm2
    CHECK 0, initial, 1
    CHECK LAST_YMM, other, 1
    vmovdqu ymm0, [initial]
    vmovdqu ymm%+LAST_YMM, [other]
    pxor xmm2, xmm2
    vzeroupper
    vpand ymm0, ymm0, ymm0
    CHECK 0, initial, 1
    CHECK LAST_YMM, other, 1
    pxor xmm2, xmm2
    vzeroupper
    vmovdqu ymm%+LAST_YMM, [other]
    vpand ymm0, ymm0, ymm0
    CHECK LAST_YMM, other, 0, other
%undef LAST_YMM
%if __BITS__ = 64
    ; Indexed, unaligned load and store must touch exactly 16 bytes.
    vmovdqu ymm0, [initial]
    lea rsi, [other - 3]
    mov ecx, 3
    movupd xmm0, [rsi + rcx]
    lea rdi, [copy_result]
    vmovdqu [copy_result], ymm0
    movups [rdi + rcx], xmm0
    movdqu xmm1, [copy_result + 3]
    pcmpeqb xmm1, [other]
    pmovmskb eax, xmm1
    cmp eax, 0xffff
    jne fail
    mov al, [other + 2]
    cmp al, [copy_result + 2]
    jne fail
    mov al, [initial + 19]
    cmp al, [copy_result + 19]
    jne fail
    CHECK 0, other, 0, initial
    ; Scalar indexed accesses must not widen stores or clobber YMMH.
    lea rsi, [scalar - 3]
    movss xmm0, [rsi + rcx]
    mov dword [copy_result + 7], -1
    movss [rdi + rcx], xmm0
    mov eax, [scalar]
    cmp eax, [copy_result + 3]
    jne fail
    cmp dword [copy_result + 7], -1
    jne fail
    CHECK 0, scalar, 0, initial
    lea rsi, [other - 3]
    movsd xmm0, [rsi + rcx]
    mov dword [copy_result + 11], -1
    movsd [rdi + rcx], xmm0
    mov rax, [other]
    cmp rax, [copy_result + 3]
    jne fail
    cmp dword [copy_result + 11], -1
    jne fail
    CHECK 0, low_pair, 0, initial
%endif
    ; A full load synchronizes both copies, but a VEX.128 write invalidates it.
    vmovdqu ymm2, [initial]
    vmovdqu ymm3, [other]
    vmovdqu [actual], ymm3
    vmovdqu [copy_result], ymm2
    vmovdqu xmm2, [other]
    vmovdqu [actual], ymm2
    cmp dword [actual + 16], 0
    jne fail_high
    cmp dword [copy_result + 28], 0x76543210
    jne fail_high
    jmp .check_synced
.check_synced:
    CHECK 3, other, 0, other
    CHECK 2, other, 1
    vmovdqu ymm2, [initial]
    pxor xmm2, xmm2
    vextracti128 [copy_result], ymm2, 1
    vextractf128 xmm2, ymm2, 1
    vextracti128 xmm3, ymm2, 1
    CHECK 2, initial+16, 1
    CHECK 3, zero_xmm, 1
    vmovdqu xmm4, [copy_result]
    CHECK 4, initial+16, 1
    ; Extracting the low lane must neither consume nor lose a deferred clear.
    vmovdqu ymm2, [other]
    vmovdqu xmm2, [initial]
    vextracti128 [copy_result], ymm2, 0
    vextractf128 xmm2, ymm2, 0
    vmovdqu xmm3, [copy_result]
    CHECK 2, initial, 1
    CHECK 3, initial, 1
    ; Only the low halves match. Verify both the saved and live copies.
    vmovdqu ymm2, [initial]
    vmovdqu xmm3, [initial]
    vpcmpeqb ymm2, ymm2, ymm3
    vpmovmskb eax, ymm2
    cmp eax, 0xffff
    jne fail_high
    ; Compare a saved YMM operand across a block boundary.
    vpcmpeqw ymm4, ymm2, [low_ones]
    vpcmpeqd ymm5, ymm4, [low_ones]
    vpcmpeqq ymm6, ymm5, [low_ones]
    vpor ymm5, ymm5, ymm6
    vpmovmskb eax, ymm5
    cmp eax, -1
    jne fail_high
    CHECK 5, low_ones, 0, all_ones
    vpcmpeqb ymm2, ymm2, [low_ones]
    jmp .check_overlap
.check_overlap:
    CHECK 2, all_ones, 0, all_ones
    vmovdqu ymm3, [low_ones]
    pxor xmm2, xmm2
    vpandn ymm2, ymm3, ymm2
    vpmovmskb eax, ymm2
    cmp eax, 0xffff0000
    jne fail_high
    CHECK 2, zero_xmm, 0, all_ones
    CHECK 3, low_ones, 1
    vmovdqu ymm2, [initial]
    vmovdqu ymm3, [other]
    vunpckhpd xmm2, xmm2, xmm3
    CHECK 2, unpack_hd, 1
    vmovdqu ymm2, [initial]
    vunpcklpd xmm2, xmm2, [other]
    CHECK 2, unpack_ld, 1
    vmovdqu ymm2, [initial]
    vunpckhps xmm2, xmm2, xmm3
    CHECK 2, unpack_hs, 1
    vmovdqu ymm2, [initial]
    vunpcklps xmm2, xmm2, [other]
    CHECK 2, unpack_ls, 1
    CHECK 3, other, 0, other
    vmovdqu ymm2, [convert_s]
    vmovdqu ymm3, [convert_d]
    jmp .convert_to_int
.convert_to_int:
    vcvtss2si eax, xmm2
    vcvttss2si ecx, xmm2
    vcvtsd2si edx, xmm3
    vcvttsd2si esi, xmm3
    cmp eax, 3
    jne fail
    cmp ecx, 2
    jne fail
    cmp edx, -3
    jne fail
    cmp esi, -2
    jne fail
    CHECK 2, convert_s, 0, convert_s
    CHECK 3, convert_d, 0, convert_d
    mov edx, 3
    vmovdqu ymm2, [initial]
    vcvtsi2sd xmm2, xmm2, edx
    CHECK 2, int_to_d, 1
    vmovdqu ymm3, [other]
    vcvtsi2ss xmm3, xmm2, edx
    CHECK 3, int_to_s, 1
    vmovdqu ymm4, [initial]
    vcvtss2sd xmm4, xmm4, xmm3
    CHECK 4, int_to_d, 1
    vmovdqu ymm5, [other]
    vcvtsd2ss xmm5, xmm2, xmm4
    CHECK 5, int_to_s, 1
%if __BITS__ = 64
    ; Restoring the last register must not undo a later legacy low write.
    vmovdqu ymm15, [initial]
    movdqu xmm15, [other]
    jmp .check_last
.check_last:
    CHECK 15, other, 0, initial
    call .standalone_clear
    call .standalone_clear
    CHECK 15, other, 1
    vmovdqu ymm15, [initial]
    pxor xmm0, xmm0
    call .standalone_clear
    CHECK 15, initial, 1
    vmovdqu ymm8, [other]
    vpand ymm8, ymm8, ymm8
    jmp .check_bank
.check_bank:
    pxor xmm0, xmm0
    CHECK 8, other, 0, other
    call .standalone_clear
    CHECK 8, other, 1
%endif
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [other]
    jmp .scalar_moves
.scalar_moves:
    movsd xmm0, xmm1
    movss xmm1, [scalar]
    jmp .check_moves
.check_moves:
    CHECK 0, mov_low, 0
    CHECK 1, scalar, 0, other
    vmovdqu ymm1, [other]
    vpand ymm1, ymm1, ymm1
    mov ecx, 64
.movss_loop:
    movss xmm1, [scalar]
    dec ecx
    jnz .movss_loop
    CHECK 1, scalar, 0, other
    ; The first compare enters from AVX; later iterations stay in SSE.
    vmovdqu ymm0, [initial]
    vpand ymm0, ymm0, ymm0
    mov ecx, 64
.compare_loop:
    pxor xmm0, xmm0
    comisd xmm0, xmm0
    jae .compare_taken
    jmp fail
.compare_taken:
    paddd xmm0, xmm0
    sub ecx, 1
    jnz .compare_loop
    CHECK 0, zero_xmm, 0
    ; A cold SSE entry does not imply an SSE exit after a full YMM read.
    vmovdqu ymm0, [initial]
    mov ecx, 64
    jmp .mixed_loop
.mixed_loop:
    pxor xmm0, xmm0
    vmovdqu ymm1, ymm0
    sub ecx, 1
    jnz .mixed_loop
    CHECK 1, zero_xmm, 0
    vmovdqu ymm0, [initial]
    pxor xmm0, xmm0
    vptest xmm0, xmm0
    jnz fail
    vtestps xmm0, xmm0
    jnz fail
    vtestpd xmm0, xmm0
    jnz fail
    vptest ymm0, ymm0
    jz fail
    ptest xmm0, xmm0
    jnz fail
    vtestps ymm0, ymm0
    jz fail
    vtestpd ymm0, ymm0
    jz fail
    CHECK 0, zero_xmm, 0
    vmovdqu ymm0, [other]
%assign reg 1
%rep 6
    vmovdqu ymm%[reg], [initial]
%assign reg reg+1
%endrep
    jmp .copy_registers
.copy_registers:
    movaps xmm1, xmm0
    movups xmm2, xmm0
    movapd xmm3, xmm0
    movupd xmm4, xmm0
    movdqa xmm5, xmm0
    movdqu xmm6, xmm0
    jmp .check_copies
.check_copies:
%assign reg 1
%rep 6
    CHECK reg, other, 0
%assign reg reg+1
%endrep
%if __BITS__ = 64
    vmovdqu ymm15, [initial]
    movss xmm15, [scalar]
    CHECK 15, scalar, 0
%endif

    mov ebx, 2
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [other]
    movss xmm0, xmm1
    CHECK 0, scalar_reg, 0
    movaps xmm0, xmm1
    CHECK 0, other, 0
    movdqu xmm0, [other]
    CHECK 0, other, 0
    movntdqa xmm0, [other]
    CHECK 0, other, 0
    paddd xmm0, xmm1
    CHECK 0, doubled, 0
    vmovdqu [actual], ymm1
    cmp dword [actual + 16], 0x0badcafe
    jne fail
    pslld xmm0, 1
    CHECK 0, quadrupled, 0

    ; Interleave independent destinations and immediate low-half consumers.
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [other]
    vmovdqu ymm2, [initial]
    vmovdqu ymm3, [other]
    movaps xmm0, xmm1
    paddd xmm2, xmm0
    movaps xmm3, xmm0
    paddd xmm0, xmm3
    movaps xmm2, xmm0
    paddd xmm1, xmm3
    CHECK 0, doubled, 0
    CHECK 1, doubled, 0, other
    CHECK 2, doubled, 0
    CHECK 3, other, 0, other

    ; Leave translated code in each mode, then read both halves in a new TB.
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [other]
%if __BITS__ = 64
    mov eax, 39  ; getpid
    syscall
%else
    mov eax, 20
    int 0x80
%endif
    jmp .legacy
.legacy:
    movaps xmm0, xmm1
    paddd xmm0, xmm1
%if __BITS__ = 64
    mov eax, 39
    syscall
%else
    mov eax, 20
    int 0x80
%endif
    jmp .full
.full:
    CHECK 0, doubled, 0
    CHECK 1, other, 0, other

    ; Direct links may bypass a guard only while the owner stays the same.
    ; Include scalar work before the first vector instruction on each edge.
    mov ecx, 32
    xor edx, edx
.avx_entry:
    inc edx
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [other]
    jmp .sse_entry
.sse_entry:
    inc edx
    movaps xmm0, xmm1
    mov eax, 3
.sse_loop:
    inc edx
    paddd xmm0, xmm1
    dec eax
    jnz .sse_loop
    jmp .avx_read
.avx_read:
    inc edx
    vmovdqu ymm2, ymm0
    dec ecx
    jnz .avx_entry
    cmp edx, 32 * 6
    jne fail
    CHECK 2, quadrupled, 0
    CHECK 1, other, 0, other

    ; Keep the VEX.128 block separate from all full-width accesses.
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [other]
    vmovdqu ymm2, [initial]
    vmovdqu ymm3, [initial]
    jmp .narrow
.narrow:
    movaps xmm0, [scalar]
    vmovss xmm2, [scalar]
    vmovd xmm3, [integer]
    vucomiss xmm0, xmm2
    vfmadd132ss xmm2, xmm0, xmm0
    movaps xmm3, xmm1
    jmp .wide
.wide:
    CHECK 0, scalar, 0
    CHECK 1, other, 0, other
    CHECK 2, six, 1
    CHECK 3, other, 1
    vmovdqu ymm2, [initial]
    vmovdqu ymm3, [initial]
    vmovdqu ymm4, [initial]
    jmp .move_compare
.move_compare:
    movaps xmm0, [scalar]
    vmovq [actual], xmm1
    vmovq xmm2, [actual]
    vcmpeqsd xmm3, xmm0, xmm0
    vblendvpd xmm4, xmm1, xmm0, xmm3
    jmp .check_compare
.check_compare:
    CHECK 1, other, 0, other
    CHECK 2, low_pair, 1
    CHECK 3, equal_low, 1
    CHECK 4, selected, 1
    vmovdqu ymm0, [initial]
    movaps xmm0, xmm1
    jmp .clear_high
.clear_high:
    vzeroupper
    CHECK 0, other, 1
    vmovdqu ymm0, [initial]
    movaps xmm0, xmm1
    jmp .clear_all
.clear_all:
    vzeroall
    CHECK 0, zero, 1
    CHECK 1, zero, 1
%if __BITS__ = 64
    mov eax, 13                 ; rt_sigaction(SIGSEGV, ...)
    mov edi, 11
    lea rsi, [fault_action]
    xor edx, edx
    mov r10d, 8
    syscall
    test rax, rax
    jnz fail
    ; Fault after a full deferred clear crossed a call. The handler skips
    ; the load, so both the SSE result and the zero highs must survive.
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [other]
    vzeroupper
    call _start.clear_low
    xor eax, eax
zero_fault:
    movdqu xmm0, [rax]
zero_resume:
    CHECK 0, zero_xmm, 1
    CHECK 1, other, 1
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [other]
    paddd xmm0, xmm1
    xor eax, eax
faulting_load:
    movdqu xmm0, [rax]
resume_load:
    CHECK 0, sum, 0
    CHECK 1, other, 0, other
%endif

    mov ebx, 3
    vmovdqu ymm0, [initial]
    vmovdqa xmm0, xmm0
    movsd xmm0, [scalar]
    pxor xmm0, xmm0
    CHECK 0, zero, 1
    vmovdqu ymm0, [initial]
    vmovdqa xmm0, xmm0
    jmp next_tb
next_tb:
    movss xmm0, [scalar]
    CHECK 0, scalar, 1

    mov ebx, 4
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [initial]
    vmovdqu ymm3, [initial]
    ; Compare-string helper writes XMM0, not its explicit XMM1 operand.
    pcmpistrm xmm1, [letters], 8
    CHECK 0, zero, 0
    CHECK 1, initial, 0
    CHECK 3, initial, 0

    mov ebx, 5
    vmovdqu ymm0, [initial]
    vmovdqu ymm2, [initial]
    aesimc xmm0, [zero]
    CHECK 0, zero, 0
    CHECK 2, initial, 0
    aesenc xmm0, xmm0
    CHECK 0, aes_zero, 0

    mov ebx, 6
    vmovdqu ymm0, [initial]
    movhpd xmm0, [other]
    CHECK 0, mov_high, 0
    movlpd xmm0, [initial]
    CHECK 0, mov_high, 0
    movhps xmm0, [initial + 8]
    CHECK 0, initial, 0
    movlps xmm0, [other]
    CHECK 0, mov_low, 0
    movlhps xmm0, xmm0
    CHECK 0, mov_same, 0
    vmovdqu ymm1, [other]
    movlhps xmm0, xmm1
    CHECK 0, mov_same, 0

    mov ebx, 7
    vmovdqu ymm0, [initial]
    mov eax, 5
    pinsrd xmm0, eax, 0xfe
    CHECK 0, ins_d, 0
%if __BITS__ = 64
    pinsrq xmm0, [other], 0xff
    CHECK 0, mov_high, 0
%endif

    mov ebx, 8
    vmovdqu ymm0, [initial]
    mov eax, 9
    cvtsi2ss xmm0, eax
    CHECK 0, cvt_single, 0
    cvtsi2sd xmm0, [integer]
    CHECK 0, cvt_double, 0
    roundsd xmm0, xmm0, 4
    CHECK 0, cvt_double, 0
    cmpeqsd xmm0, xmm0
    CHECK 0, cmp_double, 0
    roundss xmm0, [squares_s], 0
    CHECK 0, round_single, 0
    cmpss xmm0, [squares_s], 7
    CHECK 0, cmp_double, 0

    mov ebx, 9
    sqrtps xmm0, [squares_s]
    CHECK 0, roots_s, 0
    cvtps2pd xmm0, xmm0
    CHECK 0, roots_d, 0
    sqrtpd xmm0, [squares_d]
    CHECK 0, roots_d, 0

    mov ebx, 10
    ; Give the scalar operations live XMM lanes, then repeat after a load
    ; that makes them known zero. Both forms must preserve the YMM lanes.
    vmovdqu ymm0, [initial]
    cvtsi2ss xmm0, [integer]
    addss xmm0, [squares_s]
    CHECK 0, add_single, 0
    cvtss2sd xmm0, [squares_s]
    addsd xmm0, [squares_d]
    CHECK 0, add_double, 0
    movsd xmm0, [squares_d]
    addsd xmm0, [squares_d]
    CHECK 0, add_double_zero, 0
    movss xmm0, [squares_s]
    addss xmm0, [squares_s]
    CHECK 0, add_single_zero, 0

    mov ebx, 11
    vmovdqu ymm0, [initial]
    paddd xmm0, xmm0
    CHECK 0, initial_doubled, 0
    paddd xmm0, [other]
    CHECK 0, sum_with_memory, 0
    vmovdqu ymm0, [initial]
    vmovdqa xmm0, xmm0
    paddd xmm0, [other]
    CHECK 0, sum, 1

    mov ebx, 12
    vmovdqu ymm0, [initial]
    movaps xmm0, [squares_s]
    addps xmm0, xmm0
    CHECK 0, squares_doubled, 0
    cvtpd2ps xmm0, [squares_d]
    CHECK 0, narrowed, 0
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [other]
    ; PALIGNR needs two shifts and combines both XMM operands.
    palignr xmm0, xmm1, 8
    CHECK 0, aligned, 0
    CHECK 1, other, 0, other
    vmovdqu ymm0, [initial]
    ; PINSRW reads unmodified lanes implicitly from its destination.
    mov eax, 9
    pinsrw xmm0, eax, 6
    CHECK 0, ins_w, 0
    ; This mask writes no lanes, but a memory source must still be read.
    blendps xmm0, [other], 0
    CHECK 0, ins_w, 0

    mov ebx, 13
    vmovdqu ymm0, [initial]
    unpckhpd xmm0, [other]
    CHECK 0, unpack_high, 0
    vmovdqu ymm0, [initial]
    shufpd xmm0, [other], 1
    CHECK 0, shuffle, 0
    vmovdqu ymm0, [initial]
    shufpd xmm0, [other], 2
    CHECK 0, shuffle_high, 0
    movaps xmm0, [roots_s]
    roundps xmm0, xmm0, 4
    CHECK 0, roots_s, 0
    dpps xmm0, [roots_s], 0xff
    CHECK 0, dot_product, 0

    mov ebx, 14
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [other]
    packssdw xmm0, xmm1
    CHECK 0, packed_words, 0
    CHECK 1, other, 0, other
    vmovdqu ymm0, [initial]
    packuswb xmm0, xmm0
    CHECK 0, packed_bytes, 0
    vmovdqu ymm0, [initial]
    blendps xmm0, xmm1, 4
    CHECK 0, blended, 0
    vmovdqu ymm0, [initial]
    blendps xmm0, xmm1, 0xff
    CHECK 0, other, 0
    vmovdqu ymm0, [initial]
    blendpd xmm0, [other], 0xff
    CHECK 0, other, 0

    mov ebx, 15
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [other]
    paddd xmm0, xmm1
    paddd xmm0, xmm0
    psubd xmm0, xmm1
    pslld xmm0, 1
    paddd xmm1, xmm0
    CHECK 0, chain, 0
    CHECK 1, chain_other, 0, other
    vmovdqu ymm0, [initial]
    paddd xmm0, xmm0
    paddd xmm0, [other]
    pshufd xmm0, xmm0, 0x1b
    CHECK 0, reversed_sum, 0

    ; Scalar results are consumed before another full XMM write. SHBR
    ; may discard the other XMM lanes, but YMM[255:128] stays live.
    mov ebx, 32
    vmovdqu ymm0, [initial]
    vmovdqu ymm1, [initial]
    movaps xmm2, [other]
    mov ecx, 2048
.scalar_loop:
    movsd xmm0, [squares_d]
    addsd xmm0, xmm0
    roundsd xmm0, xmm0, 0
    movsd [actual], xmm0
    movss xmm1, [squares_s]
    addss xmm1, xmm1
    roundss xmm1, xmm1, 4
    movd eax, xmm1
    movaps xmm1, xmm2
    mov [actual+8], eax
    movaps xmm0, [other]
    dec ecx
    jnz .scalar_loop
    cmp dword [actual], 0
    jne fail
    cmp dword [actual+4], 0x40200000
    jne fail
    cmp dword [actual+8], 0x41000000
    jne fail
    CHECK 0, other, 0
    CHECK 1, other, 0

    xor ebx, ebx
    jmp fail
fail_high:
    add ebx, 16
fail:
%if __BITS__ = 64
    mov edi, ebx
    mov eax, 60
    syscall
%else
    mov eax, 1
    int 0x80
%endif

%if __BITS__ = 64
fault_handler:
    lea rax, [zero_fault]
    cmp [rdx+168], rax
    jne .nonzero
    lea rax, [zero_resume]
    mov [rdx+168], rax
    ret
.nonzero:
    lea rax, [faulting_load]
    cmp [rdx+168], rax          ; ucontext_t.uc_mcontext.gregs[REG_RIP]
    jne fail
    lea rax, [resume_load]
    mov [rdx+168], rax
    ret
fault_return:
    mov eax, 15                 ; rt_sigreturn
    syscall
    jmp fail                    ; rt_sigreturn must not fall through
section .rodata align=8
fault_action: dq fault_handler, 0x04000004, fault_return, 0
%endif
section .rodata align=32
align 32
initial: dd 1, 2, 3, 4, 0x12345678, 0x89abcdef, 0xfedcba98, 0x76543210
zero_xmm: dd 0, 0, 0, 0
low_ones: dq -1, -1, 0, 0
unpack_hd: dd 3, 4, 7, 8
unpack_ld: dd 1, 2, 5, 6
unpack_hs: dd 3, 7, 4, 8
unpack_ls: dd 1, 5, 2, 6
convert_s: dd 2.75, 2, 3, 4, 5, 6, 7, 8
convert_d: dq -2.75, 2, 3, 4
int_to_d: dd 0, 0x40080000, 3, 4
int_to_s: dd 3.0, 0x40080000, 3, 4
all_ones: dq -1, -1, -1, -1
broadcast_bytes: times 32 db 0x5a
other: dd 5, 6, 7, 8, 0x0badcafe, 0, 0, 0
scalar: dd 0x40000000, 0, 0, 0
six: dd 6.0, 0, 0, 0
low_pair: dd 5, 6, 0, 0
equal_low: dd -1, -1, 0, 0
selected: dd 0x40000000, 0, 7, 8
scalar_reg: dd 5, 2, 3, 4
doubled: dd 10, 12, 14, 16
quadrupled: dd 20, 24, 28, 32
mov_high: dd 1, 2, 5, 6
mov_low: dd 5, 6, 3, 4
mov_same: dd 5, 6, 5, 6
ins_d: dd 1, 2, 5, 4
integer: dd 9
cvt_single: dd 0x41100000, 2, 3, 4
cvt_double: dq 9.0
    dd 3, 4
cmp_double: dd -1, -1, 3, 4
round_single: dd 0x40800000, -1, 3, 4
squares_s: dd 4.0, 9.0, 16.0, 25.0
scalar_seed_s: dd 4.0, 2, 3, 4, 5, 6, 7, 8
scalar_seed_d: dq 4.0, 3, 5, 7
scalar_two_s: dd 2.0, 2, 3, 4
scalar_two_d: dq 2.0, 3
scalar_six_s: dd 6.0, 2, 3, 4
scalar_six_d: dq 6.0, 3
scalar_eight_s: dd 8.0, 2, 3, 4
scalar_eight_d: dq 8.0, 3
roots_s: dd 2.0, 3.0, 4.0, 5.0
squares_d: dq 4.0, 9.0
roots_d: dq 2.0, 3.0
add_single: dd 13.0, 2, 3, 4
add_double: dq 8.0
    dd 3, 4
add_double_zero: dq 8.0, 0
add_single_zero: dd 8.0, 0, 0, 0
initial_doubled: dd 2, 4, 6, 8
sum_with_memory: dd 7, 10, 13, 16
sum: dd 6, 8, 10, 12
squares_doubled: dd 8.0, 18.0, 32.0, 50.0
narrowed: dd 4.0, 9.0, 0, 0
aligned: dd 7, 8, 1, 2
ins_w: dd 1, 2, 3, 9
unpack_high: dd 3, 4, 7, 8
shuffle: dd 3, 4, 5, 6
shuffle_high: dd 1, 2, 7, 8
dot_product: dd 54.0, 54.0, 54.0, 54.0
packed_words: dw 1, 2, 3, 4, 5, 6, 7, 8
packed_bytes: db 1, 0, 2, 0, 3, 0, 4, 0, 1, 0, 2, 0, 3, 0, 4, 0
blended: dd 1, 2, 7, 4
chain: dd 14, 20, 26, 32
chain_other: dd 19, 26, 33, 40
reversed_sum: dd 16, 13, 10, 7
align 16
zero: times 16 db 0
aes_zero: times 16 db 0x63
letters: times 16 db 'a'

section .bss align=32
copy_result: resb 32
actual: resb 32
section .note.GNU-stack noalloc noexec nowrite progbits
