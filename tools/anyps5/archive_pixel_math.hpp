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

// Match AnyPS5 floatCube at 7251c7a8. Compare flushed magnitudes with
// ordered comparisons, breaking ties Z, Y, X. Select original components
// for SC and TC. MA uses nearest rounding and preserves the major sign.
inline constexpr char cube_msl[] = R"(
inline uint rdna_cube_abs(uint bits) {
    return (bits & 0x7f800000u) ? bits & 0x7fffffffu : 0u;
}
inline bool rdna_cube_ge(uint a, uint b) {
    return a <= 0x7f800000u && b <= 0x7f800000u && a >= b;
}
inline uint rdna_cube(uint x, uint y, uint z, uint op) {
    uint a = rdna_cube_abs(x), b = rdna_cube_abs(y), c = rdna_cube_abs(z);
    bool useZ = rdna_cube_ge(c,a) && rdna_cube_ge(c,b);
    bool useY = !useZ && rdna_cube_ge(b,a);
    uint major = useZ ? z : useY ? y : x;
    uint mag = rdna_cube_abs(major);
    uint sign = 0x80000000u;
    bool neg = (major & sign) && mag && mag <= 0x7f800000u;
    uint result = 0u;
    if (op == 0u) {
        if (useZ) return neg ? 0x40a00000u : 0x40800000u;
        if (useY) return neg ? 0x40400000u : 0x40000000u;
        return neg ? 0x3f800000u : 0u;
    } else if (op == 1u) {
        result = useZ ? (neg ? x ^ sign : x) : useY ? x : (neg ? z : z ^ sign);
    } else if (op == 2u) {
        result = useY ? (neg ? z ^ sign : z) : y ^ sign;
    } else {
        if (!mag) return 0u;
        if (mag >= 0x7f000000u && mag <= 0x7f800000u)
            return (major & sign) | 0x7f800000u;
        result = mag > 0x7f800000u ? major : major + 0x800000u;
    }
    return (result & 0x7fffffffu) > 0x7f800000u ? result | 0x400000u : result;
}
)";
}
