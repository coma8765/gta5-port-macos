#pragma once
#include "services/scalar_math.hpp"
#include <optional>

namespace ps5::services {
// NIDs from ps5rs 6122a08e libc.txt. AnyPS5 7251c7a8 libc/src/Math.cpp
// exports these as scalar float functions. Use our existing host math
// policy for finite inputs, without claiming bit-exact libm.
inline constexpr std::array<std::string_view, 11> fallback_math_nids{
    "RQXLbdT2lc4", "lhpd6Wk6ccs", "8zsu04XNsZ4", "Q+xU11-h0xQ",
    "QI-x0SL8jhw", "ZE6RNL+eLbk", "mKhVDmYciWA", "GAUuLKGhsCw",
    "DDHG1a6+3q0", "Vo8rvWtZw3g", "fmT2cjPoWBs",
};

// AnyPS5 7251c7a8 Math.cpp:567-615 and FloatingPoint.cpp:62. Both
// inverse functions raise invalid (guest EDOM) even for a quiet NaN.
// Preserve payload and sign, or produce x86 indefinite for other domain
// errors. As for logf, the service ABI cannot update MXCSR/x87 flags.
inline float scoped_inverse_trig(std::string_view nid, float x, uint32_t& error) {
    if (nid != asinf_nid && nid != fallback_math_nids[4])
        throw std::runtime_error("unsupported_float_math_operation");
    const auto bits = std::bit_cast<uint32_t>(x);
    const auto magnitude = bits & 0x7fffffffu;
    if (magnitude > 0x3f800000u) {
        error = 33;
        return std::bit_cast<float>(magnitude > 0x7f800000u ? bits | 0x00400000u : 0xffc00000u);
    }
    return nid == asinf_nid ? std::asin(x) : std::acos(x);
}

// AnyPS5 7251c7a8 Math.cpp:2723-2825. Only infinity sets EDOM.
// Model x - x directly to retain the guest NaN payload on ARM.
inline float scoped_trig(float x, uint32_t& error, auto finite) {
    const auto bits = std::bit_cast<uint32_t>(x);
    const auto magnitude = bits & 0x7fffffffu;
    if (magnitude > 0x7f800000u) return std::bit_cast<float>(bits | 0x00400000u);
    if (magnitude == 0x7f800000u) {
        error = 33;
        return std::bit_cast<float>(0xffc00000u);
    }
    const float result = finite(x);
    if (!std::isfinite(result)) throw std::runtime_error("unsupported_float_math_result");
    return result;
}

// Math.cpp:4119-4228. atan2f(y,x) gives the first NaN precedence.
// Infinities have defined angles and signed zero follows the first operand.
inline float scoped_atan(float y, std::optional<float> x = {}) {
    // Rounded single-precision reference angles. Some host libms return
    // the preceding float for atan(infinity) or atan2(finite,-infinity).
    constexpr uint32_t half_pi = 0x3fc90fdbu, pi = 0x40490fdbu;
    constexpr uint32_t quarter_pi = 0x3f490fdbu, three_quarters = 0x4016cbe4u;
    constexpr uint32_t infinity = 0x7f800000u;
    const auto first = std::bit_cast<uint32_t>(y);
    const auto ay = first & 0x7fffffffu;
    auto angle = [first](uint32_t bits) { return std::bit_cast<float>(bits | (first & 0x80000000u)); };
    if (ay > infinity) return std::bit_cast<float>(first | 0x00400000u);
    if (!x || std::bit_cast<uint32_t>(*x) == 0x3f800000u)
        return ay >= 0x4c800000u ? angle(half_pi) : std::atan(y);
    const auto second = std::bit_cast<uint32_t>(*x);
    const auto ax = second & 0x7fffffffu;
    if (ax > infinity) return std::bit_cast<float>(second | 0x00400000u);
    if (ax == infinity && ay == infinity) return angle(second >> 31 ? three_quarters : quarter_pi);
    if (!ay || ax == infinity) return angle(second >> 31 ? pi : 0);
    if (!ax || ay == infinity) return angle(half_pi);
    return std::atan2(y, *x);
}

inline float fallback_math(std::string_view nid, float x, uint32_t* error = nullptr) {
    if (error && nid == fallback_math_nids[4]) return scoped_inverse_trig(nid, x, *error);
    if (error && nid == fallback_math_nids[5])
        return scoped_trig(x, *error, [](float value) { return std::tan(value); });
    if (nid == fallback_math_nids[0] || nid == fallback_math_nids[1]) {
        // AnyPS5 7251c7a8 Math.cpp LogfMsun/Log9Reduce and FloatingPoint.cpp
        // _Feraise. Both classify signed inputs before checking for NaNs.
        // Construct the special results as bits to preserve payloads and
        // avoid raising host exceptions. The service ABI exposes XMM0 and
        // thread errno, but cannot publish guest MXCSR or x87 status flags.
        const bool natural = nid == fallback_math_nids[0];
        const auto bits = std::bit_cast<uint32_t>(x);
        const auto magnitude = bits & 0x7fffffffu;
        if (!magnitude) {
            if (natural && error) *error = 34; // ERANGE only for logf
            return std::bit_cast<float>(0xff800000u);
        }
        if ((bits >> 31) && error) *error = 33; // EDOM
        if (magnitude > 0x7f800000u) return std::bit_cast<float>(bits | 0x00400000u);
        if (bits >> 31) return std::bit_cast<float>(0xffc00000u);
        if (magnitude == 0x7f800000u) return x;
        const auto result = natural ? std::log(x) : std::log10(x);
        if (!std::isfinite(result)) throw std::runtime_error("unsupported_float_math_result");
        return result;
    }
    if (!std::isfinite(x)) throw std::runtime_error("unsupported_float_math_arguments");
    float result{};
    if (nid == "8zsu04XNsZ4") result = std::exp(x);
    else if (nid == "Q+xU11-h0xQ" && x >= 0) result = std::sqrt(x);
    else if (nid == "QI-x0SL8jhw" && std::abs(x) <= 1) result = std::acos(x);
    else if (nid == "ZE6RNL+eLbk") result = std::tan(x);
    else if (nid == "mKhVDmYciWA") result = std::floor(x);
    else if (nid == "GAUuLKGhsCw") result = std::ceil(x);
    else if (nid == "DDHG1a6+3q0") result = std::round(x);
    else if (nid == "Vo8rvWtZw3g") result = std::trunc(x);
    else if (nid == "fmT2cjPoWBs") result = std::abs(x);
    else throw std::runtime_error("unsupported_float_math_arguments");
    if (!std::isfinite(result)) throw std::runtime_error("unsupported_float_math_result");
    return result;
}
}
