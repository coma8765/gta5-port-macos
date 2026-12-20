#pragma once
#include "services/scalar_math.hpp"

namespace ps5::services {
// NIDs from ps5rs 6122a08e libc.txt. AnyPS5 7251c7a8 libc/src/Math.cpp
// exports these as scalar float functions. Use our existing host math
// policy for finite inputs, without claiming bit-exact libm or guest errno.
inline constexpr std::array<std::string_view, 19> fallback_math_nids{
    "RQXLbdT2lc4", "lhpd6Wk6ccs", "8zsu04XNsZ4", "Q+xU11-h0xQ",
    "QI-x0SL8jhw", "ZE6RNL+eLbk", "mKhVDmYciWA", "GAUuLKGhsCw",
    "DDHG1a6+3q0", "Vo8rvWtZw3g", "fmT2cjPoWBs",
    sinf_nid, cosf_nid, fmodf_nid, log2f_nid, exp2f_nid, atan2f_nid, asinf_nid, atanf_nid
};

inline float fallback_math(std::string_view nid, float x, float y) {
    if (!std::isfinite(x)) throw std::runtime_error("unsupported_float_math_arguments");
    if (nid == sinf_nid) return guest_sinf(x);
    if (nid == cosf_nid) return guest_cosf(x);
    if (nid == fmodf_nid) return guest_fmodf(x, y);
    for (const auto& entry : float_math_imports)
        if (nid == entry.nid && entry.operation != FloatMathOp::ldexp)
            return guest_float_math(entry.operation, x, y, 0);
    float result{};
    if (nid == "RQXLbdT2lc4" && x > 0) result = std::log(x);
    else if (nid == "lhpd6Wk6ccs" && x > 0) result = std::log10(x);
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
