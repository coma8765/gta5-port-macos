#pragma once

#include <array>
#include <cstdint>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ps5::cpu::detail {
enum class VectorKind { load, store, float_lanes, scalar_fma, to_gpr, xor_bits, equal, add, maximum, shift_left, shift_right, variable_qword_shift, arithmetic_dword_shift, and_not,
                      broadcast, blend, from_gpr, insert, extract, shuffle, bit_and, subtract, unpack_low, unpack_high, sad_bytes, widen,
                      permute_qwords, minimum, pack_dwords, pack_words, shift_words, shared_word_shift, word_product, add_bytes,
                      blend_immediate, broadcast_lane, broadcast_qword, duplicate_float, extract_lane128,
                      insert_half, insert_word, mask_to_gpr, mix, pack_unsigned_bytes,
                      shuffle_pairs, unpack_qword, bit_or, greater_signed, shuffle_bytes,
                      minmax, multiply_low, horizontal_add, equal_words, extract_small, pack_unsigned_words, add_words, multiply_even,
                      equal_bytes, add_qwords, subtract_bytes, subtract_words, subtract_qwords, equal_qwords,
                      unpack_low_bytes, unpack_high_bytes, unpack_low_words, unpack_high_words };

#if defined(__aarch64__) && defined(__ARM_NEON)
inline constexpr bool packed_binary(VectorKind kind) {
    using enum VectorKind;
    switch (kind) {
    case unpack_low_bytes: case unpack_high_bytes: case unpack_low_words: case unpack_high_words:
    case unpack_low: case unpack_high: case sad_bytes: case multiply_low: case horizontal_add:
    case xor_bits: case equal: case equal_bytes: case equal_qwords: case equal_words: case add: case minimum: case maximum:
    case add_bytes: case add_words: case add_qwords: case subtract_bytes: case subtract_words: case subtract_qwords:
    case shift_right: case shift_left: case arithmetic_dword_shift:
    case subtract: case bit_and: case bit_or: case and_not:
        return true;
    default: return false;
    }
}

using Packed = std::array<uint32_t, 8>;

#if defined(__APPLE__)
// FADDP has the same per-128-bit layout as VHADDPS. Only add finite,
// normal-or-zero inputs under masked nearest-even controls. Leave NaN
// payload selection, denormal operands and DAZ to the scalar path.
inline bool horizontal_ps_neon(const Packed& left, const Packed& right, Packed& out,
                               uint32_t& mxcsr, bool wide, bool scoped) {
    if ((mxcsr & ~(scoped ? 0x807fu : 63u)) != 0x1f80) return false;
    uint64_t fpcr;
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (fpcr) return false;
    auto invalid = [](uint32x4_t bits) {
        auto magnitude = vandq_u32(bits, vdupq_n_u32(0x7fffffffu));
        // Unsigned subtraction wraps zero and subnormals above infinity.
        return vandq_u32(vcgtq_u32(magnitude, vdupq_n_u32(0)),
                         vcgeq_u32(vsubq_u32(magnitude, vdupq_n_u32(0x00800000u)), vdupq_n_u32(0x7f000000u)));
    };
    uint32_t status = mxcsr;
    for (unsigned i = 0; i < (wide ? 8u : 4u); i += 4) {
        const auto a = vld1q_u32(left.data() + i), b = vld1q_u32(right.data() + i);
        if (vmaxvq_u32(vorrq_u32(invalid(a), invalid(b)))) return false;
        uint64_t saved, flags;
        uint32x4_t sum;
        asm volatile("mrs %0, fpsr\n\t"
                     "msr fpsr, xzr\n\t"
                     "faddp %2.4s, %3.4s, %4.4s\n\t"
                     "mrs %1, fpsr\n\t"
                     "msr fpsr, %0"
                     : "=&r"(saved), "=r"(flags), "=w"(sum)
                     : "w"(a), "w"(b) : "memory");
        if (flags & 4u) status |= 8u;
        if (flags & 16u) status |= 32u;
        // Any subnormal sum is exact (both inputs are multiples of 2^-149).
        // FTZ flushes these to signed zero and sets underflow plus inexact.
        if (mxcsr & 0x8000u) {
            const auto magnitude = vandq_u32(sum, vdupq_n_u32(0x7fffffffu));
            const auto tiny = vcltq_u32(vsubq_u32(magnitude, vdupq_n_u32(1)), vdupq_n_u32(0x007fffffu));
            if (vmaxvq_u32(tiny)) status |= 0x30u;
            sum = vbicq_u32(sum, vshrq_n_u32(tiny, 1));
        }
        vst1q_u32(out.data() + i, sum);
    }
    mxcsr = status;
    return true;
}
#endif

