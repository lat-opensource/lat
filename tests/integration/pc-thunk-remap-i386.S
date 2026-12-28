/* First call learns mov (%esp), %eax; ret. A sibling replaces its mapping
 * before the parent translates a different call site at the same target. */
.equ target, 0x20000000
.equ CLONE_THREAD_FLAGS, 0x50f00
.equ MAP_PRIVATE_FIXED, 0x12
.equ PROT_READ_EXEC, 5

.text
.global _start
_start:
    mov 8(%esp), %ebx
    call map_file
    call target
returned:
    cmp $returned, %eax
    jne fail_first

    mov 12(%esp), %eax
    mov %eax, replacement
    mov $120, %eax             /* clone */
    mov $CLONE_THREAD_FLAGS, %ebx
    mov $stack_end, %ecx
    xor %edx, %edx
    xor %esi, %esi
    xor %edi, %edi
    int $0x80
    test %eax, %eax
    js fail_clone
    jz child

wait_for_remap:
    mov $158, %eax             /* sched_yield */
    int $0x80
    cmpl $0, ready
    je wait_for_remap
    mov $20, %eax              /* getpid ends this translation block */
    int $0x80
    call target
    cmp $42, %eax
    jne fail_second
    xor %ebx, %ebx
    jmp finish

child:
    mov replacement, %ebx
    call map_file
    movl $1, ready
    mov $1, %eax               /* exit */
    xor %ebx, %ebx
    int $0x80

map_file:
    mov $5, %eax               /* open */
    xor %ecx, %ecx
    int $0x80
    cmp $3, %eax
    jl fail_map
    mov %eax, %edi
    mov $192, %eax             /* mmap2 */
    mov $target, %ebx
    mov $16384, %ecx
    mov $PROT_READ_EXEC, %edx
    mov $MAP_PRIVATE_FIXED, %esi
    xor %ebp, %ebp
    int $0x80
    cmp $target, %eax
    jne fail_map
    ret

fail_map:
    mov $10, %ebx
    jmp finish
fail_clone:
    mov $11, %ebx
    jmp finish
fail_first:
    mov $12, %ebx
    jmp finish
fail_second:
    mov $13, %ebx
finish:
    mov $252, %eax             /* exit_group */
    int $0x80

.bss
.balign 16
replacement: .long 0
ready: .long 0
.balign 16
.skip 65536
stack_end:
