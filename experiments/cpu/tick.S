// System V: state in RDI, operation in ESI, callback in RDX.
// Keep this whole section position independent and free of external references.
.text
.globl _tick
_tick:
    cmpl $1, %esi
    je Ltls
    cmpl $2, %esi
    je Lfault
    cmpl $3, %esi
    je Lspin
    cmpl $4, %esi
    je Lproducer
    cmpl $5, %esi
    je Lconsumer
    cmpl $6, %esi
    je Lservices

    movq %rsp, %rax
    andl $15, %eax
    movl %eax, 0(%rdi)
#ifdef SERIALIZED_TICK
    movl %fs:12, %eax
    movl %fs:16, %ecx
#else
    movl $0x51a7, %eax
    movl $100000, %ecx
#endif
Lscalar:
    imull $1664525, %eax
    addl $1013904223, %eax
    testl $0x8000, %eax
    jz Lnext
    addl $17, %eax
Lnext:
    decl %ecx
    jnz Lscalar
    movl %eax, 4(%rdi)

    movdqu 8(%rdi), %xmm1
    pxor %xmm0, %xmm0
#ifdef SERIALIZED_TICK
    movl %fs:20, %ecx
#else
    movl $16384, %ecx
#endif
Lvector:
    paddd %xmm1, %xmm0
    decl %ecx
    jnz Lvector
    movdqu %xmm0, 24(%rdi)

    movl $4096, %ecx
Lcopy_data:
    movdqu (%rdi,%rcx), %xmm0
    movdqu %xmm0, 524288(%rdi,%rcx)
    addl $16, %ecx
#ifdef SERIALIZED_TICK
    cmpl %fs:24, %ecx
#else
    cmpl $528384, %ecx
#endif
    jne Lcopy_data
Lservices:
    pushq %rbx
    pushq %r12
    pushq %r13
    movq %rdx, %rbx
#ifdef SERIALIZED_TICK
    movl %fs:28, %r12d
#else
    movl $64, %r12d
#endif
    xorl %r13d, %r13d
Lcallback:
    movl %r13d, %edi
    callq *%rbx
    movl %eax, %r13d
    decl %r12d
    jnz Lcallback
    popq %r13
    popq %r12
    popq %rbx
    retq

Ltls:
    // The emulator sets FS_BASE directly. The worker tries FSGSBASE
    // in a disposable process and restores the thread's original base.
    testq %rdx, %rdx
    jz Lemulated
    rdfsbase %rcx
    wrfsbase %rdi
    movl %fs:40, %eax
    wrfsbase %rcx
    retq
Lemulated:
    movl %fs:40, %eax
    retq
Lfault:
    xorl %eax, %eax
    movl (%rax), %eax
    retq
Lspin:
    jmp Lspin
Lproducer:
    movl $12345, 44(%rdi)
    movl $1, 48(%rdi)
    jmp Latomic
Lconsumer:
    cmpl $1, 48(%rdi)
    jne Lconsumer
    movl 44(%rdi), %eax
    movl %eax, 52(%rdi)
Latomic:
    movl $100000, %ecx
Lincrement:
    lock incl 56(%rdi)
    decl %ecx
    jnz Lincrement
    xorl %eax, %eax
    retq
.globl _tick_end
_tick_end:
