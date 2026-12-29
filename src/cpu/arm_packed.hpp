#pragma once
#include "arm_fp.hpp"
#include "arm_string.hpp"
#include "vector_neon.hpp"
#include "vector_crypto.hpp"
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

template<vex128::Op Op>
inline bool crypto(auto& m, unsigned d, unsigned l, auto r, unsigned imm) {
#if defined(__ARM_FEATURE_AES)
    // Register VAESDEC still delegates to a checked two-operand helper
    // preserving YMMH. Only publish if both semantics agree.
    if constexpr (!std::is_pointer_v<decltype(r)> &&
                  (Op == vex128::Op::aesdec || Op == vex128::Op::aesdeclast))
        if (vmaxvq_u8(vld1q_u8(m.high + 16*d))) return false;
    const auto value = vex128::apply(Op, vld1q_u8(m.xmm + 16*l), bank_operand(m.xmm, 0, r), imm);
    put_xmm(m, d, value);
    return true;
#else
    return false;
#endif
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
        if constexpr (Bits == 64) {
            static_assert(Direction != Shift::arithmetic);
            return vreinterpretq_u8_u64(vshlq_u64(vreinterpretq_u64_u8(a), vdupq_n_s64(n)));
        } else if constexpr (Bits == 32) {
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

template<bool Left>
inline uint8x16_t qword_shift(uint8x16_t a, uint8x16_t b) {
    const auto counts = vreinterpretq_u64_u8(b);
    const auto limit = vdupq_n_u64(64);
    const auto n = vreinterpretq_s64_u64(vbslq_u64(vcltq_u64(counts, limit), counts, limit));
    return vreinterpretq_u8_u64(vshlq_u64(vreinterpretq_u64_u8(a), Left ? n : vnegq_s64(n)));
}

// Narrow each qword to its low dword before the signed or unsigned
// widening multiply. Odd source dwords never contribute to the result.
template<bool Signed>
inline uint8x16_t multiply_even(uint8x16_t a, uint8x16_t b) {
    const auto x = vmovn_u64(vreinterpretq_u64_u8(a)), y = vmovn_u64(vreinterpretq_u64_u8(b));
    if constexpr (Signed)
        return vreinterpretq_u8_s64(vmull_s32(vreinterpret_s32_u32(x), vreinterpret_s32_u32(y)));
    else return vreinterpretq_u8_u64(vmull_u32(x, y));
}

inline uint8x16_t vpmullw(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_u16(vmulq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}
inline uint8x16_t vpavgb(uint8x16_t a, uint8x16_t b) { return vrhaddq_u8(a, b); }
inline uint8x16_t vpavgw(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_u16(vrhaddq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}
inline uint8x16_t vpaddusb(uint8x16_t a, uint8x16_t b) { return vqaddq_u8(a, b); }
inline uint8x16_t psubusb(uint8x16_t a, uint8x16_t b) { return vqsubq_u8(a, b); }
inline uint8x16_t vpsubusw(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_u16(vqsubq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}

template<bool Wide, unsigned Bits>
inline void absolute(auto& m, unsigned d, auto s) {
    map_halves<Wide>(m, d, [&](const uint8_t* bank, unsigned high) {
        const auto v = bank_operand(bank, high, s);
        if constexpr (Bits == 8) return vreinterpretq_u8_s8(vabsq_s8(vreinterpretq_s8_u8(v)));
        else if constexpr (Bits == 16) return vreinterpretq_u8_s16(vabsq_s16(vreinterpretq_s16_u8(v)));
        else return vreinterpretq_u8_s32(vabsq_s32(vreinterpretq_s32_u8(v)));
    });
}

inline void vphminposuw(auto& m, unsigned d, auto s) {
    const auto words = vreinterpretq_u16_u8(bank_operand(m.xmm, 0, s));
    const auto minimum = vminvq_u16(words);
    // Set every non-match to 0xffff so a tie selects the first index.
    constexpr uint16x8_t indices{0,1,2,3,4,5,6,7};
    const auto match = vceqq_u16(words, vdupq_n_u16(minimum));
    const auto first = vminvq_u16(vornq_u16(indices, match));
    put_xmm(m, d, vreinterpretq_u8_u16(uint16x8_t{minimum, first}));
}

inline uint8x16_t vpsignb(uint8x16_t a, uint8x16_t b) {
    // Subtracting the two sign masks yields -1, 0 or 1 per byte.
    // Byte multiplication wraps, so negating 0x80 returns 0x80.
    const auto signs = vreinterpretq_s8_u8(b);
    return vmulq_u8(a, vsubq_u8(vcltzq_s8(signs), vcgtzq_s8(signs)));
}
inline uint8x16_t vphaddw(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_u16(vpaddq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}
inline uint8x16_t vphsubd(uint8x16_t a, uint8x16_t b) {
    const auto x = vreinterpretq_u32_u8(a), y = vreinterpretq_u32_u8(b);
    return vreinterpretq_u8_u32(vsubq_u32(vuzp1q_u32(x, y), vuzp2q_u32(x, y)));
}

inline uint8x16_t pmaddubsw(uint8x16_t a, uint8x16_t b) {
    // Each unsigned-by-signed byte product fits a signed word. Saturate
    // only the pairwise sums, keeping even and odd products in lane order.
    const auto y = vreinterpretq_s8_u8(b);
    const auto lo = vmulq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(a))), vmovl_s8(vget_low_s8(y)));
    const auto hi = vmulq_s16(vreinterpretq_s16_u16(vmovl_high_u8(a)), vmovl_high_s8(y));
    return vreinterpretq_u8_s16(vqaddq_s16(vuzp1q_s16(lo, hi), vuzp2q_s16(lo, hi)));
}

template<bool Add, bool Unsigned = false>
inline uint8x16_t word_product(uint8x16_t a, uint8x16_t b) {
    if constexpr (Unsigned) {
        static_assert(!Add);
        const auto x = vreinterpretq_u16_u8(a), y = vreinterpretq_u16_u8(b);
        const auto lo = vmull_u16(vget_low_u16(x), vget_low_u16(y));
        const auto hi = vmull_high_u16(x, y);
        return vreinterpretq_u8_u16(vuzp2q_u16(vreinterpretq_u16_u32(lo), vreinterpretq_u16_u32(hi)));
    }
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
inline uint8x16_t vpminub(uint8x16_t a, uint8x16_t b) {
    return vminq_u8(a, b);
}
inline uint8x16_t vpmaxub(uint8x16_t a, uint8x16_t b) {
    return vmaxq_u8(a, b);
}
inline uint8x16_t vpminsb(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_s8(vminq_s8(vreinterpretq_s8_u8(a), vreinterpretq_s8_u8(b)));
}
inline uint8x16_t vpmaxsb(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_s8(vmaxq_s8(vreinterpretq_s8_u8(a), vreinterpretq_s8_u8(b)));
}
inline uint8x16_t vpminuw(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_u16(vminq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}
inline uint8x16_t vpmaxuw(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_u16(vmaxq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}
inline uint8x16_t vpminsw(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_s16(vminq_s16(vreinterpretq_s16_u8(a), vreinterpretq_s16_u8(b)));
}
inline uint8x16_t vpmaxsw(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_s16(vmaxq_s16(vreinterpretq_s16_u8(a), vreinterpretq_s16_u8(b)));
}
inline uint8x16_t vpminsd(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_s32(vminq_s32(vreinterpretq_s32_u8(a), vreinterpretq_s32_u8(b)));
}
inline uint8x16_t vpmaxsd(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_s32(vmaxq_s32(vreinterpretq_s32_u8(a), vreinterpretq_s32_u8(b)));
}
inline uint8x16_t vpcmpgtb(uint8x16_t a, uint8x16_t b) {
    return vcgtq_s8(vreinterpretq_s8_u8(a), vreinterpretq_s8_u8(b));
}
inline uint8x16_t vpcmpgtw(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_u16(vcgtq_s16(vreinterpretq_s16_u8(a), vreinterpretq_s16_u8(b)));
}
inline uint8x16_t vpcmpgtd(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_u32(vcgtq_s32(vreinterpretq_s32_u8(a), vreinterpretq_s32_u8(b)));
}
inline uint8x16_t vpcmpgtq(uint8x16_t a, uint8x16_t b) {
    return vreinterpretq_u8_u64(vcgtq_s64(vreinterpretq_s64_u8(a), vreinterpretq_s64_u8(b)));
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
    if constexpr (Bytes == 1) {
        // Pairwise sums pack each group of eight byte signs into one byte.
        // The first reduction joins the low and high banks in guest order.
        auto weighted = [&](const uint8_t* bank) {
            constexpr uint8x16_t weights{1,2,4,8,16,32,64,128,1,2,4,8,16,32,64,128};
            const auto signs = vcltzq_s8(vreinterpretq_s8_u8(vld1q_u8(bank + 16*s)));
            return vandq_u8(signs, weights);
        };
        const auto lo = weighted(m.xmm);
        const auto pairs = vpaddq_u8(lo, Wide ? weighted(m.high) : lo);
        const auto fours = vpaddq_u8(pairs, pairs);
        const auto eights = vpaddq_u8(fours, fours);
        if constexpr (Wide) return vgetq_lane_u32(vreinterpretq_u32_u8(eights), 0);
        else return vgetq_lane_u16(vreinterpretq_u16_u8(eights), 0);
    }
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

// VPTEST uses every bit. VTESTPS/PD use only the sign of each lane.
template<bool Wide, unsigned SignBytes>
inline uint32_t vtest(const auto& m, unsigned l, auto r, uint32_t flags) {
    static_assert(SignBytes == 0 || SignBytes == 4 || SignBytes == 8);
    uint8x16_t both{}, right_only{};
    auto test = [&](const uint8_t* bank, unsigned high) {
        const auto a = vld1q_u8(bank + 16*l), b = bank_operand(bank, high, r);
        both = vorrq_u8(both, vandq_u8(a, b));
        right_only = vorrq_u8(right_only, vbicq_u8(b, a));
    };
    test(m.xmm, 0);
    if constexpr (Wide) test(m.high, 1);
    auto any = [](uint8x16_t bits) -> bool {
        if constexpr (SignBytes == 4) return vmaxvq_u32(vreinterpretq_u32_u8(bits)) >> 31;
        if constexpr (SignBytes == 8) return vmaxv_u32(vshrn_n_u64(vreinterpretq_u64_u8(bits), 32)) >> 31;
        return vmaxvq_u8(bits);
    };
    return (flags & ~0x8d5u) | (any(both) ? 0u : 64u) | (any(right_only) ? 0u : 1u);
}
}
#endif
