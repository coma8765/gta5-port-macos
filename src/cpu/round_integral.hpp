#pragma once

#include <cstdint>

namespace ps5::cpu::detail {
// VROUNDPS/PD. Work on sign and magnitude so rounding, signed zero and
// signaling NaNs are independent of the host FP environment. ROUND raises
// only invalid and precision. DAZ zeros subnormals before rounding.
template<class Word>
inline Word round_integral(Word bits, unsigned mode, bool daz, bool suppress, uint32_t& flags) {
    constexpr unsigned fraction = sizeof(Word) == 4 ? 23 : 52;
    constexpr Word bias = sizeof(Word) == 4 ? 127 : 1023;
    constexpr Word one = bias << fraction, half = (bias - 1) << fraction;
    constexpr Word infinity = (bias * 2 + 1) << fraction;
    constexpr Word quiet = Word{1} << (fraction - 1);
    constexpr Word sign_bit = Word{1} << (sizeof(Word) * 8 - 1);
    const Word sign = bits & sign_bit, magnitude = bits & ~sign_bit;
    if (magnitude > infinity) {
        if (!(magnitude & quiet)) flags |= 1;
        return bits | quiet;
    }
    const Word exponent = magnitude >> fraction;
    if (!magnitude || (!exponent && daz)) return sign;
    if (exponent >= bias + fraction) return bits; // infinity or already integral
    const bool outward = mode == (sign ? 1u : 2u);
    if (magnitude < one) {
        if (!suppress) flags |= 32;
        return sign | ((outward || (!mode && magnitude > half)) ? one : Word{});
    }
    const Word unit = Word{1} << (fraction + bias - exponent);
    const Word tail = magnitude & (unit - 1);
    if (!tail) return bits;
    if (!suppress) flags |= 32;
    const bool nearest = tail > unit / 2 || (tail == unit / 2 && (magnitude & unit));
    return sign | (magnitude - tail + ((outward || (!mode && nearest)) ? unit : Word{}));
}
}
