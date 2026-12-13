// Synthetic video guest. Register two linear RGBA8 pages and draw three
// launch stages, repainting slot zero only after its fence has completed.
.text
.global _start
_start:
.set _start_local_page, . + 4096
    mov $255, %edi
    xor %esi, %esi
    xor %edx, %edx
    xor %ecx, %ecx
    jmp open
failed:
    ud2

.org 64
open:
    int3
    mov %r11, %r12
    xor %esi, %esi
    lea _start_local_page(%rip), %rdx
    jmp prepare_slot

.org 96
register_slot:
    int3
    test %r11, %r11
    jne failed
    test %esi, %esi
    jne start_frames
    mov $1, %esi
    add $4096, %rdx
    jmp prepare_slot

.org 128
flip:
    int3
    cmp %r13, %r11
    jne failed
    inc %r13
    cmp $10, %r13
    jb next_frame
    jmp done

.org 160
done:
    int3
    ud2

prepare_slot:
    mov %r12, %rdi
    mov $32, %ecx
    mov $32, %eax
    mov $1, %r11d
    jmp register_slot

start_frames:
    mov $7, %r13d
    lea scenes(%rip), %rbx
    lea palette(%rip), %r8
next_frame:
    // Alternate pages according to the low bit of the zero-based frame.
    mov %r13d, %esi
    sub $7, %esi
    and $1, %esi
    mov %esi, %edi
    shl $12, %edi
    lea _start_local_page(%rip), %rdx
    add %rdx, %rdi

    // Expand each palette index into a 2x2 block in guest memory.
    mov $16, %edx
row:
    mov $16, %ecx
pixel:
    movzbl (%rbx), %eax
    mov -384(%r8,%rax,8), %rax // ASCII '0' = 48
    mov %rax, (%rdi)
    mov %rax, 128(%rdi)
    inc %rbx
    add $8, %rdi
    dec %ecx
    jne pixel
    add $128, %rdi
    dec %edx
    jne row
    mov %r12, %rdi
    mov %r13, %rdx
    jmp flip

// Each little-endian word is an opaque pair of identical pixels.
.p2align 3
palette:
    .quad 0xff381719ff381719 // 0 midnight
    .quad 0xfff2fafffff2faff // 1 ivory
    .quad 0xff6850ffff6850ff // 2 coral
    .quad 0xffede132ffede132 // 3 aqua
    .quad 0xff45d6ffff45d6ff // 4 gold
    .quad 0xffba574fffba574f // 5 violet

.macro rocket
    .ascii "0000000220000000"
    .ascii "0000002222000000"
    .ascii "0000001111000000"
    .ascii "0000011331100000"
    .ascii "0000011331100000"
    .ascii "0000211111120000"
    .ascii "0002211111122000"
    .ascii "0002205555022000"
    .ascii "0000002442000000"
    .ascii "0000000440000000"
.endm

scenes:
    .ascii "0000000000000000"
    .ascii "0004000000000000"
    .ascii "0041400000000500"
    .ascii "0004000000000000"
    .ascii "0000000000000000"
    rocket
    .ascii "5555550000555555"

    .ascii "0000000000000000"
    .ascii "0000000000004000"
    .ascii "0000050000041400"
    rocket
    .ascii "0000000220000000"
    .ascii "0500000000000050"
    .ascii "5550000000000555"

    .ascii "0000000000000000"
    rocket
    .ascii "0004000220000000"
    .ascii "0041400000000500"
    .ascii "0004000000000000"
    .ascii "0000000000000000"
    .ascii "0000000000000000"
