#pragma once
#include "arm_fp.hpp"
#include "vector_neon.hpp"
#include <algorithm>

#if defined(__aarch64__)
namespace ps5::cpu::arm_native::fp {
// The two bank results are function arguments, so both are evaluated before
// a destination (possibly an input, count or mask register) is published.
template<bool Wide>
inline void map_halves(auto& m, unsigned d, auto operation) {
    if constexpr (Wide) put_ymm(m, d, operation(m.xmm, 0), operation(m.high, 1));
    else put_xmm(m, d, operation(m.xmm, 0));
}

inline uint8x16_t bank_operand(const uint8_t* bank, unsigned, unsigned reg) {
    return vld1q_u8(bank + 16*reg);
}
inline uint8x16_t bank_operand(const uint8_t*, unsigned high, const uint8_t* p) {
    return vld1q_u8(p + 16*high);
}

template<bool Wide>
inline void packed_binary(auto& m, unsigned d, unsigned l, auto r, auto operation) {
    map_halves<Wide>(m, d, [&](const uint8_t* bank, unsigned high) {
        return operation(vld1q_u8(bank + 16*l), bank_operand(bank, high, r));
    });
}

template<bool Wide, detail::VectorKind Kind>
inline void neon_binary(auto& m, unsigned d, unsigned l, auto r) {
    static_assert(detail::packed_binary(Kind));
    detail::apply_packed_neon(Kind, [&](auto op) {
        packed_binary<Wide>(m, d, l, r, [&](uint8x16_t a, uint8x16_t b) {
            return vreinterpretq_u8_u32(op(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b)));
        });
        return true;
    });
}

// Clamp before narrowing. NEON shifts only inspect the low signed byte.
// Positive shifts go left, negative shifts go right. SSHL sign-fills even
// at the lane width. Constant counts fold to immediate shifts.
enum class Shift { left, right, arithmetic };
template<bool Wide, unsigned Bits, Shift Direction>
inline void packed_shift(auto& m, unsigned d, unsigned s, uint64_t count) {
    const int n = int(std::min<uint64_t>(Bits, count)) * (Direction == Shift::left ? 1 : -1);
    map_halves<Wide>(m, d, [&](const uint8_t* bank, unsigned) {
        const auto a = vld1q_u8(bank + 16*s);
        if constexpr (Bits == 32) {
            if constexpr (Direction == Shift::arithmetic)
                return vreinterpretq_u8_s32(vshlq_s32(vreinterpretq_s32_u8(a), vdupq_n_s32(n)));
            else return vreinterpretq_u8_u32(vshlq_u32(vreinterpretq_u32_u8(a), vdupq_n_s32(n)));
        } else {
            static_assert(Bits == 16);
            if constexpr (Direction == Shift::arithmetic)
                return vreinterpretq_u8_s16(vshlq_s16(vreinterpretq_s16_u8(a), vdupq_n_s16(n)));
            else return vreinterpretq_u8_u16(vshlq_u16(vreinterpretq_u16_u8(a), vdupq_n_s16(n)));
        }
    });
}

template<bool Wide, bool Left, unsigned Count>
inline void byte_shift(auto& m, unsigned d, unsigned s) {
    map_halves<Wide>(m, d, [&](const uint8_t* bank, unsigned) {
        const auto a = vld1q_u8(bank + 16*s);
        const auto zero = vdupq_n_u8(0);
        if constexpr (Count >= 16) return zero;
        else if constexpr (!Count) return a;
        else if constexpr (Left) return vextq_u8(zero, a, 16 - Count);
        else return vextq_u8(a, zero, Count);
    });
}

inline uint8x16_t vpsllvq(uint8x16_t a, uint8x16_t b) {
    const auto counts = vreinterpretq_u64_u8(b);
    const auto limit = vdupq_n_u64(64);
    const auto n = vbslq_u64(vcltq_u64(counts, limit), counts, limit);
    return vreinterpretq_u8_u64(vshlq_u64(vreinterpretq_u64_u8(a), vreinterpretq_s64_u64(n)));
}

