.text
.global _start
_start:
    mov %fs:0, %eax
    mov pointer(%rip), %rcx
    add (%rcx), %eax
    int3
    ret
.data
pointer: .quad value
value: .long 9
.section .tdata,"awT",@progbits
.long 4
