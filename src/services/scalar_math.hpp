#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"
#include <array>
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

enum class FloatMathOp { log2, exp2, ldexp, atan2, asin, atan, frexp, sincos };

struct FloatMathImport {
    std::string_view nid;
    FloatMathOp operation;
    bool (*matches)(const loader::Binding&, uint64_t);
};

template <const char* Nid> inline bool float_math_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, Nid);
}

inline constexpr char log2f_nid[] = "hsi9drzHR2k", exp2f_nid[] = "wuAQt-j+p4o", ldexpf_nid[] = "kn0yiYeExgA";
inline constexpr char atan2f_nid[] = "EH-x713A99c", asinf_nid[] = "GZWjF-YIFFk", atanf_nid[] = "weDug8QD-lE";
inline constexpr char frexpf_nid[] = "aaDMGGkXFxo", sincosf_nid[] = "pztV4AF18iI";
inline constexpr std::array float_math_imports{
    FloatMathImport{log2f_nid, FloatMathOp::log2, float_math_binding<log2f_nid>},
    FloatMathImport{exp2f_nid, FloatMathOp::exp2, float_math_binding<exp2f_nid>},
    FloatMathImport{ldexpf_nid, FloatMathOp::ldexp, float_math_binding<ldexpf_nid>},
    FloatMathImport{atan2f_nid, FloatMathOp::atan2, float_math_binding<atan2f_nid>},
    FloatMathImport{asinf_nid, FloatMathOp::asin, float_math_binding<asinf_nid>},
    FloatMathImport{atanf_nid, FloatMathOp::atan, float_math_binding<atanf_nid>},
    FloatMathImport{frexpf_nid, FloatMathOp::frexp, float_math_binding<frexpf_nid>},
    FloatMathImport{sincosf_nid, FloatMathOp::sincos, float_math_binding<sincosf_nid>},
};

inline float guest_float_math(FloatMathOp operation, float value, float second, uint64_t edi) {
    if (!std::isfinite(value) || (operation == FloatMathOp::log2 && value <= 0) ||
        (operation == FloatMathOp::asin && std::abs(value) > 1) ||
        (operation == FloatMathOp::atan2 && !std::isfinite(second)))
        throw std::runtime_error("unsupported_float_math_arguments");
    float result{};
    switch (operation) {
    case FloatMathOp::log2: result = std::log2(value); break;
    case FloatMathOp::exp2: result = std::exp2(value); break;
    case FloatMathOp::ldexp: result = std::ldexp(value, std::bit_cast<int32_t>(uint32_t(edi))); break;
    case FloatMathOp::atan2: result = std::atan2(value, second); break;
    case FloatMathOp::asin: result = std::asin(value); break;
    case FloatMathOp::atan: result = std::atan(value); break;
    default: throw std::runtime_error("unsupported_float_math_operation");
    }
    if (!std::isfinite(result)) throw std::runtime_error("unsupported_float_math_result");
    return result;
}

inline float guest_frexpf(cpu::GuestMemory& memory, float value, uint64_t exponent_out) {
    if (!std::isfinite(value)) throw std::runtime_error("unsupported_frexpf_argument");
    int exponent{};
    const float fraction = std::frexp(value, &exponent);
    const auto result = std::bit_cast<std::array<uint8_t, 4>>(static_cast<int32_t>(exponent));
    if (!exponent_out || memory.write(exponent_out, result) != cpu::CopyResult::ok)
        throw std::runtime_error("frexpf_write_denied");
    return fraction;
}

inline void guest_sincosf(cpu::GuestMemory& memory, float value, uint64_t sin_out, uint64_t cos_out) {
    if (!std::isfinite(value)) throw std::runtime_error("unsupported_sincosf_argument");
    // The verified callers supply adjacent float locals. Publish the pair
    // as one checked write so either inaccessible output leaves both intact.
    const bool sine_first = sin_out < cos_out;
    const auto first = sine_first ? sin_out : cos_out;
    const auto second = sine_first ? cos_out : sin_out;
    if (!first || second - first != sizeof(float))
        throw std::runtime_error("unsupported_sincosf_outputs");
    const float sine = std::sin(value), cosine = std::cos(value);
    const auto result = std::bit_cast<std::array<uint8_t, 8>>(
        sine_first ? std::array{sine, cosine} : std::array{cosine, sine});
    if (memory.write(first, result) != cpu::CopyResult::ok)
        throw std::runtime_error("sincosf_write_denied");
}

// AnyPS5 7251c7a8 libc/src/Math.cpp:2723,2758,2827. The two stores
// have independent destinations. Model x - x for nonfinite inputs by
// quieting NaNs in place and using x86's indefinite result for infinity.
inline void scoped_sincosf(cpu::GuestMemory& memory, float value, uint64_t sin_out, uint64_t cos_out) {
    const bool sine_first = sin_out < cos_out;
    const auto first = sine_first ? sin_out : cos_out;
    const auto second = sine_first ? cos_out : sin_out;
    if (!first || second > UINT64_MAX - 3 || second - first < sizeof(float))
        throw std::runtime_error("unsupported_sincosf_outputs");
    const auto bits = std::bit_cast<uint32_t>(value);
    const auto magnitude = bits & 0x7fffffffu;
    uint32_t sine = bits, cosine = 0x3f800000u;
    if (magnitude >= 0x7f800000u) {
        sine = cosine = magnitude == 0x7f800000u ? 0xffc00000u : bits | 0x00400000u;
    } else if (magnitude) {
        sine = std::bit_cast<uint32_t>(std::sin(value));
        cosine = std::bit_cast<uint32_t>(std::cos(value));
    }
    using Bytes = std::array<uint8_t, 4>;
    if (second - first == sizeof(float)) {
        const auto pair = sine_first ? std::array{sine, cosine} : std::array{cosine, sine};
        if (memory.write(first, std::bit_cast<std::array<uint8_t, 8>>(pair)) != cpu::CopyResult::ok)
            throw std::runtime_error("sincosf_write_denied");
        return;
    }
    Bytes prior{};
    if (memory.read(sin_out, prior) != cpu::CopyResult::ok ||
        memory.write(sin_out, std::bit_cast<Bytes>(sine)) != cpu::CopyResult::ok)
        throw std::runtime_error("sincosf_write_denied");
    if (memory.write(cos_out, std::bit_cast<Bytes>(cosine)) != cpu::CopyResult::ok) {
        if (memory.write(sin_out, prior) != cpu::CopyResult::ok)
            throw std::runtime_error("sincosf_rollback_failed");
        throw std::runtime_error("sincosf_write_denied");
    }
}
}