template<bool Add>
inline uint8x16_t word_product(uint8x16_t a, uint8x16_t b) {
    const auto x = vreinterpretq_s16_u8(a), y = vreinterpretq_s16_u8(b);
    const auto lo = vmull_s16(vget_low_s16(x), vget_low_s16(y));
    const auto hi = vmull_high_s16(x, y);
    if constexpr (Add) return vreinterpretq_u8_s32(vpaddq_s32(lo, hi));
    else return vreinterpretq_u8_s16(vuzp2q_s16(vreinterpretq_s16_s32(lo), vreinterpretq_s16_s32(hi)));
}
inline uint8x16_t vpackusdw(uint8x16_t a, uint8x16_t b) {
    const auto lo = vqmovun_s32(vreinterpretq_s32_u8(a));
    return vreinterpretq_u8_u16(vqmovun_high_s32(lo, vreinterpretq_s32_u8(b)));
}
inline uint8x16_t vpminsd(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_s32(vminq_s32(vreinterpretq_s32_u8(a), vreinterpretq_s32_u8(b)));
}
inline uint8x16_t vpcmpgtb(uint8x16_t a, uint8x16_t b) {
    return vcgtq_s8(vreinterpretq_s8_u8(a), vreinterpretq_s8_u8(b));
}
inline uint8x16_t vpunpcklqdq(uint8x16_t a, uint8x16_t b) {
    return vcombine_u8(vget_low_u8(a), vget_low_u8(b));
}
inline uint8x16_t vpunpckhqdq(uint8x16_t a, uint8x16_t b) {
    return vcombine_u8(vget_high_u8(a), vget_high_u8(b));
}
inline uint8x16_t vpshufb(uint8x16_t a, uint8x16_t b) {
    // TBL supplies zero for any index outside 0..15.
    return vqtbl1q_u8(a, vandq_u8(b, vdupq_n_u8(0x8f)));
}

template<unsigned Count>
inline uint8x16_t vpalignr(uint8x16_t a, uint8x16_t b) {
    // Each 128-bit lane contains a slice of the byte stream [b, a, zero].
    if constexpr (Count < 16) return vextq_u8(b, a, Count);
    else if constexpr (Count < 32) return vextq_u8(a, vdupq_n_u8(0), Count - 16);
    else return vdupq_n_u8(0);
}

// Older generated headers supply selectors as template arguments. New
// headers pass constants directly to share one instantiation per operand type.
template<unsigned Imm = 0>
inline void vperm2i128(auto& m, unsigned d, unsigned l, auto r, uint8_t control = Imm) {
    auto pick = [&](unsigned n) {
        if (n & 8) return vdupq_n_u8(0);
        const auto* bank = n & 1 ? m.high : m.xmm;
        return n & 2 ? bank_operand(bank, n & 1, r) : vld1q_u8(bank + 16*l);
    };
    put_ymm(m, d, pick(control), pick(control >> 4));
}

// The same four two-bit selectors address either all qwords of a YMM
// register or a group of four words inside one 128-bit lane.
template<class Four>
inline Four permute_four(Four x, uint8_t control) {
    return Four{x[control & 3], x[(control >> 2) & 3], x[(control >> 4) & 3], x[control >> 6]};
}
template<unsigned Imm = 0>
inline void vpermq(auto& m, unsigned d, auto s, uint8_t control = Imm) {
    const auto result = permute_four(lanes<32, uint64_t>(m, s), control);
    load<true>(m, d, reinterpret_cast<const uint8_t*>(result.data()));
}
template<bool Wide, bool High>
inline void shuffle_words(auto& m, unsigned d, auto s, uint8_t control) {
    map_halves<Wide>(m, d, [&](const uint8_t* bank, unsigned high) {
        const auto words = vreinterpretq_u16_u8(bank_operand(bank, high, s));
        auto lo = vget_low_u16(words), hi = vget_high_u16(words);
        if constexpr (High) hi = permute_four(hi, control);
        else lo = permute_four(lo, control);
        return vreinterpretq_u8_u16(vcombine_u16(lo, hi));
    });
}

// TBL indexes bytes. Expand each dword index n to [4n, 4n+1, 4n+2, 4n+3].
inline uint8x16_t dword_indices(uint8x16_t indices, unsigned mask) {
    const auto n = vandq_u32(vreinterpretq_u32_u8(indices), vdupq_n_u32(mask));
    return vreinterpretq_u8_u32(vaddq_u32(vmulq_n_u32(n, 0x04040404), vdupq_n_u32(0x03020100)));
}
inline uint8x16_t vpermilps(uint8x16_t data, uint8x16_t indices) {
    return vqtbl1q_u8(data, dword_indices(indices, 3));
}
inline void vpermd(auto& m, unsigned d, unsigned indices, auto data) {
    const uint8x16x2_t table{{bank_operand(m.xmm, 0, data), bank_operand(m.high, 1, data)}};
    map_halves<true>(m, d, [&](const uint8_t* bank, unsigned) {
        return vqtbl2q_u8(table, dword_indices(vld1q_u8(bank + 16*indices), 7));
    });
}

