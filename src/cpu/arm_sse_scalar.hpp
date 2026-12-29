#pragma once
#include "arm_legacy.hpp"
#include <limits>

#if defined(__aarch64__)
namespace ps5::cpu::arm_native::fp {
// Unicorn's legacy SSE path honors MXCSR rounding and DAZ but keeps
// SoftFloat exceptions private. Round before testing the signed limit.
template<class Integer, class Word>
inline uint64_t legacy_integer(Word bits, uint32_t status) {
    using Float = std::conditional_t<sizeof(Word) == 4, float, double>;
    constexpr uint64_t limit = uint64_t{1} << (8 * sizeof(Integer) - 1);
    const auto mode = (status >> 13) & 3;
    Float value;
    if (!mode) [[likely]] {
        // FPCR == 0 at dispatch. Subnormals round to zero even without DAZ.
        value = std::nearbyint(std::bit_cast<Float>(bits));
    } else {
        prepare_scoped_fp(true, status, bits);
        const auto x = std::bit_cast<Float>(bits);
        value = mode == 1 ? std::floor(x) : mode == 2 ? std::ceil(x) : std::trunc(x);
    }
    // Invalid results and the valid minimum integer have identical bits.
    if (!(std::abs(value) < Float(limit))) return limit;
    return std::make_unsigned_t<Integer>(Integer(value));
}

template<unsigned Op, class Word>
inline bool legacy_scalar(auto& m, unsigned d, auto source) {
    if (!enabled(m)) return false;
    using Float = std::conditional_t<sizeof(Word) == 4, float, double>;
    const auto a = Op == 0x51 ? Word{} : lanes<sizeof(Word), Word>(m, d)[0];
    const auto b = lanes<sizeof(Word), Word>(m, source)[0];
    const auto x = std::bit_cast<Float>(a), y = std::bit_cast<Float>(b);
    Float result;
    if constexpr (Op == 0x51) result = std::sqrt(y);
    else if constexpr (Op == 0x58) result = x + y;
    else if constexpr (Op == 0x59) result = x * y;
    else { static_assert(Op == 0x5c); result = x - y; }

    auto bits = std::bit_cast<Word>(result);
    if (std::isnan(result)) {
        // The checked SSE backend picks the larger NaN significand,
        // preferring positive on ties. Invalid arithmetic yields indefinite.
        constexpr Word sign = Word{1} << (8 * sizeof(Word) - 1);
        constexpr Word inf = std::bit_cast<Word>(std::numeric_limits<Float>::infinity());
        constexpr Word quiet = Word{1} << (std::numeric_limits<Float>::digits - 2);
        const auto ma = a & ~sign, mb = b & ~sign;
        if (ma <= inf && mb <= inf) bits = sign | inf | quiet;
        else bits = (ma == mb ? a & b : ma > mb ? a : b) | quiet;
    }
    legacy_write(m, d, bits);
    return true;
}
}
#endif
