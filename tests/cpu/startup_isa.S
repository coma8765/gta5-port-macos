// Synthetic probes. No guest executable or captured instructions required.
// Each vector slot is 64 bytes. Reuse the same guest context with new seeds.
.text
.intel_syntax noprefix
.macro test op:vararg
.p2align 6
1:
    vmovdqu ymm0, [rdi]
    vmovups ymm1, [rdi + 32]
    vmovdqu ymm2, [rdi + 64]
    \op
    vmovdqu [rdi + 96], ymm0
    int3
    jmp 1b
.endm
test vpmovsxbq ymm0, xmm0
test vpmovzxwq ymm0, xmm0
test vpmaskmovd ymm0, ymm2, [rsi]
test vpmaskmovd [rsi], ymm2, ymm0
test vpsignb ymm0, ymm0, ymm1
test vpermq ymm0, ymm0, 0x39
test vpmuludq ymm0, ymm0, ymm1
test vpcmpgtq ymm0, ymm0, ymm1
test vpackssdw ymm0, ymm0, ymm1
test vblendvps ymm0, ymm0, ymm1, ymm2
test vpbroadcastq ymm0, xmm0
test vpaddq ymm0, ymm0, ymm1
test vextracti128 xmm0, ymm0, 1
test vpsllvd ymm0, ymm0, ymm2
test vpmovzxwd ymm0, xmm0
test vpsllq ymm0, ymm0, 37
test vpslld ymm0, ymm0, 13
test vpxor ymm0, ymm0, ymm1
test vpor ymm0, ymm0, ymm1
test vpshufd ymm0, ymm0, 0x1b
test vpcmpeqd ymm0, ymm0, ymm1
test vpbroadcastb ymm0, xmm0
test vpbroadcastd ymm0, xmm0
test vpcmpeqb ymm0, ymm0, ymm1
test vpunpckldq ymm0, ymm0, ymm1
test vpmovsxbq xmm0, [rsi]
test vpmovzxwq xmm0, [rsi]
test vpmaskmovd xmm0, xmm2, [rsi]
test vpmaskmovd [rsi], xmm2, xmm0
test vpsignb xmm0, xmm0, xmm1
test vpmovsxbq ymm0, [rsi]
test vpmovzxwq ymm0, [rsi]
test vextractf128 xmm0, ymm0, 1
test vshufps ymm0, ymm0, ymm1, 0x1b
test vxorps ymm0, ymm0, ymm1
test vorps ymm0, ymm0, ymm1
test vpinsrd xmm0, xmm0, edx, 2
test vmovdqa ymm0, [rdi + 32]
test vsubpd xmm0, xmm0, xmm1
test vhaddpd xmm0, xmm0, xmm1
test vdivsd xmm0, xmm0, xmm1
test vdivss xmm0, xmm0, xmm1
test vaddss xmm0, xmm0, xmm1
test vmulss xmm0, xmm0, xmm1
test vmovss xmm0, xmm0, xmm1
test vmovsd xmm0, xmm0, xmm1
test vcvtsi2ss xmm0, xmm0, edx

// Carry flags and control values back through a scalar register.
.macro capture op:vararg
    \op
    pushfq
    pop rax
    vmovq xmm0, rax
.endm
.macro to_bits op:vararg
    \op
    vmovd xmm0, eax
.endm
.macro mxcsr_roundtrip
    vldmxcsr [rdi]
    vstmxcsr [rdi + 128]
.endm
test capture vptest ymm0, ymm1
test to_bits vpmovmskb eax, ymm0
test to_bits vmovmskps eax, ymm0
test to_bits vpextrb eax, xmm0, 7
test mxcsr_roundtrip

// All workers sample the same old value before trying to claim an update.
// One succeeds, the rest see the winner's data and a clear ZF. Trap before
// consuming flags to force the scheduler to preserve them across switches.
.org 4096
1:
    mov rax, [rdi]
    lea rbx, [rax + 1]
    int3
    lock cmpxchg [rdi], rbx
    int3
    setz r8b
    int3
    jmp 1b

.org 4224
1:
    mov rax, [rdi]
    mov rdx, [rdi + 8]
    lea rbx, [rax + 1]
    lea rcx, [rdx - 1]
    int3
    lock cmpxchg16b [rdi]
    int3
    setz r8b
    int3
    jmp 1b

.org 4352
1:
    mov eax, 1
    lock xadd [rdi], rax
    int3
    lock add qword ptr [rdi], 7
    int3
    lock dec qword ptr [rdi]
    int3
    jmp 1b
