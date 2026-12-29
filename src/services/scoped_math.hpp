#pragma once

#include "cpu/round_integral.hpp"
#include "ps5/cpu.hpp"

#include <bit>
#include <cmath>
#include <string_view>

namespace ps5::services {
// AnyPS5 7251c7a8 libc/src/Math.cpp, powf_nid_postfix. The scoped
// finite-result path includes signed zero and negative integer powers.
inline float scoped_powf(float base, float exponent) {
    if (!std::isfinite(base) || !std::isfinite(exponent) ||
        (base == 0 && exponent < 0) || (base < 0 && exponent != std::trunc(exponent)))
        throw std::runtime_error("unsupported_powf_arguments");
    const float result = std::pow(base, exponent);
    if (!std::isfinite(result)) throw std::runtime_error("unsupported_powf_result");
    return result;
}

// Use the guest's rounding control and DAZ with precision suppressed.
// A signaling NaN requires an invalid exception we cannot deliver here.
inline float scoped_nearbyintf(float x, uint32_t mxcsr) {
    uint32_t flags{};
    const auto bits = cpu::detail::round_integral(std::bit_cast<uint32_t>(x),
        (mxcsr >> 13) & 3, mxcsr & 0x40, true, flags);
    if (flags) throw std::runtime_error("unsupported_math_argument");
    return std::bit_cast<float>(bits);
}

// ps5rs 6122a08e libc.txt. asin, acos, atan, tan, log10, exp2, followed by
// __isnan, __isfinite, __isnanf, __isfinitef, __isinff and __signbit.
// AnyPS5 libc: nearbyintf.
inline constexpr std::array<std::string_view, 13> scoped_math_nids{
    "7Ly52zaL44Q", "JBcgYuW8lPU", "OXmauLdQ8kY", "T7uyNqP7vQA", "WuMbPBKN1TU", "dnaeGXbjP6E",
    "GfxAp9Xyiqs", "dhK16CKwhQg", "lA94ZgT+vMM", "Q8pvJimUWis", "rDMyAf1Jhug", "Rw4J-22tu1U",
    "c+4r-T-tEIc"
};

// AnyPS5 7251c7a8 libc/src/Math.cpp:1212-1226,5767-5777,6255-6257.
// Predicates return an int in EAX. Classify raw bits, including signed
// zero and signaling NaNs, without modifying the guest's XMM argument.
inline uint64_t scoped_math(std::string_view nid, cpu::Engine& engine, unsigned thread,
                            const cpu::Registers& regs) {
    const auto& [arc_sin, arc_cos, arc_tan, tangent, decimal_log, binary_exp,
                 nan64, finite64, nan32, finite32, inf32, sign64, nearby32] = scoped_math_nids;
    if (nid == nearby32) {
        const auto mxcsr = engine.jump_state(thread).mxcsr;
        engine.set_scalar_result(thread, scoped_nearbyintf(engine.scalar_args(thread)[0], mxcsr));
        return regs.rax;
    }
    if (nid == nan32 || nid == finite32 || nid == inf32) {
        const auto magnitude = std::bit_cast<uint32_t>(engine.scalar_args(thread)[0]) & 0x7fffffffu;
        if (nid == nan32) return magnitude > 0x7f800000u;
        if (nid == finite32) return magnitude < 0x7f800000u;
        return magnitude == 0x7f800000u;
    }
    if (nid == nan64 || nid == finite64 || nid == sign64) {
        const auto raw = std::bit_cast<uint64_t>(engine.double_arg(thread));
        if (nid == sign64) return (raw >> 63) * 0x8000;
        const auto magnitude = raw & 0x7fffffffffffffffull;
        if (nid == nan64) return magnitude > 0x7ff0000000000000ull;
        return magnitude < 0x7ff0000000000000ull;
    }
    if (nid != arc_sin && nid != arc_cos && nid != arc_tan && nid != tangent &&
        nid != decimal_log && nid != binary_exp) throw std::runtime_error("unsupported_scoped_math");

    // As in guest_math, provide finite host-libm results only. No guest
    // errno or floating-point exception emulation for exceptional inputs.
    const double x = engine.double_arg(thread);
    if (!std::isfinite(x) || ((nid == arc_sin || nid == arc_cos) && std::abs(x) > 1.) ||
        (nid == decimal_log && x <= 0.)) throw std::runtime_error("unsupported_math_argument");
    double result;
    if (nid == arc_sin) result = std::asin(x);
    else if (nid == arc_cos) result = std::acos(x);
    else if (nid == arc_tan) result = std::atan(x);
    else if (nid == tangent) result = std::tan(x);
    else if (nid == decimal_log) result = std::log10(x);
    else result = std::exp2(x);
    if (!std::isfinite(result)) throw std::runtime_error("unsupported_math_result");
    engine.set_double_result(thread, result);
    return regs.rax;
}
}
