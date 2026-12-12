# Synthetic ABI only. The harness supplies a virtual handle in RDI.
# The imported stub takes RDI, R11 (destination), RAX (length) and
# moves the service result from R11 to RAX before returning.
.text
.global _start
.type fixture_read,@function

.macro read_checked count, expected
    mov $\count, %eax
    call *fixture_read@GOTPCREL(%rip)
    cmp $\expected, %rax
    jne .Lfailed
    cmp %r12, %rsp
    jne .Lfailed
.endm

.macro check_buffer odd, even
    movabs $\odd, %rcx
    movabs $\even, %rdx
    test $1, %r13
    cmovz %rdx, %rcx
    cmp %rcx, (%rsp)
    jne .Lfailed
.endm

_start:
    mov %rdi, %r13
    sub $16, %rsp
    mov %rsp, %r12
    movabs $0x5555555555555555, %rcx
    mov %rcx, (%rsp)

    sub $2, %rdi             # Previous session's handle on restart
    lea 1(%rsp), %r11
    read_checked 3, -9
    check_buffer 0x5555555555555555, 0x5555555555555555

    mov %r13, %rdi
    mov $0x60000fff, %r11d    # Last writable byte before an unmapped page
    read_checked 2, -14
    cmpb $0x55, 0x60000fff
    jne .Lfailed

    lea 1(%rsp), %r11
    read_checked 3, 3
    check_buffer 0x5555555543424155, 0x5555555558575655   # ABC or VWX

    lea 4(%rsp), %r11
    read_checked 4, 2
    check_buffer 0x5555454443424155, 0x55555a5958575655   # ABCDE or VWXYZ

    lea 6(%rsp), %r11
    read_checked 1, 0
    check_buffer 0x5555454443424155, 0x55555a5958575655
    cmp %r13, %rdi
    jne .Lfailed
    add $16, %rsp
    mov $42, %eax
    jmp .Ldone
.Lfailed:
    ud2
.org 512, 0x90
.Ldone:
    ret