// A unary permutation takes both halves of the result from the same input.
template<bool Wide, bool Double, bool Unary, unsigned Imm>
inline void shuffle(auto& m, unsigned d, unsigned l, auto r) {
    map_halves<Wide>(m, d, [&](const uint8_t* bank, unsigned high) {
        const auto b = bank_operand(bank, high, r);
        const auto a = Unary ? b : vld1q_u8(bank + 16*l);
        if constexpr (Double) {
            const auto x = vreinterpretq_u64_u8(a), y = vreinterpretq_u64_u8(b);
            const unsigned select = Imm >> (2*high);
            return vreinterpretq_u8_u64(uint64x2_t{x[select & 1], y[(select >> 1) & 1]});
        } else {
            const auto x = vreinterpretq_u32_u8(a), y = vreinterpretq_u32_u8(b);
            return vreinterpretq_u8_u32(uint32x4_t{x[Imm & 3], x[(Imm >> 2) & 3],
                                                 y[(Imm >> 4) & 3], y[Imm >> 6]});
        }
    });
}

template<bool Wide, unsigned Bits, unsigned Imm = 0>
inline void blend_imm(auto& m, unsigned d, unsigned l, auto r, uint8_t control = Imm) {
    static_assert(Bits == 16 || Bits == 32 || Bits == 64);
    map_halves<Wide>(m, d, [&](const uint8_t* bank, unsigned high) {
        const auto a = vld1q_u8(bank + 16*l), b = bank_operand(bank, high, r);
        uint16x8_t mask{};
        for (unsigned j = 0; j < 8; ++j) {
            // Only VPBLENDW repeats its selectors in the high bank.
            const unsigned bit = Bits == 16 ? j : (8*high + j)/(Bits/16);
            mask[j] = control & (1 << bit) ? 0xffff : 0;
        }
        return vbslq_u8(vreinterpretq_u8_u16(mask), b, a);
    });
}

template<bool Wide, unsigned Bits>
inline void blend_mask(auto& m, unsigned d, unsigned l, auto r, unsigned mask) {
    static_assert(Bits == 8 || Bits == 32 || Bits == 64);
    map_halves<Wide>(m, d, [&](const uint8_t* bank, unsigned high) {
        const auto a = vld1q_u8(bank + 16*l), b = bank_operand(bank, high, r);
        const auto bits = vld1q_u8(bank + 16*mask);
        uint8x16_t select;
        if constexpr (Bits == 8) select = vreinterpretq_u8_s8(vshrq_n_s8(vreinterpretq_s8_u8(bits), 7));
        else if constexpr (Bits == 32) select = vreinterpretq_u8_s32(vshrq_n_s32(vreinterpretq_s32_u8(bits), 31));
        else select = vreinterpretq_u8_s64(vshrq_n_s64(vreinterpretq_s64_u8(bits), 63));
        return vbslq_u8(select, b, a);
    });
}

template<bool Wide, unsigned Bytes>
inline unsigned move_mask(const auto& m, unsigned s) {
    auto extract = [&](const uint8_t* bank) {
        unsigned result = 0;
        for (unsigned i = 0; i < 16 / Bytes; ++i)
            result |= unsigned(bank[16*s + (i+1)*Bytes - 1] >> 7) << i;
        return result;
    };
    auto result = extract(m.xmm);
    if constexpr (Wide) result |= extract(m.high) << (16 / Bytes);
    return result;
}

inline uint32_t vptest(const auto& m, unsigned l, unsigned r, uint32_t flags) {
    const auto a = vld1q_u8(m.xmm + 16*l), b = vld1q_u8(m.xmm + 16*r);
    return (flags & ~0x8d5u) | (vmaxvq_u8(vandq_u8(a, b)) ? 0u : 64u)
                            | (vmaxvq_u8(vbicq_u8(b, a)) ? 0u : 1u);
}
}
#endif
