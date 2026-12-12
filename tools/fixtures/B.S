.text
.global _start
_start:
    mov %fs:0, %eax
    mov pointer(%rip), %rcx
    add (%rcx), %eax
    int3
    call *%r11             # synthetic dispatcher supplies the resolved service address
    mov %eax, %edi          # record the value seen by the caller
    ret
.data
pointer: .quad value
value: .long 9
.section .tdata,"awT",@progbits
.long 4
