#pragma once

// Included inside ps5::cpu. Only the active lanes are evaluated. Even the
// smallest positive subnormal has a normal square root, so FTZ has no effect.
template<class Word>
inline bool sqrt_lanes(Word* lanes, unsigned count, uint32_t& status) {
#pragma STDC FENV_ACCESS ON
    if ((status & 0x1f80u) != 0x1f80u) return false;
    using Float = std::conditional_t<sizeof(Word) == 4, float, double>;
    constexpr Word sign = Word{1} << (sizeof(Word) * 8 - 1);
    constexpr Word normal = std::bit_cast<Word>(std::numeric_limits<Float>::min());
    constexpr Word infinity = std::bit_cast<Word>(std::numeric_limits<Float>::infinity());
    constexpr Word quiet = normal / 2;
    constexpr int modes[]{FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
    const auto mode = modes[(status >> 13) & 3];
    std::fenv_t saved;
    if (std::fegetenv(&saved) || std::fesetenv(FE_DFL_ENV)) return false;
    if (mode != FE_TONEAREST && std::fesetround(mode)) {
        std::fesetenv(&saved);
        return false;
    }
    for (unsigned i = 0; i < count; ++i) {
        auto& bits = lanes[i];
        const auto mag = bits & ~sign;
        if (mag > infinity) {
            if (!(bits & quiet)) status |= 1;
            bits |= quiet;
        } else if (mag < normal && (status & 0x40)) {
            bits &= sign;
        } else if (mag && (bits & sign)) {
            status |= 1;
            bits = sign | infinity | quiet;
        } else {
            if (mag && mag < normal) status |= 2;
            bits = std::bit_cast<Word>(std::sqrt(std::bit_cast<Float>(bits)));
        }
    }
    if (std::fetestexcept(FE_INEXACT)) status |= 32;
    return !std::fesetenv(&saved);
}
