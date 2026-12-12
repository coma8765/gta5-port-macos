// One RX page and read-only 2x2 textures. The harness supplies FS for B.
.text
#if defined(DRAW_A) || defined(DRAW_M)
.set high, 1
.set fence, 7
#else
.set high, 2
.set fence, 8
#endif
.set base, (high << 32) + 0x1000
.global _start
_start:
#ifdef DRAW_M
    // Each immutable record contains 18 command words and 6 shader words.
    lea commands(%rip), %rsi
    mov $7, %edx
next_frame:
    mov %rsi, %rdi
    lea 72(%rsi), %rax
    mov 16(%rsi), %r11 // texture address from the register packet
#else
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
#endif
    jmp submit
failed:
    ud2

.org 64
submit:
    int3
    // The scheduler returns the completed fence. Only flip that frame.
#ifdef DRAW_M
    cmp %rdx, %r11
    jne failed
    mov %edx, %edi
#else
    cmp expected_fence(%rip), %r11
    jne failed
    mov flip_fence(%rip), %edi
#endif
    jmp flip
.org 96
flip:
    int3
#ifdef DRAW_M
    add $96, %rsi
    inc %edx
    cmp $9, %edx
    jbe next_frame
#endif
    ud2

.org 128
tls: .long 4
value: .long 9
pointer: .quad base + (value - _start)
command_address: .quad base + (commands - _start)
shader_address: .quad base + (commands - _start) + 72
texture_address: .quad base + (texture - _start)
flip_fence: .long fence
expected_fence: .quad fence

.macro frame address, signal, gain, sample
    .long 0xc0057600, 0, 0xff3c2814, 1, \address, high, 1
    .long 0xc0012d00, 3, 2
    .long 0xc0064900, \signal, 0, 0, 0, 0, 0, 0
    .long 0x7e0002ff
    .float \gain
    .long \sample // Synthetic fragment sample
    .long 0x01030000, 0x01030100, 0x01030001 // Synthetic vertex exports
.endm

.org 256
commands:
#ifdef DRAW_B
    frame 0x2000, fence, 0.5, 0x020f0100
#else
    frame 0x2000, fence, 1.0, 0x020f0100
#endif
#ifdef DRAW_M
    frame 0x2000, 8, 1.0, 0x030f0100
    frame 0x2010, 9, 1.0, 0x040f0100
#endif

.macro texels red, green
    .byte \red, \green, 60, 128
    .byte 20, 240, 60, 128, 20, 40, 220, 128, 255, 255, 255, 255
.endm

.org 4096
texture:
#ifndef DRAW_B
    texels 220, 40
#endif
#ifndef DRAW_A
    texels 100, 200
#endif
