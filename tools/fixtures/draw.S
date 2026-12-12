// One RX page and one read-only 2x2 texture. The harness supplies FS for B.
.text
#ifdef DRAW_A
.set high, 1
.set fence, 7
#else
.set high, 2
.set fence, 8
#endif
.set base, (high << 32) + 0x1000
.global _start
_start:
#ifdef DRAW_A
    mov $40, %eax
    add $2, %eax
    cmp $42, %eax
#else
    mov %fs:0, %eax
    mov pointer(%rip), %rcx
    add (%rcx), %eax
    cmp $13, %eax
#endif
    jne failed
    mov command_address(%rip), %rdi
    mov shader_address(%rip), %rax
    mov texture_address(%rip), %r11
    jmp submit
failed:
    ud2

.org 64
submit:
    int3
    // The scheduler returns the completed fence. Only flip that frame.
    cmp expected_fence(%rip), %r11
    jne failed
    mov flip_fence(%rip), %edi
    jmp flip
.org 96
flip:
    int3
    ud2

.org 128
tls: .long 4
value: .long 9
pointer: .quad base + (value - _start)
command_address: .quad base + (commands - _start)
shader_address: .quad base + (shader - _start)
texture_address: .quad base + (texture - _start)
flip_fence: .long fence
expected_fence: .quad fence

.org 256
commands:
    .long 0xc0057600, 0, 0xff3c2814, 1, 0x2000, high, 1
    .long 0xc0012d00, 3, 2
    .long 0xc0064900, fence, 0, 0, 0, 0, 0, 0
shader:
    .long 0x7e0002ff
#ifdef DRAW_A
    .float 1.0
#else
    .float 0.5
#endif

    .long 0x020f0100 // Synthetic fragment sample
    .long 0x01030000, 0x01030100, 0x01030001 // Synthetic vertex exports

.org 4096
texture:
#ifdef DRAW_A
    .byte 220, 40, 60, 128
#else
    .byte 100, 200, 60, 128
#endif
    .byte 20, 240, 60, 128, 20, 40, 220, 128, 255, 255, 255, 255
