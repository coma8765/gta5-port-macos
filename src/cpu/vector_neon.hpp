#pragma once

#include <array>
#include <cstdint>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ps5::cpu::detail {
enum class VectorKind { load, store, float_lanes, scalar_fma, to_gpr, xor_bits, equal, add, maximum, shift_left, shift_right, variable_qword_shift, arithmetic_dword_shift, and_not,
                      broadcast, blend, from_gpr, insert, extract, shuffle, bit_and, subtract, unpack_low, unpack_high, sad_bytes, widen,
                      permute_qwords, minimum, pack_dwords, pack_words, shift_words, add_bytes,
                      blend_immediate, broadcast_lane, broadcast_qword, duplicate_float, extract_lane128,
                      insert_half, insert_word, mask_to_gpr, mix, pack_unsigned_bytes,
                      shuffle_pairs, unpack_low_qword, bit_or, greater_signed, shuffle_bytes,
                      minmax, multiply_low, horizontal_add, equal_words, extract_small, pack_unsigned_words, add_words, multiply_even,
                      equal_bytes, add_qwords, subtract_bytes, subtract_words, subtract_qwords, equal_qwords,
                      unpack_low_bytes, unpack_high_bytes, unpack_low_words, unpack_high_words };

#if defined(__aarch64__) && defined(__ARM_NEON)
inline bool packed_binary(VectorKind kind) {
    using enum VectorKind;
    switch (kind) {
    case unpack_low_bytes: case unpack_high_bytes: case unpack_low_words: case unpack_high_words:
    case unpack_low: case unpack_high: case sad_bytes:
    case xor_bits: case equal: case equal_bytes: case equal_qwords: case equal_words: case add: case minimum: case maximum:
    case add_bytes: case add_words: case add_qwords: case subtract_bytes: case subtract_words: case subtract_qwords:
    case shift_right: case shift_left: case subtract: case bit_and: case and_not:
        return true;
    default: return false;
    }
}

using Packed = std::array<uint32_t, 8>;

// Inputs are snapshots. The caller zero-initializes the unused upper YMM half.
// Dispatch once for both 128-bit halves, using only non-saturating integer
// operations so neither FPSR.QC nor floating-point exception flags change.
inline bool packed_neon(VectorKind kind, Packed& dst, const Packed& left, const Packed& right, bool wide) {
    using enum VectorKind;
    auto apply = [&](auto operation) {
        for (unsigned i = 0; i < (wide ? 8u : 4u); i += 4)
            vst1q_u32(dst.data() + i, operation(vld1q_u32(left.data() + i), vld1q_u32(right.data() + i)));
        return true;
    };
    // USHL interprets only the low signed byte. Clamp the full unsigned
    // count first so every overshift (even 0x100) yields zero.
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
    case minimum:    return apply([](auto a, auto b) { return vminq_u32(a, b); });
    case maximum:    return apply([](auto a, auto b) { return vmaxq_u32(a, b); });
    case shift_right: return apply([&](auto a, auto b) { return vshlq_u32(a, vnegq_s32(counts(b))); });
    case shift_left: return apply([&](auto a, auto b) { return vshlq_u32(a, counts(b)); });
    case subtract:   return apply([](auto a, auto b) { return vsubq_u32(a, b); });
    case bit_and:    return apply([](auto a, auto b) { return vandq_u32(a, b); });
    case and_not:    return apply([](auto a, auto b) { return vbicq_u32(b, a); });
    default: return false;
    }
}
#endif
}
