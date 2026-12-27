#pragma once

#include <array>
#include <bit>
#include <cstdint>

namespace ps5::cpu::detail {
// VCVTPD2PS under the default masked round-to-nearest-even mode. Work
// with the source bits to avoid host flush modes and NaN canonicalization.
inline uint32_t narrow_binary64(uint64_t raw, uint32_t& status) {
    const auto sign = uint32_t(raw >> 32) & 0x80000000u;
    const int exponent = int((raw >> 52) & 0x7ff) - 1023;
    const uint64_t fraction = raw & ((uint64_t{1} << 52) - 1);
    if (exponent == 1024) {
        if (!fraction) return sign | 0x7f800000;
        if (!(fraction >> 51)) status |= 1;
        return sign | 0x7fc00000 | uint32_t(fraction >> 29);
    }
    if (exponent == -1023) {
        if (!fraction) return sign;
        status |= 2;
    }
    if (exponent < -150) {
        status |= 0x30;
        return sign;
    }
    if (exponent > 127) {
        status |= 0x28;
        return sign | 0x7f800000;
    }
    const uint64_t mantissa = (uint64_t{1} << 52) | fraction;
    const int shift = 29 + (exponent < -126 ? -126 - exponent : 0);
    const uint64_t half = uint64_t{1} << (shift - 1);
    const auto tail = mantissa & (2 * half - 1);
    uint32_t rounded = uint32_t(mantissa >> shift);
    if (tail > half || (tail == half && (rounded & 1))) ++rounded;
    if (tail) status |= 0x20;
    if (tail && rounded < 0x800000) status |= 0x10;
    if (exponent == 127 && rounded == 0x1000000) status |= 8;
    const uint32_t scale = exponent < -126 ? 0 : uint32_t(exponent + 126) << 23;
    return sign | (scale + rounded);
}

// VCVTDQ2PS. Work in unsigned magnitudes, including INT32_MIN. A carry
// from rounding the 24-bit significand increments the packed exponent.
inline uint32_t dword_to_binary32(uint32_t bits, uint32_t& status) {
    if (!bits) return 0;
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = sign ? 0u - bits : bits;
    const unsigned exponent = std::bit_width(magnitude) - 1;
    if (exponent <= 23)
        return sign | ((exponent + 127u) << 23) | ((magnitude << (23 - exponent)) & 0x7fffffu);
    const unsigned shift = exponent - 23;
    const uint32_t discarded = magnitude & ((1u << shift) - 1);
    const uint32_t halfway = 1u << (shift - 1);
    const uint32_t significant = magnitude >> shift;
    if (discarded) status |= 32;
    const bool up = discarded > halfway || (discarded == halfway && (significant & 1));
    return sign | (((exponent + 127u) << 23) + (significant & 0x7fffffu) + up);
}

// VCVTTPS2DQ. Invalid lanes return integer indefinite. A nonzero input
// smaller than one, including a subnormal, raises only precision here.
inline uint32_t truncate_binary32(uint32_t bits, uint32_t& status) {
    const uint32_t magnitude = bits & 0x7fffffffu;
    if (!magnitude) return 0;
    if (magnitude >= 0x4f000000u) {
        if (bits != 0xcf000000u) status |= 1; // -2^31 is exact
        return 0x80000000u;
    }
    if (magnitude < 0x3f800000u) {
        status |= 32;
        return 0;
    }
    const unsigned exponent = (magnitude >> 23) - 127;
    const uint32_t significant = 0x800000u | (bits & 0x7fffffu);
    if (exponent < 23 && (significant & ((1u << (23 - exponent)) - 1))) status |= 32;
    const auto integer = exponent < 23 ? significant >> (23 - exponent) : significant << (exponent - 23);
    return bits >> 31 ? 0u - integer : integer;
}

// Scalar/packed extrema and CMPPS LT_OS/LE_OS signal invalid for either kind of NaN.
// Both extrema forward the second operand unchanged on unordered or equal inputs.
template<class Word>
inline Word compare_binary(Word a, Word b, unsigned opcode, uint32_t& status, unsigned predicate) {
    static_assert(sizeof(Word) == 4 || sizeof(Word) == 8);
    const bool extremum = opcode == 0x5d || opcode == 0x5f;
    constexpr Word sign = Word{1} << (sizeof(Word) * 8 - 1);
    constexpr Word infinity = sizeof(Word) == 4 ? 0x7f800000u : 0x7ff0000000000000ull;
    constexpr Word normal = sizeof(Word) == 4 ? 0x00800000u : 0x0010000000000000ull;
    const auto x = a & ~sign, y = b & ~sign;
    const bool equality = !extremum && (predicate == 0 || predicate == 4);
    if (x > infinity || y > infinity) {
        // EQ_OQ and NEQ_UQ only signal invalid for signaling NaNs.
        const auto signaling = [](Word v) { return v > infinity && v < infinity + normal / 2; };
        if (!equality || signaling(x) || signaling(y)) status |= 1;
        if (equality) return predicate == 4 ? ~Word{} : 0;
        return extremum ? b : 0;
    }
    if ((x && x < normal) || (y && y < normal)) status |= 2;
    const bool equal = (!x && !y) || a == b;
    if (equality) return equal == (predicate == 0) ? ~Word{} : 0;
    if (equal) return extremum ? b : (predicate == 2 ? ~Word{} : 0);
    const bool negative = (a & sign) != 0;
    const bool less = ((a ^ b) & sign) ? negative : (negative ? x > y : x < y);
    if (opcode == 0x5d) return less ? a : b;
    if (opcode == 0x5f) return less ? b : a;
    return less ? ~Word{} : 0;
}

inline bool packed_compare_opcode(unsigned opcode) {
    return opcode == 0xc2 || opcode == 0x5d || opcode == 0x5f;
}

inline bool packed_compare_controls(uint32_t status) {
    return (status & ~0xe07fu) == 0x1f80; // Masked, any rounding mode, DAZ and FTZ.
}

inline bool packed_compare_supported(unsigned immediate) {
    const auto predicate = immediate & 31u;
    return predicate == 0 || predicate == 1 || predicate == 2 || predicate == 4;
}

// Included after the scalar FMA helpers in vector.hpp. Commit the complete
// YMM result and sticky flags together only after all active lanes succeed.
// VEX.128 clears YMMH without evaluating any of its lanes.
inline const char* packed_float(unsigned opcode, unsigned pp, unsigned immediate,
                                const std::array<uint32_t, 8>& lhs, const std::array<uint32_t, 8>& rhs,
                                std::array<uint32_t, 8>& dst, uint32_t& mxcsr, bool accelerated = false,
                                bool wide = true, bool scoped = false) {
    if (pp != 0 && !(opcode == 0x5b && pp == 2)) return "unsupported_packed_float";
    const unsigned predicate = immediate & 31u;
    if (opcode == 0xc2 && (!packed_compare_supported(predicate) || (wide && !scoped && predicate != 1)))
        return "unsupported_packed_float";
    // Comparisons and extrema never round. DAZ applies to the inputs.
    const bool xmm_compare = !wide && packed_compare_opcode(opcode);
    const bool modes = (scoped || xmm_compare) && (mxcsr & 0x8040u);
    if (xmm_compare ? !packed_compare_controls(mxcsr) : (mxcsr & ~(modes ? 0x807fu : 63u)) != 0x1f80)
        return "unsupported_packed_float_mxcsr";
    auto status = mxcsr;
    std::array<uint32_t, 8> result{};
    for (unsigned i = 0; i < (wide ? 8u : 4u); ++i) {
        auto a = lhs[i], b = rhs[i];
        // Integer inputs and comparison masks must never be processed as
        // floats. MINPS/MAXPS forward the selected operand without FTZ rounding.
        if (opcode == 0x5b && pp == 0) {
            result[i] = dword_to_binary32(b, status);
            continue;
        }
        const auto prior = status;
        prepare_scoped_ss(modes, status, a, b);
        if (opcode == 0x5b || opcode == 0x5d || opcode == 0x5f || opcode == 0xc2) {
            result[i] = opcode == 0x5b ? truncate_binary32(b, status)
                                      : compare_binary(a, b, opcode, status, predicate);
            status |= prior;
            continue;
        }
        if (opcode != 0x58 && opcode != 0x59 && opcode != 0x5c) return "unsupported_packed_float";
        // Use a*1 +/- b or a*b + signed zero for a single rounding. Keep
        // NaN payloads in source order and apply subtraction after NaN selection.
        const bool multiply = opcode == 0x59;
        uint32_t factor = multiply ? b : 0x3f800000u;
        const auto addend = multiply ? (a ^ b) & 0x80000000u : b;
        const auto flip = opcode == 0x5c ? 0x80000000u : 0u;
        if (!fma213_nonfinite(factor, a, addend, status, 0u, flip) &&
            !fused_scalar(factor, a, addend ^ flip, status, accelerated))
            return "packed_float_host_environment_failed";
        if (modes) finish_scoped_ss(factor, status, prior);
        result[i] = factor;
    }
    dst = result;
    mxcsr = status;
    return nullptr;
}
}
