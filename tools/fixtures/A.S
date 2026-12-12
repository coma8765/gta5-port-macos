.text
.global _start
_start:
    mov $40, %eax
    add $2, %eax
    int3
    ret
