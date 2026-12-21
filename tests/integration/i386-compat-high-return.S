.equ SYS_mmap, 9
.equ SYS_exit, 60
.equ PROT_RWX, 7
.equ MAP_PRIVATE, 2
.equ MAP_FIXED_NOREPLACE, 0x100000
.equ MAP_ANONYMOUS, 0x20
.equ MAP_32BIT, 0x40
.equ HIGH_PAGE, 0xf0000000

.section .text
.global _start
.type _start, @function
_start:
    /* Reserve a stack below 4 GiB for the 32-bit compatibility segment. */
    movl $SYS_mmap, %eax
    xorl %edi, %edi
    movl $0x2000, %esi
    movl $PROT_RWX, %edx
    movl $(MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT), %r10d
    movq $-1, %r8
    xorl %r9d, %r9d
    syscall
    testq %rax, %rax
    js fail_stack
    movq %rax, %r12

    /* Map executable memory above 2 GiB without replacing an existing map. */
    movl $SYS_mmap, %eax
    movq $HIGH_PAGE, %rdi
    movl $0x1000, %esi
    movl $PROT_RWX, %edx
    movl $(MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE), %r10d
    movq $-1, %r8
    xorl %r9d, %r9d
    syscall
    movq $HIGH_PAGE, %rcx
    cmpq %rcx, %rax
    jne fail_high

    leaq exit32(%rip), %rsi
    movq $HIGH_PAGE, %rdi
    movl $12, %ecx
    cld
    rep movsb

    movq %r12, %rsp
    addq $0x1800, %rsp
    subq $8, %rsp
    movl $compat_entry, (%rsp)
    movl $0x23, 4(%rsp)
    .byte 0xcb /* lret: enter the 32-bit compatibility code segment */

fail_stack:
    movl $SYS_exit, %eax
    movl $10, %edi
    syscall
fail_high:
    movl $SYS_exit, %eax
    movl $11, %edi
    syscall

.code32
compat_entry:
    pushl $HIGH_PAGE
    ret

.section .rodata
exit32:
    .byte 0xb8, 1, 0, 0, 0 /* mov eax, 1 (exit) */
    .byte 0xbb, 0, 0, 0, 0  /* mov ebx, 0 */
    .byte 0xcd, 0x80        /* int 0x80 */
