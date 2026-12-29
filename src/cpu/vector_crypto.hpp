#pragma once
#include <cstdint>
#if defined(__aarch64__) && defined(__ARM_FEATURE_AES)
#include <arm_neon.h>
#endif

namespace ps5::cpu::vex128 {
// Map and opcode distinguish the two DF instructions. The guest uses
// split AVX banks and the pinned checked CPU's leaf 1 family bits.
enum class Op : unsigned {
    aesimc = 0x2db, aesenc = 0x2dc, aesenclast = 0x2dd, aesdec = 0x2de,
    aesdeclast = 0x2df, aeskeygenassist = 0x3df, pclmulqdq = 0x344,
};
constexpr uint32_t aes = 1u << 25, pclmul = 1u << 1;
struct Features {
    bool avx;
    uint32_t leaf1_ecx;
    constexpr bool supports(Op op) const {
        return avx && (leaf1_ecx & (op == Op::pclmulqdq ? pclmul : aes));
    }
};
inline constexpr Features guest{true, aes | pclmul};

#if defined(__aarch64__) && defined(__ARM_FEATURE_AES)
inline constexpr bool available = true;
inline uint8x16_t apply(Op op, uint8x16_t a, uint8x16_t b, unsigned imm) {
    if (op == Op::aesimc) return vaesimcq_u8(b);
    if (op == Op::pclmulqdq) {
        const auto x = vreinterpretq_u64_u8(a), y = vreinterpretq_u64_u8(b);
        return vreinterpretq_u8_p128(vmull_p64(x[imm & 1], y[(imm >> 4) & 1]));
    }
    const auto zero = vdupq_n_u8(0);
    if (op == Op::aeskeygenassist) {
        // Undo AESE's row shift while selecting words 1 and 3 and their
        // byte rotations. Only the rotated words receive the immediate.
        constexpr uint8x16_t indices{4,1,14,11, 1,14,11,4, 12,9,6,3, 9,6,3,12};
        const auto words = vqtbl1q_u8(vaeseq_u8(b, zero), indices);
        return veorq_u8(words, vreinterpretq_u8_u32(uint32x4_t{0,imm,0,imm}));
    }
    // x86 applies the XOR after the optional column transformation.
    const bool encrypt = op == Op::aesenc || op == Op::aesenclast;
    auto result = encrypt ? vaeseq_u8(a, zero) : vaesdq_u8(a, zero);
    if (op == Op::aesenc) result = vaesmcq_u8(result);
    if (op == Op::aesdec) result = vaesimcq_u8(result);
    return veorq_u8(result, b);
}
#else
inline constexpr bool available = false;
#endif
}
