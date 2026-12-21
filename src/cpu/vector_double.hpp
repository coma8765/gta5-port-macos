#pragma once

// Included inside ps5::cpu after fused_scalar and fma213_nonfinite.
inline const char* packed_double(uint8_t opcode, const std::array<uint32_t, 8>& left,
                                 const std::array<uint32_t, 8>& rhs, std::array<uint32_t, 8>& value,
                                 uint32_t& mxcsr, bool accelerated, bool wide) {
    if (opcode != 0x58 && opcode != 0x59 && opcode != 0x5c) return "unsupported_packed_double";
    if ((mxcsr & ~63u) != 0x1f80) return "unsupported_packed_double_mxcsr";

    using Lanes = std::array<uint64_t, 4>;
    const auto a = std::bit_cast<Lanes>(left);
    const auto b = std::bit_cast<Lanes>(rhs);
    Lanes result{};
    auto status = mxcsr;
    constexpr uint64_t sign = uint64_t{1} << 63;
    constexpr uint64_t one = std::bit_cast<uint64_t>(1.0);
    const bool multiply = opcode == 0x59;
    const uint64_t flip = opcode == 0x5c ? sign : 0;
    for (unsigned i = 0; i < (wide ? 4u : 2u); ++i) {
        // Keep source order for NaN selection before applying subtraction.
        // A zero matching the product's sign preserves signed zero in MULPD.
        uint64_t factor = multiply ? b[i] : one;
        const uint64_t addend = multiply ? (a[i] ^ b[i]) & sign : b[i];
        if (!fma213_nonfinite(factor, a[i], addend, status, uint64_t{}, flip) &&
            !fused_scalar(factor, a[i], addend ^ flip, status, accelerated))
            return "packed_double_host_environment_failed";
        result[i] = factor;
    }
    // Commit only active-lane exceptions and clear the unused VEX.128 upper half.
    value = std::bit_cast<std::array<uint32_t, 8>>(result);
    mxcsr = status;
    return nullptr;
}
