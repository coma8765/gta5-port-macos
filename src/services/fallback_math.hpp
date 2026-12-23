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

// AnyPS5 7251c7a8 libc/src/Math.cpp LogfMsun checks signed zero
// before the sign bit and quiets NaNs. Report errors to the calling
// guest thread independently of the host math library's errno.
inline float fallback_math(std::string_view nid, float x, uint32_t* error = nullptr) {
    if (nid == "RQXLbdT2lc4") {
        const auto bits = std::bit_cast<uint32_t>(x);
        const auto magnitude = bits & 0x7fffffffu;
        if (!magnitude) {
            if (error) *error = 34; // ERANGE
            return std::bit_cast<float>(0xff800000u);
        }
        if (bits >> 31) {
            if (error) *error = 33; // EDOM
            return std::bit_cast<float>(magnitude > 0x7f800000u ? bits | 0x00400000u : 0xffc00000u);
        }
        if (magnitude >= 0x7f800000u)
            return magnitude == 0x7f800000u ? x : std::bit_cast<float>(bits | 0x00400000u);
        return std::log(x);
    }
    if (!std::isfinite(x)) throw std::runtime_error("unsupported_float_math_arguments");
    float result{};
    if (nid == "lhpd6Wk6ccs" && x > 0) result = std::log10(x);
    else if (nid == "8zsu04XNsZ4") result = std::exp(x);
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
