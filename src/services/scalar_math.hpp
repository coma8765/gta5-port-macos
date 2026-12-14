#pragma once

#include "services/libc_binding.hpp"
#include <bit>
#include <cmath>
#include <stdexcept>

namespace ps5::services {
// https://github.com/zecoxao/sce_symbols/blob/2883963a0a514ba6e77407a08ef4730a65e88254/aerolib.csv
inline constexpr auto fmodf_nid = "88Vv-AzHVj8";
inline bool fmodf_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, fmodf_nid);
}

inline constexpr auto ldexp_nid = "JrwFIMzKNr0";
inline bool ldexp_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, ldexp_nid);
}

inline double guest_ldexp(double value, uint64_t edi) {
    if (!std::isfinite(value)) throw std::runtime_error("unsupported_ldexp_argument");
    const auto exponent = std::bit_cast<int32_t>(static_cast<uint32_t>(edi));
    const auto result = std::ldexp(value, exponent);
    if (!std::isfinite(result)) throw std::runtime_error("unsupported_ldexp_result");
    return result;
}

enum class MathOp { log, exp, pow };
inline double guest_math(MathOp op, double a, double b = 0) {
    if (!std::isfinite(a) || !std::isfinite(b) || (op != MathOp::exp && a <= 0))
        throw std::runtime_error("unsupported_math_argument");
    const auto result = op == MathOp::log ? std::log(a) : op == MathOp::exp ? std::exp(a) : std::pow(a, b);
    if (!std::isfinite(result)) throw std::runtime_error("unsupported_math_result");
    return result;
}

inline constexpr auto log_nid = "rtV7-jWC6Yg";
inline bool log_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, log_nid);
}
inline constexpr auto exp_nid = "NVadfnzQhHQ";
inline bool exp_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, exp_nid);
}
inline constexpr auto pow_nid = "9LCjpWyQ5Zc";
inline bool pow_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, pow_nid);
}

inline float guest_fmodf(float value, float divisor) {
    if (!std::isfinite(value) || !std::isfinite(divisor) || !divisor)
        throw std::runtime_error("unsupported_fmodf_arguments");
    return std::fmod(value, divisor);
}
}
