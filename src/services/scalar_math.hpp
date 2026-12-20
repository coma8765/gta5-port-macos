#pragma once

#include "services/libc_binding.hpp"
#include <bit>
#include <cmath>
#include <stdexcept>

namespace ps5::services {
// https://github.com/zecoxao/sce_symbols/blob/2883963a0a514ba6e77407a08ef4730a65e88254/aerolib.csv
inline bool powf_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, "1D0H2KNjshE");
}

inline float guest_powf(float base, float exponent) {
    if (!std::isfinite(base) || base <= 0 || !std::isfinite(exponent))
        throw std::runtime_error("unsupported_powf_arguments");
    const float result = std::pow(base, exponent);
    if (!std::isfinite(result)) throw std::runtime_error("unsupported_powf_result");
    return result;
}

inline constexpr auto sinf_nid = "Q4rRL34CEeE";
inline bool sinf_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, sinf_nid);
}

inline float guest_sinf(float value) {
    if (!std::isfinite(value)) throw std::runtime_error("unsupported_sinf_argument");
    return std::sin(value);
}

inline constexpr auto cosf_nid = "-P6FNMzk2Kc";
inline bool cosf_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, cosf_nid);
}

inline float guest_cosf(float value) {
    if (!std::isfinite(value)) throw std::runtime_error("unsupported_cosf_argument");
    return std::cos(value);
}

inline constexpr auto fmodf_nid = "88Vv-AzHVj8";
inline bool fmodf_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, fmodf_nid);
}

// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libc.txt#L1952
inline constexpr auto remainderf_nid = "eS+MVq+Lltw";
inline bool remainderf_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, remainderf_nid);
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

enum class MathOp { log, exp, pow, cos, sin };
inline double guest_math(MathOp op, double a, double b = 0) {
    if (!std::isfinite(a) || !std::isfinite(b) || ((op == MathOp::log || op == MathOp::pow) && a <= 0))
        throw std::runtime_error("unsupported_math_argument");
    double result{};
    switch (op) {
    case MathOp::log: result = std::log(a); break;
    case MathOp::exp: result = std::exp(a); break;
    case MathOp::pow: result = std::pow(a, b); break;
    case MathOp::cos: result = std::cos(a); break;
    case MathOp::sin: result = std::sin(a); break;
    default: throw std::runtime_error("unsupported_math_operation");
    }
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

inline constexpr auto cos_nid = "2WE3BTYVwKM";
inline bool cos_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, cos_nid);
}
inline constexpr auto sin_nid = "H8ya2H00jbI";
inline bool sin_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, sin_nid);
}

inline float guest_fmodf(float value, float divisor) {
    if (!std::isfinite(value) || !std::isfinite(divisor) || !divisor)
        throw std::runtime_error("unsupported_fmodf_arguments");
    return std::fmod(value, divisor);
}

inline float guest_remainderf(float value, float divisor) {
    if (!std::isfinite(value) || !std::isfinite(divisor) || !divisor)
        throw std::runtime_error("unsupported_remainderf_arguments");
    return std::remainder(value, divisor);
}
}
