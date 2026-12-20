#pragma once

#include "bmi.hpp"

#include <array>
#include <cfenv>
#include <cmath>
#include <cstdint>

namespace ps5::cpu {
// Unicorn 2.1.4 executes two-byte VEX VDIVSS and VADDSS as SSE, ignoring
// VEX.vvvv. Correct the register form at the instruction boundary. Guest
// memory operands and other instruction lengths remain with the backend.
inline bool correct_scalar(uc_engine* uc, uint64_t pc, const std::array<uint8_t, 4>& op) {
    const unsigned dst = ((op[3] >> 3) & 7) | ((~op[1] & 128) >> 4);
    const unsigned lhs = (~op[1] & 120) >> 3;
    const unsigned rhs = op[3] & 7;
    // VADDSS must clear YMMH even when the two-operand arithmetic happens
    // to agree with SSE. Keep the original VDIVSS delegation unchanged.
    if (op[2] == 0x5e && dst == lhs) return true;

    // Only masked, nearest-even arithmetic on normal inputs or zeros
    // is qualified. Preserve source lanes 1..3 and clear YMMH.
    uint32_t mxcsr{};
    std::array<float, 8> result{};
    std::array<float, 4> second{};
    if (uc_reg_read(uc, UC_X86_REG_MXCSR, &mxcsr) != UC_ERR_OK ||
        (mxcsr & ~63u) != 0x1f80 || std::fegetround() != FE_TONEAREST ||
        uc_reg_read(uc, UC_X86_REG_XMM0 + lhs, result.data()) != UC_ERR_OK ||
        uc_reg_read(uc, UC_X86_REG_XMM0 + rhs, second.data()) != UC_ERR_OK ||
        (!std::isnormal(result[0]) && result[0] != 0)) return false;
    const float a = result[0], b = second[0];
    if (op[2] == 0x58) {
        if (!std::isnormal(b) && b != 0) return false;
        result[0] = a + b;
        if (!std::isnormal(result[0]) && result[0] != 0) return false;
        // Subtract the larger operand from the rounded result. Even a
        // small addend lost in a binary64 sum must set precision.
        const bool first = std::abs(a) >= std::abs(b);
        if (double(result[0]) - (first ? a : b) != (first ? b : a)) mxcsr |= 0x20;
    } else {
        if (!std::isnormal(b)) return false;
        result[0] = a / b;
        if (a != 0 && !std::isnormal(result[0])) return false;
        if (double(result[0]) * b != a) mxcsr |= 0x20;
    }
    auto next = pc + op.size();
    return uc_reg_write(uc, UC_X86_REG_MXCSR, &mxcsr) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_YMM0 + dst, result.data()) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RIP, &next) == UC_ERR_OK;
}

// Unicorn may decode VEX instructions as legacy SSE and silently ignore
// operands or upper-lane clearing. Intercept the same qualified encodings
// as the invalid-instruction fallback when the backend already decoded one.
inline VectorStep correct_vex(uc_engine* uc, auto& memory, uint64_t pc, uint32_t size, bool accelerated=false) {
    constexpr VectorStep delegate{0, {}, nullptr};
    std::array<uint8_t, 4> op{};
    if (memory.fetch(pc, std::span(op).first(std::min<size_t>(size, op.size()))) != CopyResult::ok) return {};
    if (op[0] != 0xc5 && op[0] != 0xc4) return delegate;
    if (size == 4 && op[0] == 0xc5 && (op[1] & 7) == 2 && op[3] >= 0xc0 &&
        (op[2] == 0x5e || op[2] == 0x58)) {
        if (!correct_scalar(uc, pc, op))
            return {0, {}, op[2] == 0x58 ? "unsupported_vaddss" : "unsupported_vdivss"};
        return delegate;
    }
    if (op[0] == 0xc4 && op[3] == 0xf7) return bmi_step(uc, memory, pc, size);
    return vector_step(uc, memory, pc, size, accelerated);
}
}
