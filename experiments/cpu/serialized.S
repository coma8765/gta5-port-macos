// Synthetic guest routines extracted from .text. Offsets shared with serialized.cpp.
.text
    movl %fs:0, %eax
    pushq %rax
    movd %eax, %xmm0
    cmpl $101, %eax
    jne 1f
    movl $12345, 4(%rdi)
    movl $1, 8(%rdi)
    jmp 2f
1:
    cmpl $1, 8(%rdi)
    jne 1b
    movl 4(%rdi), %eax
    movl %eax, 12(%rdi)
2:
    movl $100000, %ecx
3:
    lock incl (%rdi)
    decl %ecx
    jnz 3b
    popq %rax
    cmpl %fs:0, %eax
    jne 4f
    movd %xmm0, %edx
    cmpl %edx, %eax
    jne 4f
    int3
4:
    ud2

.org 128
// Re-enter the Step 1 tick, using an INT3 boundary for every service call.
5:
    movq %fs:0, %rdi
    movl %fs:8, %esi
    leaq 6f(%rip), %rdx
    call 7f
    int3
    jmp 5b
6:
    int3
    movl %r11d, %eax
    ret
7:
#define SERIALIZED_TICK
#include "tick.S"
