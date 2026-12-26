#pragma once

#include <bit>
#include <cstdint>

namespace ps5::cpu {
inline bool scoped_ss_controls(uint32_t mxcsr) {
    return (mxcsr & ~0x807fu) == 0x1f80; // all masked, nearest-even, optional DAZ/FTZ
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
}
