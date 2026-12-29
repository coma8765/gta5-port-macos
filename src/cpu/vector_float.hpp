#pragma once

#include "round_integral.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>

namespace ps5::cpu::detail {
// F16C uses the guest rounding mode and NaN payload, independent of the
// host FP environment. The caller accumulates exceptions across all lanes.
inline uint16_t narrow_half(uint32_t raw, unsigned mode, bool daz, uint32_t& flags) {
    const uint32_t sign = (raw >> 16) & 0x8000;
    const int exponent = int((raw >> 23) & 255) - 127;
    const uint32_t fraction = raw & 0x7fffff;
    if (exponent == 128) {
        if (!fraction) return sign | 0x7c00;
        if (!(fraction & 0x400000)) flags |= 1;
        return sign | 0x7e00 | (fraction >> 13);
    }
    if (exponent == -127) {
        if (!fraction || daz) return sign;
        flags |= 2;
    }
    const bool outward = mode == (sign ? 1u : 2u);
    // Preserve a sticky remainder even for values below half a subnormal.
    // FTZ does not apply to the binary16 result.
    const uint32_t mantissa = 0x800000 | fraction;
    const unsigned shift = 13 + std::clamp(-14 - exponent, 0, 12);
    const uint32_t midpoint = 1u << (shift - 1);
    const uint32_t tail = mantissa & (2 * midpoint - 1);
    uint32_t result = (uint32_t(std::max(exponent + 14, 0)) << 10) + (mantissa >> shift);
    if (tail) {
        flags |= 0x20;
        if (outward || (!mode && (tail > midpoint || (tail == midpoint && (result & 1)))))
            ++result;
        if (result < 0x400) flags |= 0x10;
    }
    if (result >= 0x7c00) {
        flags |= 0x28;
        return sign | ((!mode || outward) ? 0x7c00 : 0x7bff);
    }
    return sign | result;
}

inline uint32_t widen_half(uint16_t raw, uint32_t& flags) {
    const uint32_t sign = uint32_t(raw & 0x8000) << 16;
    const unsigned exponent = (raw >> 10) & 31;
    const uint32_t fraction = raw & 1023;
    if (exponent == 31) {
        if (!fraction) return sign | 0x7f800000;
        if (!(fraction & 0x200)) flags |= 1;
        return sign | 0x7fc00000 | (fraction << 13);
    }
    if (!exponent) {
        if (!fraction) return sign;
        // Half subnormals normalize exactly, without DAZ or a denormal exception.
        const unsigned shift = 11 - std::bit_width(fraction);
        return sign | ((113 - shift) << 23) | (((fraction << shift) & 1023) << 13);
    }
    return sign | ((112 + exponent) << 23) | (fraction << 13);
}

// Binary32 widens exactly, including subnormal inputs. Use integer bits
// to avoid host denormal modes and preserve the payload of a quieted NaN.
inline uint64_t widen_binary32(uint32_t bits, bool daz, uint32_t& flags) {
    const uint64_t sign = uint64_t(bits & 0x80000000u) << 32;
    const unsigned exponent = (bits >> 23) & 255;
    const uint64_t fraction = bits & 0x7fffff;
    if (exponent == 255) {
        if (!fraction) return sign | 0x7ff0000000000000ULL;
        if (!(fraction & 0x400000)) flags |= 1;
        return sign | 0x7ff8000000000000ULL | (fraction << 29);
    }
    if (!exponent) {
        if (!fraction || daz) return sign;
        flags |= 2;
        const unsigned shift = 24 - std::bit_width(fraction);
        return sign | (uint64_t(897 - shift) << 52) | (((fraction << shift) & 0x7fffff) << 29);
    }
    return sign | (uint64_t(exponent + 896) << 52) | (fraction << 29);
}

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
    const auto mode = (status >> 13) & 3;
    const bool up = mode ? (discarded && mode == (sign ? 1u : 2u))
                         : (discarded > halfway || (discarded == halfway && (significant & 1)));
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

// VCVTSS2SI and VCVTPS2DQ use MXCSR.RC. Every binary32 value near a
// signed dword bound is integral, so invalid cannot also raise precision.
inline uint32_t round_binary32_to_dword(uint32_t bits, uint32_t& status) {
    const auto rounded = round_integral(bits, (status >> 13) & 3, status & 0x40, false, status);
    return truncate_binary32(rounded, status);
}

// Masked binary32 division, round to nearest-even. Use bits throughout so
// signaling NaNs, zeros and tiny operands never raise host FP exceptions.
inline uint32_t scoped_divide_bits(uint32_t lhs, uint32_t rhs, uint32_t& mxcsr) {
    constexpr uint32_t infinity = 0x7f800000, quiet = 0x00400000, hidden = 0x00800000;
    const uint32_t sign = (lhs ^ rhs) & 0x80000000u;
    uint32_t a = lhs & 0x7fffffffu, b = rhs & 0x7fffffffu;
    if (a > infinity || b > infinity) {
        if ((a > infinity && !(a & quiet)) || (b > infinity && !(b & quiet))) mxcsr |= 1;
        return (a > infinity ? lhs : rhs) | quiet;
    }
    if (mxcsr & 0x40) { // DAZ preserves the sign of the resulting zero.
        if (a < hidden) a = 0;
        if (b < hidden) b = 0;
    }
    if ((!a && !b) || (a == infinity && b == infinity)) {
        mxcsr |= 1;
        return 0xffc00000;
    }
    if (!b) {
        if (a != infinity) mxcsr |= 4;
        return sign | infinity;
    }
    if ((a && a < hidden) || b < hidden) mxcsr |= 2;
    if (a == infinity) return sign | infinity;
    if (!a || b == infinity) return sign;

    // Normalize each significand to 24 bits. Scale the numerator so the
    // quotient is in [1,2), then round once in units of the output's ULP.
    auto normalize = [](uint32_t& bits) {
        if (bits < hidden) {
            const int shift = std::countl_zero(bits) - 8;
            bits <<= shift;
            return -126 - shift;
        }
        const int exponent = int(bits >> 23) - 127;
        bits = (bits & (hidden - 1)) | hidden;
        return exponent;
    };
    int exponent = normalize(a) - normalize(b);
    if (a < b) {
        a <<= 1;
        --exponent;
    }
    if (exponent > 127) {
        mxcsr |= 0x28;
        return sign | infinity;
    }
    const bool tiny = exponent < -126;
    if (exponent < -150 || (tiny && (mxcsr & 0x8000))) {
        mxcsr |= 0x30; // FTZ also flushes exact subnormal results.
        return sign;
    }
    const int shift = tiny ? exponent + 149 : 23;
    if (shift < 0) b <<= 1; // At exponent -150 the result is at most one subnormal unit.
    const uint64_t numerator = uint64_t(a) << (shift < 0 ? 0 : shift);
    uint32_t rounded = uint32_t(numerator / b);
    const auto remainder = numerator % b;
    if (remainder) {
        mxcsr |= tiny ? 0x30 : 0x20;
        if (2 * remainder > b || (2 * remainder == b && (rounded & 1))) ++rounded;
    }
    // The hidden bit supplies the low exponent bit by addition. A rounded
    // subnormal at the boundary similarly carries into the minimum normal.
    return sign | (tiny ? rounded : (uint32_t(exponent + 126) << 23) + rounded);
}

// VCOMISS and VCMP use four mutually exclusive relations. Predicate bit 4
// reverses quiet/signaling behavior without changing the result mask.
template<class Word>
inline Word compare_binary(Word a, Word b, unsigned opcode, uint32_t& status, unsigned predicate) {
    constexpr Word sign = Word{1} << (sizeof(Word) * 8 - 1);
    constexpr Word normal = Word{1} << (sizeof(Word) == 4 ? 23 : 52);
    constexpr Word infinity = sign - normal;
    const auto x = a & ~sign, y = b & ~sign;
    enum Relation : unsigned { less = 1, equal = 2, greater = 4, unordered = 8 };
    constexpr unsigned truth[]{
        equal, less, less | equal, unordered,
        less | greater | unordered, equal | greater | unordered, greater | unordered, less | equal | greater,
        equal | unordered, less | unordered, less | equal | unordered, 0,
        less | greater, equal | greater, greater, less | equal | greater | unordered
    };
    Relation relation;
    if (x > infinity || y > infinity) {
        const bool signaling = ((predicate & 3) == 1 || (predicate & 3) == 2) != bool(predicate & 16);
        const auto snan = [](Word v) { return v > infinity && v < infinity + normal / 2; };
        if (opcode != 0xc2 || signaling || snan(x) || snan(y)) status |= 1;
        relation = unordered;
    } else {
        if ((x && x < normal) || (y && y < normal)) status |= 2;
        if ((!x && !y) || a == b) relation = equal;
        else {
            const bool negative = (a & sign) != 0;
            const bool smaller = ((a ^ b) & sign) ? negative : (negative ? x > y : x < y);
            relation = smaller ? less : greater;
        }
    }
    if (opcode == 0x2f) // COMISS produces ZF, PF and CF instead of a vector mask.
        return relation == unordered ? 0x45u : relation == less ? 1u : relation == equal ? 0x40u : 0u;
    // MIN and MAX forward the second operand on unordered or equal
    // inputs, preserving its NaN payload, signaling bit and sign of zero.
    if (opcode == 0x5d) return relation == less ? a : b;
    if (opcode == 0x5f) return relation == greater ? a : b;
    return (truth[predicate & 15] & relation) ? ~Word{0} : 0;
}

// One separately rounded operation, with sign changes applied after NaN
// selection. A zero with the product's sign preserves negative zero in MUL.
inline bool arithmetic_ps(uint32_t& result, uint32_t a, uint32_t b, unsigned opcode,
                          uint32_t& status, bool accelerated, bool scoped) {
    const auto prior = status;
    const bool modes = prepare_scoped_fp(scoped, status, a, b);
    const bool multiply = opcode == 0x59;
    uint32_t factor = multiply ? b : 0x3f800000u;
    const auto addend = multiply ? (a ^ b) & 0x80000000u : b;
    const auto flip = opcode == 0x5c ? 0x80000000u : 0u;
    if (!fma213_nonfinite(factor, a, addend, status, 0u, flip) &&
        !fused_scalar(factor, a, addend ^ flip, status, accelerated)) return false;
    if (modes) finish_scoped_fp(factor, status, prior);
    result = factor;
    return true;
}

// DPPS suppresses masked multiplications entirely. The low nibble only
// controls publication, including when it is zero. Round at every node.
inline bool dot_ps(const uint32_t* a, const uint32_t* b, uint32_t* out, unsigned control,
                   uint32_t& status, bool accelerated, bool scoped) {
    uint32_t p[4]{};
    for (unsigned j = 0; j < 4; ++j)
        if ((control & (16u << j)) && !arithmetic_ps(p[j], a[j], b[j], 0x59, status, accelerated, scoped))
            return false;
    for (unsigned stride : {1u, 2u})
        for (unsigned j = 0; j < 4; j += 2*stride)
            if (!arithmetic_ps(p[j], p[j], p[j+stride], 0x58, status, accelerated, scoped))
                return false;
    for (unsigned j = 0; j < 4; ++j) out[j] = control & (1u << j) ? p[0] : 0;
    return true;
}

// Included after the scalar FMA helpers in vector.hpp. Commit the complete
// YMM result and sticky flags together only after all active lanes succeed.
// VEX.128 clears YMMH without evaluating any of its lanes.
inline const char* packed_float(unsigned opcode, unsigned pp, unsigned immediate,
                                const std::array<uint32_t, 8>& lhs, const std::array<uint32_t, 8>& rhs,
                                std::array<uint32_t, 8>& dst, uint32_t& mxcsr, bool accelerated = false,
                                bool wide = true, bool scoped = false) {
    const bool rounded = opcode == 0x5b && pp == 1 && wide;
    if (pp != 0 && !rounded && !(opcode == 0x5b && pp == 2) && !(opcode == 0xd0 && pp == 3))
        return "unsupported_packed_float";
    const unsigned predicate = immediate & 31u;
    if (opcode == 0xc2 && predicate != 1 && !scoped) return "unsupported_packed_float";
    const bool modes = scoped && (mxcsr & 0x8040u);
    const bool directed = rounded || (opcode == 0x5b && !pp && !wide && scoped);
    const auto controls = directed ? 0xe07fu : modes ? 0x807fu : 63u;
    if ((mxcsr & ~controls) != 0x1f80) return "unsupported_packed_float_mxcsr";
    auto status = mxcsr;
    std::array<uint32_t, 8> result{};
    for (unsigned i = 0; i < (wide ? 8u : 4u); ++i) {
        auto a = lhs[i], b = rhs[i];
        // Integer inputs and comparison masks must never be processed as
        // floats. MINPS/MAXPS select an operand without FTZ rounding.
        if (opcode == 0x5b && pp != 2) {
            result[i] = rounded ? round_binary32_to_dword(b, status) : dword_to_binary32(b, status);
            continue;
        }
        if (opcode == 0x5e && scoped) {
            // The scalar quotient helper handles DAZ and FTZ internally.
            result[i] = scoped_divide_bits(a, b, status);
            continue;
        }
        if (opcode == 0x5b || (scoped && opcode == 0x5d) || opcode == 0x5f || opcode == 0xc2) {
            const auto prior = status;
            prepare_scoped_fp(modes, status, a, b);
            result[i] = opcode == 0x5b ? truncate_binary32(b, status)
                                      : compare_binary(a, b, opcode, status, predicate);
            status |= prior;
            continue;
        }
        const auto op = opcode == 0xd0 ? (i & 1 ? 0x58u : 0x5cu) : opcode;
        if (op != 0x58 && op != 0x59 && op != 0x5c) return "unsupported_packed_float";
        if (!arithmetic_ps(result[i], a, b, op, status, accelerated, modes))
            return "packed_float_host_environment_failed";
    }
    dst = result;
    mxcsr = status;
    return nullptr;
}

// Pair adjacent lanes independently in each 128-bit half, preserving source
// order for subtraction, NaN selection and signed zero.
inline const char* horizontal_ps(unsigned opcode, const std::array<uint32_t, 8>& lhs,
                                 const std::array<uint32_t, 8>& rhs, std::array<uint32_t, 8>& dst,
                                 uint32_t& status, bool accelerated, bool wide, bool scoped) {
#if defined(__APPLE__) && defined(__aarch64__) && defined(__ARM_NEON)
    if (opcode == 0x7c && horizontal_ps_neon(lhs, rhs, dst, status, wide, scoped)) return nullptr;
#endif
    std::array<uint32_t, 8> even{}, odd{};
    for (unsigned i = 0; i < (wide ? 8u : 4u); ++i) {
        const auto& source = (i & 2) ? rhs : lhs;
        const unsigned index = (i & ~3u) | ((i & 1) << 1);
        even[i] = source[index];
        odd[i] = source[index + 1];
    }
    return packed_float(opcode == 0x7d ? 0x5c : 0x58, 0, 0, even, odd, dst, status, accelerated, wide, scoped);
}
}
