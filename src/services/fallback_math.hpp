#pragma once
#include "services/scalar_math.hpp"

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

inline float fallback_math(std::string_view nid, float x, uint32_t* error = nullptr) {
    if (error && nid == fallback_math_nids[4]) return scoped_inverse_trig(nid, x, *error);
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
