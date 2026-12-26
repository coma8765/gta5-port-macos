#pragma once

// Included inside ps5::cpu after fused_scalar and fma213_nonfinite.
inline const char* packed_double(uint8_t opcode, const std::array<uint32_t, 8>& left,
                                 const std::array<uint32_t, 8>& rhs, std::array<uint32_t, 8>& value,
                                 uint32_t& mxcsr, bool accelerated, bool wide, bool scoped = false) {
    if (opcode != 0x58 && opcode != 0x59 && opcode != 0x5c) return "unsupported_packed_double";
    if ((mxcsr & ~(scoped ? 0x807fu : 63u)) != 0x1f80) return "unsupported_packed_double_mxcsr";

    using Lanes = std::array<uint64_t, 4>;
    auto a = std::bit_cast<Lanes>(left);
    auto b = std::bit_cast<Lanes>(rhs);
    Lanes result{};
    auto status = mxcsr;
    constexpr uint64_t sign = uint64_t{1} << 63;
    constexpr uint64_t one = std::bit_cast<uint64_t>(1.0);
    const bool multiply = opcode == 0x59;
    const uint64_t flip = opcode == 0x5c ? sign : 0;
    for (unsigned i = 0; i < (wide ? 4u : 2u); ++i) {
        const auto prior = status;
        const bool modes = prepare_scoped_fp(scoped, status, a[i], b[i]);
        // Keep source order for NaN selection before applying subtraction.
        // A zero matching the product's sign preserves signed zero in MULPD.
        uint64_t factor = multiply ? b[i] : one;
        const uint64_t addend = multiply ? (a[i] ^ b[i]) & sign : b[i];
        if (!fma213_nonfinite(factor, a[i], addend, status, uint64_t{}, flip) &&
            !fused_scalar(factor, a[i], addend ^ flip, status, accelerated))
            return "packed_double_host_environment_failed";
        if (modes) finish_scoped_fp(factor, status, prior);
        result[i] = factor;
    }
    // Commit only active-lane exceptions and clear the unused VEX.128 upper half.
    value = std::bit_cast<std::array<uint32_t, 8>>(result);
    mxcsr = status;
    return nullptr;
}

// VDIVSD with masked exceptions and round-to-nearest-even. Handle NaNs
// as bits so the host cannot select a different payload or invalid result.
inline bool divide_binary64(uint64_t& x, uint64_t y, uint32_t& status) {
#pragma STDC FENV_ACCESS ON
    constexpr uint64_t sign = uint64_t{1} << 63;
    constexpr uint64_t inf = 0x7ff0000000000000ull, quiet = uint64_t{1} << 51;
    constexpr uint64_t normal = uint64_t{1} << 52;
    const auto a = x & ~sign, b = y & ~sign;
    const auto result_sign = (x ^ y) & sign;
    if (a > inf || b > inf) {
        if ((a > inf && !(x & quiet)) || (b > inf && !(y & quiet))) status |= 1;
        x = (a > inf ? x : y) | quiet;
    } else if ((!a && !b) || (a == inf && b == inf)) {
        status |= 1;
        x = sign | inf | quiet;
    } else if (!b) {
        if (a != inf) status |= 4;
        x = result_sign | inf;
    } else {
        if ((a && a < normal) || b < normal) status |= 2;
        std::fenv_t saved;
        if (std::fegetenv(&saved) || std::fesetenv(FE_DFL_ENV)) return false;
        const double left = std::bit_cast<double>(x), right = std::bit_cast<double>(y);
        const double quotient = left / right;
        const auto flags = std::fetestexcept(FE_OVERFLOW | FE_INEXACT);
        constexpr double minimum = std::numeric_limits<double>::min();
        bool tiny = std::fabs(quotient) < minimum;
        if ((flags & FE_INEXACT) && std::fabs(quotient) == minimum)
            tiny = std::fabs((2 * left) / right) < 2 * minimum;
        if (std::fesetenv(&saved)) return false;
        if (flags & FE_OVERFLOW) status |= 8;
        if (flags & FE_INEXACT) status |= tiny ? 48 : 32;
        x = std::bit_cast<uint64_t>(quotient);
    }
    return true;
}

inline const char* scalar_binary64(uint8_t opcode, uint64_t& left, uint64_t right,
                                   uint32_t& status, bool accelerated, bool scoped = false) {
    const auto prior = status;
    const bool modes = prepare_scoped_fp(scoped, status, left, right);
    if (opcode == 0x5e) {
        if (!divide_binary64(left, right, status)) return "double_host_environment_failed";
    } else if (opcode == 0x59) {
        if (!multiply_scalar(left, right, status, accelerated)) return "unsupported_vmulsd";
    } else if (opcode == 0x58 || opcode == 0x5c) {
        const uint64_t flip = opcode == 0x5c ? uint64_t{1} << 63 : 0;
        uint64_t sum = std::bit_cast<uint64_t>(1.0);
        if (!fma213_nonfinite(sum, left, right, status, uint64_t{}, flip) &&
            !fused_scalar(sum, left, right ^ flip, status, accelerated))
            return "double_host_environment_failed";
        left = sum;
    } else return "unsupported_scalar_double";
    if (modes) finish_scoped_fp(left, status, prior);
    return nullptr;
}

// VCVTTSD2SI always truncates, regardless of RC. Work on bits to avoid
// out-of-range host casts. Invalid inputs return the signed integer indefinite.
inline uint64_t truncate_binary64(uint64_t bits, bool quad, uint32_t& status) {
    const bool negative = bits >> 63;
    const unsigned width = quad ? 64 : 32;
    const uint64_t limit = uint64_t{1} << (width - 1);
    const auto exponent = int((bits >> 52) & 2047) - 1023;
    const auto fraction = bits & ((uint64_t{1} << 52) - 1);
    if (exponent < 0) {
        if (exponent != -1023 || (fraction && !(status & 0x40))) status |= 32;
        return 0;
    }
    if (exponent >= int(width)) {
        status |= 1;
        return limit;
    }
    const auto significand = fraction | (uint64_t{1} << 52);
    const auto magnitude = exponent >= 52 ? significand << (exponent - 52) : significand >> (52 - exponent);
    if (magnitude > limit || (magnitude == limit && !negative)) {
        status |= 1;
        return limit;
    }
    if (exponent < 52 && (magnitude << (52 - exponent)) != significand) status |= 32;
    const uint64_t result = negative ? 0 - magnitude : magnitude;
    return quad ? result : uint32_t(result);
}
