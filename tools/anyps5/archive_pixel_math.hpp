#pragma once
namespace archive_graphics {
// Source fragments operate on DWORDs so host contraction, FTZ and NaN
// canonicalization cannot change bit selection or a half conversion.
inline constexpr char half_input_msl[] = R"(
inline uint rdna_half_low(uint bits, bool flush) {
    uint sign = (bits & 0x8000u) << 16u;
    uint exp16 = (bits >> 10u) & 31u;
    uint frac = bits & 1023u;
    if (exp16 == 31u)
        return sign | 0x7f800000u | (frac ? 0x400000u | (frac << 13u) : 0u);
    if (exp16 == 0u) {
        if (!frac || flush) return sign;
        exp16 = 113u;
        while ((frac & 1024u) == 0u) {
            frac <<= 1u;
            --exp16;
        }
        frac &= 1023u;
    } else exp16 += 112u;
    return sign | (exp16 << 23u) | (frac << 13u);
}
)";

// Default F32 mode, absolute source and signed inline exponent. Flush both
// input and output subnormals and quiet NaNs without losing their payload.
inline constexpr char ldexp_msl[] = R"(
inline uint rdna_ldexp_abs(uint bits, int offset) {
    uint magnitude = bits & 0x7fffffffu;
    int exponent = int(magnitude >> 23u);
    if (exponent == 0) return 0u;
    if (exponent == 255) return magnitude > 0x7f800000u ? magnitude | 0x400000u : magnitude;
    int scaled = exponent + offset;
    if (scaled <= 0) return 0u;
    if (scaled >= 255) return 0x7f800000u;
    return (magnitude & 0x7fffffu) | (uint(scaled) << 23u);
}
)";
}
