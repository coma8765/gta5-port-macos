#pragma once
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include "fex_fp_helper.hpp"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace ps5::cpu::arm_native::fp {
// The caller has imported both halves of every register. A nonzero MXCSR
// requires FPCR == 0 and a saved host FP environment around the dispatch.
inline bool enabled(const auto& m) { return (m.mxcsr & ~63u) == 0x1f80; }
inline uint32_t word(const auto& m, unsigned reg, unsigned lane = 0) {
    uint32_t result;
    std::memcpy(&result, m.xmm + 16 * reg + 4 * lane, 4);
    return result;
}
inline void mark(auto& m, unsigned d) {
    std::memset(m.high + 16*d, 0, 16);
    m.modified |= 1u << d;
}

template<bool Wide>
inline void store(const auto& m, uint8_t* out, unsigned s) {
    std::memcpy(out, m.xmm + 16*s, 16);
    if constexpr (Wide) std::memcpy(out + 16, m.high + 16*s, 16);
}
// Old narrow bodies with Clear=false may have already dropped a VEX input.
// Clearing the high bank here cannot repair that missing source.
template<bool Wide, bool Clear = true>
inline void load(auto& m, unsigned d, const uint8_t* src) {
    static_assert(Wide || Clear, "Regenerate the private header with tools/arm_native.py for VEX.128");
    std::memcpy(m.xmm + 16*d, src, 16);
    if constexpr (Wide) std::memcpy(m.high + 16*d, src + 16, 16);
    else std::memset(m.high + 16*d, 0, 16);
    m.modified |= 1u << d;
}
#if defined(__aarch64__)
// Compute both banks before publishing either, even when d aliases a source.
inline void put_ymm(auto& m, unsigned d, uint8x16_t lo, uint8x16_t hi) {
    vst1q_u8(m.xmm + 16*d, lo);
    vst1q_u8(m.high + 16*d, hi);
    m.modified |= 1u << d;
}
inline void put_xmm(auto& m, unsigned d, uint8x16_t v) {
    vst1q_u8(m.xmm + 16*d, v);
    mark(m, d);
}
inline uint8x16_t vpackssdw(uint8x16_t a, uint8x16_t b) {
    auto lo = vqmovn_s32(vreinterpretq_s32_u8(a));
    return vreinterpretq_u8_s16(vqmovn_high_s32(lo, vreinterpretq_s32_u8(b)));
}
inline uint8x16_t vpacksswb(uint8x16_t a, uint8x16_t b) {
    auto lo = vqmovn_s16(vreinterpretq_s16_u8(a));
    return vreinterpretq_u8_s8(vqmovn_high_s16(lo, vreinterpretq_s16_u8(b)));
}
inline uint8x16_t vpackuswb(uint8x16_t a, uint8x16_t b) {
    auto lo = vqmovun_s16(vreinterpretq_s16_u8(a));
    return vqmovun_high_s16(lo, vreinterpretq_s16_u8(b));
}
template<unsigned High>
inline void vextracti128(auto& m, unsigned d, unsigned s) {
    put_xmm(m, d, vld1q_u8((High ? m.high : m.xmm) + 16*s));
}
#endif

// Gather split banks or an exact-width memory operand before publishing any
// lane. A scalar or widening load never reads the rest of the source vector.
template<unsigned Bytes, class Word = uint32_t>
inline auto lanes(const auto& m, auto src) {
    static_assert(Bytes <= 32 && Bytes % sizeof(Word) == 0);
    std::array<Word, 32 / sizeof(Word)> result{};
    auto* out = reinterpret_cast<uint8_t*>(result.data());
    if constexpr (std::is_pointer_v<decltype(src)>) std::memcpy(out, src, Bytes);
    else if constexpr (Bytes < 16) std::memcpy(out, m.xmm + 16*src, Bytes);
    else store<Bytes == 32>(m, out, src);
    return result;
}

// VEX scalar arithmetic fills the rest of XMM from the merge register.
// Read the active input before any destination update, even for aliases.
template<unsigned Bytes, class Word = uint32_t>
inline auto merged_lanes(const auto& m, auto src, unsigned merge) {
    auto result = lanes<Bytes, Word>(m, src);
    if constexpr (Bytes < 16)
        std::memcpy(result.data() + Bytes / sizeof(Word), m.xmm + 16*merge + Bytes, 16 - Bytes);
    return result;
}

template<bool Wide>
inline bool publish(auto& m, unsigned d, const auto& result, uint32_t status) {
    load<Wide>(m, d, reinterpret_cast<const uint8_t*>(result.data()));
    m.mxcsr = status;
    return true;
}

inline bool arithmetic_mode(const auto& m) {
    return (m.mxcsr & ~(m.scoped_ss ? 0x807fu : 63u)) == 0x1f80;
}

// This range keeps nonzero sums, products and quotients normal and finite.
// With a nonzero divisor, precision is the only possible new sticky flag.
inline bool fits_double(uint64_t x) {
    return !(x << 1) || ((x >> 52) & 2047u) - (1023 - 500) < 1000u;
}

template<unsigned Op>
inline bool scalar_sd(auto& m, unsigned d, unsigned l, uint64_t rhs) {
    if (!arithmetic_mode(m)) return false;
    auto result = lanes<16, uint64_t>(m, l);
    auto status = m.mxcsr;
    if ((status & 32) && fits_double(result[0]) && fits_double(rhs) && (Op != 0x5e || (rhs << 1))) {
        const auto x = std::bit_cast<double>(result[0]), y = std::bit_cast<double>(rhs);
        const double value = Op == 0x58 ? x+y : Op == 0x59 ? x*y : Op == 0x5c ? x-y : x/y;
        result[0] = std::bit_cast<uint64_t>(value);
    } else if (scalar_binary64(Op, result[0], rhs, status, true, m.scoped_ss)) return false;
    return publish<false>(m, d, result, status);
}

template<unsigned Control>
inline bool dot_ps(auto& m, unsigned d, unsigned l, auto rhs) {
    if (!arithmetic_mode(m)) return false;
    const auto left = lanes<16>(m, l), right = lanes<16>(m, rhs);
#if defined(__aarch64__)
    if (m.mxcsr & 32) {
        auto mask = [](unsigned bits) {
            return uint32x4_t{0u - (bits & 1), 0u - (bits >> 1 & 1),
                              0u - (bits >> 2 & 1), 0u - (bits >> 3 & 1)};
        };
        // Suppress disabled inputs before even checking for exceptional values.
        const auto x = vandq_u32(vld1q_u32(left.data()), mask(Control >> 4));
        const auto y = vandq_u32(vld1q_u32(right.data()), mask(Control >> 4));
        auto unsafe = [](uint32x4_t v) {
            // Exponents in [-40,40] keep even a cancellation residual normal.
            constexpr unsigned lo = (127u - 40) << 23, hi = (127u + 41) << 23;
            const auto mag = vandq_u32(v, vdupq_n_u32(0x7fffffff));
            const auto outside = vcgeq_u32(vsubq_u32(mag, vdupq_n_u32(lo)), vdupq_n_u32(hi - lo));
            return vbicq_u32(outside, vceqzq_u32(mag));
        };
        if (!vmaxvq_u32(vorrq_u32(unsafe(x), unsafe(y)))) {
            const auto p = vmulq_f32(vreinterpretq_f32_u32(x), vreinterpretq_f32_u32(y));
            const auto pairs = vpaddq_f32(p, p);
            const auto sum = vreinterpretq_u32_f32(vpaddq_f32(pairs, pairs));
            put_xmm(m, d, vreinterpretq_u8_u32(vandq_u32(sum, mask(Control))));
            return true;
        }
    }
#endif
    std::array<uint32_t, 8> result{};
    auto status = m.mxcsr;
    if (!detail::dot_ps(left.data(), right.data(), result.data(), Control, status, true, m.scoped_ss)) return false;
    return publish<false>(m, d, result, status);
}

template<bool Wide, bool Double, unsigned Op>
inline bool packed_math(auto& m, unsigned d, unsigned l, auto rhs) {
    if (!arithmetic_mode(m) || (!Double && Op == 0x5e && !m.scoped_ss)) return false;
    constexpr auto bytes = Wide ? 32 : 16;
    const auto left = lanes<bytes>(m, l);
    const auto right = lanes<bytes>(m, rhs);
    std::array<uint32_t, 8> result{};
    auto status = m.mxcsr;
    if constexpr (Double) {
#if defined(__aarch64__)
        if constexpr (Op == 0x59 || Op == 0x5e) {
            const auto x = std::bit_cast<std::array<uint64_t, 4>>(left);
            const auto y = std::bit_cast<std::array<uint64_t, 4>>(right);
            bool safe = status & 32;
            for (unsigned i = 0; safe && i < bytes / 8; ++i)
                safe = fits_double(x[i]) && fits_double(y[i]) && (Op != 0x5e || (y[i] << 1));
            if (safe) {
                for (unsigned i = 0; i < bytes / 4; i += 4) {
                    const auto a = vreinterpretq_f64_u32(vld1q_u32(left.data() + i));
                    const auto b = vreinterpretq_f64_u32(vld1q_u32(right.data() + i));
                    const auto value = Op == 0x59 ? vmulq_f64(a, b) : vdivq_f64(a, b);
                    vst1q_u32(result.data() + i, vreinterpretq_u32_f64(value));
                }
                return publish<Wide>(m, d, result, status);
            }
        }
#endif
        if (packed_double(Op, left, right, result, status, true, Wide, m.scoped_ss)) return false;
    } else if constexpr (Op == 0x7c || Op == 0x7d) {
        if (detail::horizontal_ps(Op, left, right, result, status, true, Wide, m.scoped_ss)) return false;
    } else {
        if (detail::packed_float(Op, Op == 0xd0 ? 3 : 0, 0, left, right, result, status, true, Wide, m.scoped_ss)) return false;
    }
    return publish<Wide>(m, d, result, status);
}

template<class Word, bool Wide, unsigned Op>
inline bool fused(auto& m, unsigned d, unsigned l, auto rhs) {
    if (!arithmetic_mode(m)) return false;
    constexpr unsigned bytes = Wide ? 32 : 16;
    constexpr unsigned active = scalar_fma(Op) ? sizeof(Word) : bytes;
    constexpr unsigned count = active / sizeof(Word);
    auto result = lanes<bytes, Word>(m, d);
    const auto left = lanes<active, Word>(m, l);
    const auto right = lanes<active, Word>(m, rhs);
    auto status = m.mxcsr;
    if (status & 32) {
        // These grids bound product spacing below by 2^-126 or 2^-984
        // and exclude overflow. Only precision can change and it is sticky.
        using Float = std::conditional_t<sizeof(Word) == 8, double, float>;
        constexpr Word sign = Word{1} << (sizeof(Word) * 8 - 1);
        auto fits = [](Word v) {
            constexpr Word lo = std::bit_cast<Word>(Float(sizeof(Word) == 8 ? 0x1p-440 : 0x1p-40));
            constexpr Word hi = std::bit_cast<Word>(Float(sizeof(Word) == 8 ? 0x1p500 : 0x1p63));
            const auto magnitude = v & ~sign;
            return !magnitude || magnitude - lo < hi - lo;
        };
        // Check the whole operand first so the loop below can use packed FMLA.
        bool safe = true;
        for (unsigned i = 0; i < count; ++i) {
            safe &= fits(result[i]);
            safe &= fits(left[i]);
            safe &= fits(right[i]);
        }
        if (safe) {
            const auto [x, y, z] = fma_operands(Op, result.data(), left.data(), right.data());
            for (unsigned i = 0; i < count; ++i) {
                const auto factor = std::bit_cast<Float>(y[i] ^ (negate_product(Op) ? sign : 0));
                const auto addend = std::bit_cast<Float>(z[i] ^ (subtract_addend(Op, i) ? sign : 0));
                result[i] = std::bit_cast<Word>(std::fma(std::bit_cast<Float>(x[i]), factor, addend));
            }
            return publish<Wide>(m, d, result, status);
        }
    }
    if (!fused_lanes(Op, result.data(), left.data(), right.data(), count,
                     status, true, m.scoped_ss && (status & 0x8040u))) return false;
    return publish<Wide>(m, d, result, status);
}

template<class Word, bool Wide, unsigned Bytes, unsigned Op, unsigned Predicate>
inline bool select_vector(auto& m, unsigned d, unsigned l, auto rhs) {
    // Unscoped XMM compares delegate to destructive SSE. Keep those on the
    // checked path. VMAXPS YMM is also corrected outside scoped execution.
    if (!m.scoped_ss && !(Wide && sizeof(Word) == 4 && Op == 0x5f)) return false;
    if constexpr (sizeof(Word) == 4 && Bytes > 4) {
        if (!arithmetic_mode(m)) return false;
    } else if ((m.mxcsr & 0x1f80u) != 0x1f80u) return false;
    auto result = lanes<Wide ? 32 : 16, Word>(m, l);
    const auto right = lanes<Bytes, Word>(m, rhs);
    auto status = m.mxcsr;
    constexpr unsigned count = Bytes / sizeof(Word);
    if constexpr (Bytes >= 16 && (Op != 0xc2 || Predicate <= 2)) {
        // Ordered inputs other than subnormals cannot raise a guest exception.
        // Keep NaN payloads, signaling, DAZ and denormal flags in select_lanes.
        auto ordinary = [](Word bits) {
            constexpr Word sign = Word{1} << (sizeof(Word) * 8 - 1);
            constexpr Word normal = Word{1} << (sizeof(Word) == 4 ? 23 : 52);
            constexpr Word infinity = sign - normal;
            const auto magnitude = bits & ~sign;
            return !magnitude || magnitude - normal <= infinity - normal;
        };
        bool safe = true;
        for (unsigned i = 0; i < count; ++i) {
            safe &= ordinary(result[i]);
            safe &= ordinary(right[i]);
        }
        if (safe) {
            using Float = std::conditional_t<sizeof(Word) == 4, float, double>;
            for (unsigned i = 0; i < count; ++i) {
                const auto a = std::bit_cast<Float>(result[i]), b = std::bit_cast<Float>(right[i]);
                // Select the original second operand on a tie, including +/-0.
                if constexpr (Op == 0x5d) result[i] = a < b ? result[i] : right[i];
                else if constexpr (Op == 0x5f) result[i] = a > b ? result[i] : right[i];
                else result[i] = (Predicate == 0 ? a == b : Predicate == 1 ? a < b : a <= b) ? ~Word{0} : 0;
            }
            return publish<Wide>(m, d, result, status);
        }
    }
    select_lanes(Op, Predicate, result.data(), right.data(), count, status);
    return publish<Wide>(m, d, result, status);
}

enum class Conversion { cvtps2pd, cvtpd2ps, cvtdq2ps, cvtdq2pd, cvtps2dq, cvttps2dq, cvttpd2dq };

template<Conversion Op, bool Wide>
inline bool convert_vector(auto& m, unsigned d, auto rhs) {
    using enum Conversion;
    constexpr bool doubles = Op == cvtpd2ps || Op == cvttpd2dq;
    constexpr bool widening = Op == cvtps2pd || Op == cvtdq2pd;
    constexpr unsigned bytes = (Wide ? 32 : 16) / (widening ? 2 : 1);
    using Word = std::conditional_t<doubles, uint64_t, uint32_t>;
    using Result = std::conditional_t<widening, uint64_t, uint32_t>;
    if (!Wide && !m.scoped_ss && (Op == cvttps2dq || Op == cvttpd2dq)) return false;
    if constexpr (Op == cvtps2pd || Op == cvttpd2dq || Op == cvtps2dq || (Op == cvtdq2ps && !Wide)) {
        if ((m.mxcsr & 0x1f80u) != 0x1f80u) return false;
    } else if (Op != cvtdq2pd && !arithmetic_mode(m)) return false;
    const auto input = lanes<bytes, Word>(m, rhs);
    std::array<Result, 32 / sizeof(Result)> result{};
    auto status = m.mxcsr;
    for (unsigned i = 0; i < bytes / sizeof(Word); ++i) {
        auto x = input[i];
        if constexpr (Op == cvtps2pd) result[i] = detail::widen_binary32(x, status & 0x40u, status);
        if constexpr (Op == cvtps2dq) result[i] = detail::round_binary32_to_dword(x, status);
        if constexpr (Op == cvttpd2dq) result[i] = truncate_binary64(x, false, status);
        if constexpr (Op == cvtdq2ps) result[i] = detail::dword_to_binary32(x, status);
        if constexpr (Op == cvtdq2pd) result[i] = std::bit_cast<uint64_t>(double(std::bit_cast<int32_t>(x)));
        if constexpr (Op == cvtpd2ps || Op == cvttps2dq) {
            const auto prior = status;
            const bool modes = prepare_scoped_fp(m.scoped_ss, status, x);
            if constexpr (Op == cvtpd2ps) {
                result[i] = detail::narrow_binary64(x, status);
                if (modes) finish_scoped_fp(result[i], status, prior);
            } else {
                result[i] = detail::truncate_binary32(x, status);
                status |= prior;
            }
        }
    }
    return publish<Wide && !doubles>(m, d, result, status);
}

template<bool Wide>
inline bool from_half(auto& m, unsigned d, auto rhs) {
    if (!m.mxcsr) return false;
    const auto input = lanes<Wide ? 16 : 8, uint16_t>(m, rhs);
    std::array<uint32_t, Wide ? 8 : 4> result;
    uint32_t flags{};
    for (unsigned i = 0; i < result.size(); ++i) result[i] = detail::widen_half(input[i], flags);
    if (flags & ~(m.mxcsr >> 7)) return false;
    return publish<Wide>(m, d, result, m.mxcsr | flags);
}

template<bool Wide, unsigned Imm>
inline bool to_half(auto& m, auto dst, unsigned s) {
    if (!m.mxcsr) return false;
    const auto input = lanes<Wide ? 32 : 16>(m, s);
    const auto mode = Imm & 4 ? (m.mxcsr >> 13) & 3 : Imm & 3;
    std::array<uint16_t, 8> result{};
    uint32_t flags{};
    for (unsigned i = 0; i < (Wide ? 8 : 4); ++i)
        result[i] = detail::narrow_half(input[i], mode, m.mxcsr & 0x40, flags);
    // A memory destination grants only the active 8 or 16 bytes. Register
    // destinations additionally zero every byte above the packed halves.
    if (flags & ~(m.mxcsr >> 7)) return false;
    if constexpr (std::is_pointer_v<decltype(dst)>) std::memcpy(dst, result.data(), Wide ? 16 : 8);
    else load<false>(m, dst, reinterpret_cast<const uint8_t*>(result.data()));
    m.mxcsr |= flags;
    return true;
}

template<class Word, bool Wide, unsigned Imm, bool Scalar = false>
inline bool round_vector(auto& m, unsigned d, auto rhs, unsigned merge = 0) {
    if (!m.mxcsr || (!Scalar && !Wide && !m.scoped_ss)) return false;
    constexpr unsigned bytes = Scalar ? sizeof(Word) : Wide ? 32 : 16;
    auto result = merged_lanes<bytes, Word>(m, rhs, merge);
    const auto mode = Imm & 4 ? (m.mxcsr >> 13) & 3 : Imm & 3;
    uint32_t flags{};
    for (unsigned i = 0; i < bytes / sizeof(Word); ++i)
        result[i] = detail::round_integral(result[i], mode, m.mxcsr & 0x40, Imm & 8, flags);
    if (flags & ~(m.mxcsr >> 7)) return false;
    return publish<Wide>(m, d, result, m.mxcsr | flags);
}

template<class From, class To, bool Wide>
inline void extend(auto& m, unsigned d, auto rhs) {
    constexpr auto count = (Wide ? 32 : 16) / sizeof(To);
    // A vector conversion keeps the two output halves in NEON registers.
    // Snapshot only the active input bytes before writing an aliased bank.
    using Input = From __attribute__((vector_size(count * sizeof(From))));
    using Output = To __attribute__((vector_size(count * sizeof(To))));
    const auto input = lanes<sizeof(Input), From>(m, rhs);
    Input values;
    std::memcpy(&values, input.data(), sizeof(values));
    const auto result = __builtin_convertvector(values, Output);
    load<Wide>(m, d, reinterpret_cast<const uint8_t*>(&result));
}

// Stage both lanes and sticky exceptions until the entire operation succeeds.
inline bool horizontal_pd(auto& m, unsigned d, unsigned l, unsigned r) {
    if (!enabled(m)) return false;
    auto a = lanes<16, uint64_t>(m, l);
    auto b = lanes<16, uint64_t>(m, r);
    std::swap(a[1], b[0]);
    auto status = m.mxcsr;
    for (unsigned i = 0; i < 2; ++i)
        if (scalar_binary64(0x58, a[i], b[i], status, true)) return false;
    return publish<false>(m, d, a, status);
}

template<bool Wide>
inline void copy(auto& m, unsigned d, unsigned s) {
    if (d != s) std::memcpy(m.xmm + 16*d, m.xmm + 16*s, 16);
    if constexpr (Wide) {
        if (d == s) return;
        std::memcpy(m.high + 16*d, m.high + 16*s, 16);
        m.modified |= 1u << d;
    } else mark(m, d);
}

// As for scalar arithmetic, check exponent bounds only when precision is
// already sticky. Exceptional lanes use the reference operation for all
// four lanes so no partial destination or partial MXCSR is visible.
template<unsigned Op>
inline bool packed(auto& m, unsigned d, unsigned l, const uint8_t* rhs) {
    static_assert(Op == 0x58 || Op == 0x59 || Op == 0x5c);
    if (!enabled(m)) return false;
    const auto* left = m.xmm + 16*l;
    auto* out = m.xmm + 16*d;
    uint64_t a[2], b[2], v[2];
    std::memcpy(a, left, 16);
    std::memcpy(b, rhs, 16);
#if defined(__aarch64__)
    auto outside = [](uint32x4_t bits) {
        constexpr unsigned lo = (127 - (Op == 0x59 ? 63 : 103)) << 23;
        constexpr unsigned hi = (127 + (Op == 0x59 ? 64 : 127)) << 23;
        auto mag = vandq_u32(bits, vdupq_n_u32(0x7fffffff));
        return vbicq_u32(vcgeq_u32(vsubq_u32(mag, vdupq_n_u32(lo)), vdupq_n_u32(hi-lo)),
                         vceqzq_u32(mag));
    };
    auto x = vreinterpretq_u32_u64(vld1q_u64(a)), y = vreinterpretq_u32_u64(vld1q_u64(b));
    if ((m.mxcsr & 32) && !vmaxvq_u32(vorrq_u32(outside(x), outside(y)))) {
        auto f = vreinterpretq_f32_u32(x), g = vreinterpretq_f32_u32(y);
        auto r = Op == 0x59 ? vmulq_f32(f,g) : Op == 0x58 ? vaddq_f32(f,g) : vsubq_f32(f,g);
        std::memcpy(out, &r, 16);
        mark(m, d);
        return true;
    }
#endif
    if (!FexFloat::packed_single(v, a, b, Op, m.mxcsr)) return false;
    std::memcpy(out, v, 16);
    mark(m, d);
    return true;
}

// Unscoped XMM conversions retain delegated SSE semantics, which
// preserve YMMH and reported MXCSR.
template<bool ToInteger>
inline bool convert_ps(auto& m, unsigned d, auto s) {
    if constexpr (!ToInteger && std::is_pointer_v<decltype(s)>)
        if (m.scoped_ss) return convert_vector<Conversion::cvtdq2ps, false>(m, d, s);
    if (!enabled(m)) return false;
    uint32_t raw[4];
    if constexpr (std::is_pointer_v<decltype(s)>) std::memcpy(raw, s, 16);
    else std::memcpy(raw, m.xmm + 16*s, 16);
#if defined(__aarch64__)
    auto bits = vld1q_u32(raw);
    if constexpr (ToInteger) {
        auto mag = vandq_u32(bits, vdupq_n_u32(0x7fffffff));
        auto limit = vaddq_u32(vdupq_n_u32(0x4effffff), vshrq_n_u32(bits,31));
        auto tiny = vbicq_u32(vcltq_u32(mag,vdupq_n_u32(0x00800000)),vceqzq_u32(mag));
        if (vmaxvq_u32(vorrq_u32(tiny,vcgtq_u32(mag,limit)))) return false;
        bits = vreinterpretq_u32_s32(vcvtnq_s32_f32(vreinterpretq_f32_u32(bits)));
    } else {
        bits = vreinterpretq_u32_f32(vcvtq_f32_s32(vreinterpretq_s32_u32(bits)));
    }
    vst1q_u32(raw, bits);
#else
    for (auto& v : raw) {
        if constexpr (ToInteger) {
            const auto mag = v & 0x7fffffffu;
            if ((mag && mag < 0x00800000) || mag > 0x4effffff + (v >> 31)) return false;
            v = uint32_t(int32_t(std::nearbyint(std::bit_cast<float>(v))));
        } else v = std::bit_cast<uint32_t>(float(int32_t(v)));
    }
#endif
    std::memcpy(m.xmm + 16*d, raw, 16);
    m.modified |= 1u << d;
    return true;
}

inline void load_dword(auto& m, unsigned d, uint32_t value) {
    std::memcpy(m.xmm + 16*d, &value, 4);
    std::memset(m.xmm + 16*d + 4, 0, 12);
    mark(m, d);
}
inline void load_qword(auto& m, unsigned d, uint64_t value) {
    const uint64_t out[]{value, 0};
    std::memcpy(m.xmm + 16*d, out, 16);
    mark(m, d);
}
inline void duplicate_qword(auto& m, unsigned d, uint64_t value) {
    const uint64_t out[]{value, value};
    std::memcpy(m.xmm + 16*d, out, 16);
    mark(m, d);
}
inline void insert(auto& m, unsigned d, unsigned l, uint32_t rhs, unsigned sel) {
    uint32_t lanes[4];
    std::memcpy(lanes, m.xmm + 16*l, 16);
    lanes[(sel >> 4) & 3] = rhs;
    for (unsigned j = 0; j < 4; ++j)
        if (sel & (1u << j)) lanes[j] = 0;
    std::memcpy(m.xmm + 16*d, lanes, 16);
    mark(m, d);
}

// Bounds match the checked frontend's FP guard. For these input grids
// only precision could change. If it is already sticky the native operation
// needs no per-instruction FP status save, restore or rounding emulation.
template<unsigned Op>
inline bool binary(auto& m, unsigned d, unsigned l, uint32_t rhs) {
    if (!enabled(m)) return false;
    constexpr int lo = Op == 0x59 ? -63 : Op == 0x5e ? -62 : -103;
    constexpr int hi = Op == 0x59 || Op == 0x5e ? 64 : 127;
    auto fits = [](uint32_t v) {
        return !(v << 1) || ((v >> 23) & 255u) - (127 + lo) < unsigned(hi - lo);
    };
    const auto lhs = word(m, l);
    if ((m.mxcsr & 32) && fits(lhs) && fits(rhs) && (Op != 0x5e || (rhs << 1))) {
        const auto x = std::bit_cast<float>(lhs), y = std::bit_cast<float>(rhs);
        float result;
        if constexpr (Op == 0x58) result = x + y;
        else if constexpr (Op == 0x5c) result = x - y;
        else if constexpr (Op == 0x59) result = x * y;
        else { static_assert(Op == 0x5e); result = x / y; }
        if (d != l) std::memcpy(m.xmm + 16*d, m.xmm + 16*l, 16);
        std::memcpy(m.xmm + 16*d, &result, 4);
    } else {
        // FexFloat stages the low lane and status before committing either.
        const FexFloat operation{.length=1, .dest=d, .lhs=l, .opcode=Op};
        const uint64_t source = rhs;
        if (!operation.execute(reinterpret_cast<uint64_t (*)[2]>(m.xmm), m.mxcsr, &source))
            return false;
    }
    mark(m, d);
    return true;
}

// The pinned SSE paths only touch destination lane zero. Their private
// SoftFloat exception state is separate from the reported guest MXCSR.
inline void legacy_write(auto& m, unsigned d, auto bits) {
    static_assert(sizeof(bits) == 4 || sizeof(bits) == 8);
    std::memcpy(m.xmm + 16*d, &bits, sizeof(bits));
    m.modified |= 1u << d;
}
inline bool legacy_div(auto& m, unsigned d, uint32_t rhs, unsigned lhs = 16) {
    // Older generated bodies omitted VEX.vvvv. Refuse before any write
    // when the scoped operation requires that missing input.
    if (m.scoped_ss) return lhs < 16 && binary<0x5e>(m, d, lhs, rhs);
    if (!enabled(m)) return false;
    // Delegate only lane zero, using the same integer exceptional-case
    // selection and ordinary hardware divide as the pinned SSE fallback.
    // The dispatch owns the FP environment, so FPSR need not be saved here.
    FexFPHelper::divide_ss_memory(m.xmm + 16*d, &rhs);
    m.modified |= 1u << d;
    return true;
}
inline bool root(auto& m, unsigned d, uint32_t rhs) {
    if (!enabled(m) || ((rhs << 1) && (rhs < 0x00800000 || rhs >= 0x7f800000))) return false;
    legacy_write(m, d, std::bit_cast<uint32_t>(std::sqrt(std::bit_cast<float>(rhs))));
    return true;
}
inline uint64_t qword(const auto& m, unsigned reg) {
    uint64_t result;
    std::memcpy(&result, m.xmm + 16 * reg, 8);
    return result;
}

template<class Word, bool Wide, bool Scalar>
inline bool square_root(auto& m, unsigned d, auto src, unsigned merge) {
    if ((!Wide && !std::is_pointer_v<decltype(src)> && !m.scoped_ss) || !arithmetic_mode(m)) return false;
    constexpr unsigned count = Scalar ? 1 : (Wide ? 32 : 16) / sizeof(Word);
    auto result = merged_lanes<count * sizeof(Word), Word>(m, src, merge);
    auto status = m.mxcsr;
#if defined(__aarch64__)
    // On ordinary inputs only precision can change. When it is already
    // sticky, issue FSQRT directly under the dispatcher's saved FPCR.
    auto ordinary = [](Word bits) {
        using Float = std::conditional_t<sizeof(Word) == 4, float, double>;
        return !(bits << 1) || (bits >= std::bit_cast<Word>(std::numeric_limits<Float>::min()) &&
                                bits < std::bit_cast<Word>(std::numeric_limits<Float>::infinity()));
    };
    if ((status & 32) && std::all_of(result.begin(), result.begin() + count, ordinary)) {
        if constexpr (Scalar)
            result[0] = std::bit_cast<Word>(std::sqrt(std::bit_cast<double>(result[0])));
        else for (unsigned i = 0; i < count; i += 16 / sizeof(Word)) {
            auto* p = result.data() + i;
            if constexpr (sizeof(Word) == 4)
                vst1q_u32(p, vreinterpretq_u32_f32(vsqrtq_f32(vreinterpretq_f32_u32(vld1q_u32(p)))));
            else
                vst1q_u64(p, vreinterpretq_u64_f64(vsqrtq_f64(vreinterpretq_f64_u64(vld1q_u64(p)))));
        }
        return publish<Wide>(m, d, result, status);
    }
#endif
    if (!sqrt_lanes(result.data(), count, status)) return false;
    return publish<Wide>(m, d, result, status);
}

template<bool Root, bool Scalar, bool Wide = false>
inline void estimate(auto& m, unsigned d, auto src, unsigned merge) {
    constexpr unsigned bytes = Scalar ? 4 : Wide ? 32 : 16;
    auto result = merged_lanes<bytes>(m, src, merge);
    for (unsigned i = 0; i < bytes / 4; ++i)
        result[i] = Root ? reciprocal_sqrt_estimate_bits(result[i]) : reciprocal_estimate_bits(result[i]);
    load<Wide>(m, d, reinterpret_cast<const uint8_t*>(result.data()));
}

// Delegated SSE conversion and rounding preserve every byte above the low
// result, including the destination's upper YMM half. FPCR is validated at
// dispatch entry. Do not publish host exception bits into guest MXCSR.
template<class Float, class Integer>
inline bool convert_signed(auto& m, unsigned d, Integer value) {
    if (!enabled(m)) return false;
    legacy_write(m, d, Float(value));
    return true;
}
inline bool round_ss(auto& m, uint64_t& dst, uint32_t bits) {
    if ((m.mxcsr & ~0xe07fu) != 0x1f80) return false;
#if defined(__aarch64__)
    // In range, nearest-even can only raise precision. The legacy SSE
    // delegate preserves MXCSR, and scoped precision may already be sticky.
    if (!(m.mxcsr & 0x6000) && (!m.scoped_ss || (m.mxcsr & 32)) && (bits & 0x7fffffff) < 0x4f000000) {
        dst = uint32_t(vcvtns_s32_f32(std::bit_cast<float>(bits)));
        return true;
    }
#endif
    auto status = m.mxcsr;
    dst = detail::round_binary32_to_dword(bits, status);
    if (m.scoped_ss) m.mxcsr = status;
    return true;
}
template<class Integer, bool Round = false>
inline bool truncate_sd(auto& m, uint64_t& dst, uint64_t bits) {
    if (m.scoped_ss ? (m.mxcsr & ~0xe07fu) != 0x1f80 : !enabled(m)) return false;
    auto status = m.mxcsr;
    if constexpr (Round) dst = round_binary64_to_dword(bits, status);
    else dst = truncate_binary64(bits, sizeof(Integer) == 8, status);
    if (m.scoped_ss) m.mxcsr = status;
    return true;
}
inline bool widen(auto& m, unsigned d, uint32_t bits, unsigned merge = 16) {
    uint32_t flags{};
    const auto value = detail::widen_binary32(bits, m.mxcsr & 0x40, flags);
    if (merge == 16) {
        if (!enabled(m)) return false;
        legacy_write(m, d, value);
        return true;
    }
    if (!m.mxcsr || (flags & ~(m.mxcsr >> 7))) return false;
    auto result = lanes<16, uint64_t>(m, merge);
    result[0] = value;
    return publish<false>(m, d, result, m.mxcsr | flags);
}
inline bool narrow(auto& m, unsigned d, uint64_t bits) {
    if (!enabled(m)) return false;
    if ((bits & 0x7fffffffffffffffULL) > 0x7ff0000000000000ULL) {
        uint32_t ignored{};
        legacy_write(m, d, detail::narrow_binary64(bits, ignored));
    } else legacy_write(m, d, float(std::bit_cast<double>(bits)));
    return true;
}
template<unsigned Mode, class Float>
inline bool rounded(auto& m, unsigned d, Float x) {
    if (!enabled(m) || std::isnan(x)) return false;
    if constexpr (Mode == 0) legacy_write(m, d, std::nearbyint(x));
    else if constexpr (Mode == 1) legacy_write(m, d, std::floor(x));
    else if constexpr (Mode == 2) legacy_write(m, d, std::ceil(x));
    else legacy_write(m, d, std::trunc(x));
    return true;
}
template<unsigned Op, bool Inclusive = false>
inline bool select_ss(auto& m, unsigned d, uint32_t rhs, unsigned source = 16) {
    if (m.scoped_ss) {
        // Older generated bodies omitted VEX.vvvv. Let checked execution
        // handle those blocks before publishing any register or flag.
        if (source >= 16 || (m.mxcsr & 0x1f80u) != 0x1f80u) return false;
        auto result = lanes<16>(m, source);
        auto status = m.mxcsr;
        select_lanes(Op, Inclusive ? 2 : 1, result.data(), &rhs, 1, status);
        return publish<false>(m, d, result, status);
    }
    if (!enabled(m)) return false;
    const auto lhs = word(m, d);
    const auto x = std::bit_cast<float>(lhs), y = std::bit_cast<float>(rhs);
    // Strict comparison chooses the second source on ties, including ±0.
    if constexpr (Op == 0xc2) legacy_write(m, d, (Inclusive ? x <= y : x < y) ? UINT32_MAX : 0u);
    else legacy_write(m, d, (Op == 0x5d ? x < y : x > y) ? lhs : rhs);
    return true;
}
inline bool truncate_i64(auto& m, uint64_t& dst, uint32_t bits) {
    if (!enabled(m)) return false;
    // Guard before the C++ cast. NaNs, infinities and overflow produce
    // integer indefinite, the same bits as an exact conversion of -2^63.
    dst = (bits & 0x7fffffffu) >= 0x5f000000u ? (1ULL << 63) :
        uint64_t(int64_t(std::bit_cast<float>(bits)));
    return true;
}
inline bool truncate(auto& m, uint64_t& dst, uint32_t rhs) {
    if (!enabled(m)) return false;
    uint32_t ignored{};
    dst = detail::truncate_binary32(rhs, ignored);
    return true;
}
// Unicorn's UCOMI writes only arithmetic flags. Its private SoftFloat
// exceptions do not affect the visible guest MXCSR.
template<class Word>
inline bool compare(auto& m, Word left, Word right, bool ordered = false) {
    if (ordered) {
        if ((m.mxcsr & 0x1f80u) != 0x1f80u) return false;
        m.flags = comiss_flags(left, right, m.flags, m.mxcsr);
        return true;
    }
    if (!enabled(m)) return false;
    using Float = std::conditional_t<sizeof(Word) == 8, double, float>;
    const auto x = std::bit_cast<Float>(left), y = std::bit_cast<Float>(right);
    m.flags = (m.flags & ~0x8d5u) |
              (std::isunordered(x, y) ? 0x45u : x < y ? 1u : x == y ? 64u : 0u);
    return true;
}
}