// Select one non-saturating kernel for both halves. The static compiler
// supplies a constant kind and maps the same operation over split banks.
inline bool apply_packed_neon(VectorKind kind, auto apply) {
    using enum VectorKind;
    // USHL and SSHL inspect only the low signed byte. Clamp the full
    // unsigned count first so even 0x100 yields zero or the sign fill.
    auto counts = [](uint32x4_t b) {
        return vreinterpretq_s32_u32(vminq_u32(b, vdupq_n_u32(32)));
    };
    switch (kind) {
    case unpack_low_bytes: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u8(vzip1q_u8(vreinterpretq_u8_u32(a), vreinterpretq_u8_u32(b)));
    });
    case unpack_high_bytes: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u8(vzip2q_u8(vreinterpretq_u8_u32(a), vreinterpretq_u8_u32(b)));
    });
    case unpack_low_words: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u16(vzip1q_u16(vreinterpretq_u16_u32(a), vreinterpretq_u16_u32(b)));
    });
    case unpack_high_words: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u16(vzip2q_u16(vreinterpretq_u16_u32(a), vreinterpretq_u16_u32(b)));
    });
    case unpack_low: return apply([](auto a, auto b) { return vzip1q_u32(a, b); });
    case unpack_high: return apply([](auto a, auto b) { return vzip2q_u32(a, b); });
    case sad_bytes: return apply([](auto a, auto b) {
        const auto diff = vabdq_u8(vreinterpretq_u8_u32(a), vreinterpretq_u8_u32(b));
        return vreinterpretq_u32_u64(vpaddlq_u32(vpaddlq_u16(vpaddlq_u8(diff))));
    });
    case xor_bits:   return apply([](auto a, auto b) { return veorq_u32(a, b); });
    case equal:      return apply([](auto a, auto b) { return vceqq_u32(a, b); });
    case equal_qwords: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u64(vceqq_u64(vreinterpretq_u64_u32(a), vreinterpretq_u64_u32(b)));
    });
    case equal_words: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u16(vceqq_u16(vreinterpretq_u16_u32(a), vreinterpretq_u16_u32(b)));
    });
    case equal_bytes: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u8(vceqq_u8(vreinterpretq_u8_u32(a), vreinterpretq_u8_u32(b)));
    });
    case add_bytes: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u8(vaddq_u8(vreinterpretq_u8_u32(a), vreinterpretq_u8_u32(b)));
    });
    case add_words: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u16(vaddq_u16(vreinterpretq_u16_u32(a), vreinterpretq_u16_u32(b)));
    });
    case add_qwords: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u64(vaddq_u64(vreinterpretq_u64_u32(a), vreinterpretq_u64_u32(b)));
    });
    case subtract_bytes: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u8(vsubq_u8(vreinterpretq_u8_u32(a), vreinterpretq_u8_u32(b)));
    });
    case subtract_words: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u16(vsubq_u16(vreinterpretq_u16_u32(a), vreinterpretq_u16_u32(b)));
    });
    case subtract_qwords: return apply([](auto a, auto b) {
        return vreinterpretq_u32_u64(vsubq_u64(vreinterpretq_u64_u32(a), vreinterpretq_u64_u32(b)));
    });
    case add:        return apply([](auto a, auto b) { return vaddq_u32(a, b); });
    case multiply_low: return apply([](auto a, auto b) { return vmulq_u32(a, b); });
    case horizontal_add: return apply([](auto a, auto b) { return vpaddq_u32(a, b); });
    case minimum:    return apply([](auto a, auto b) { return vminq_u32(a, b); });
    case maximum:    return apply([](auto a, auto b) { return vmaxq_u32(a, b); });
    case shift_right: return apply([&](auto a, auto b) { return vshlq_u32(a, vnegq_s32(counts(b))); });
    case shift_left: return apply([&](auto a, auto b) { return vshlq_u32(a, counts(b)); });
    case arithmetic_dword_shift: return apply([&](auto a, auto b) {
        return vreinterpretq_u32_s32(vshlq_s32(vreinterpretq_s32_u32(a), vnegq_s32(counts(b))));
    });
    case subtract:   return apply([](auto a, auto b) { return vsubq_u32(a, b); });
    case bit_and:    return apply([](auto a, auto b) { return vandq_u32(a, b); });
    case bit_or:     return apply([](auto a, auto b) { return vorrq_u32(a, b); });
    case and_not:    return apply([](auto a, auto b) { return vbicq_u32(b, a); });
    default: return false;
    }
}

// Inputs are snapshots. The caller zero-initializes the unused upper YMM half.
inline bool packed_neon(VectorKind kind, Packed& dst, const Packed& left, const Packed& right, bool wide) {
    return apply_packed_neon(kind, [&](auto operation) {
        for (unsigned i = 0; i < (wide ? 8u : 4u); i += 4)
            vst1q_u32(dst.data() + i, operation(vld1q_u32(left.data() + i), vld1q_u32(right.data() + i)));
        return true;
    });
}
#endif
}
