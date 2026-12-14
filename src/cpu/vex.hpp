#pragma once

#include "bmi.hpp"

#include <array>
#include <cfenv>
#include <cmath>
#include <cstdint>

namespace ps5::cpu {
// Unicorn 2.1.4 executes two-byte VEX VDIVSS as legacy DIVSS, ignoring
// VEX.vvvv. Correct the register form at the instruction boundary. Guest
// memory operands and other instruction lengths remain with the backend.
inline bool correct_divide(uc_engine* uc, uint64_t pc, const std::array<uint8_t, 4>& op) {
    const unsigned dst = ((op[3] >> 3) & 7) | ((~op[1] & 128) >> 4);
    const unsigned lhs = (~op[1] & 120) >> 3;
    const unsigned rhs = op[3] & 7;
    if (dst == lhs) return true;

    // Only masked, nearest-even arithmetic on finite normal inputs (or a
    // zero numerator) is qualified. Preserve source lanes 1..3, clear YMMH.
    uint32_t mxcsr{};
    std::array<float, 8> result{};
    std::array<float, 4> divisor{};
    if (uc_reg_read(uc, UC_X86_REG_MXCSR, &mxcsr) != UC_ERR_OK ||
        (mxcsr & ~63u) != 0x1f80 || std::fegetround() != FE_TONEAREST ||
        uc_reg_read(uc, UC_X86_REG_XMM0 + lhs, result.data()) != UC_ERR_OK ||
        uc_reg_read(uc, UC_X86_REG_XMM0 + rhs, divisor.data()) != UC_ERR_OK ||
        (!std::isnormal(result[0]) && result[0] != 0) || !std::isnormal(divisor[0])) return false;
    auto numerator = result[0];
    result[0] /= divisor[0];
    if (numerator != 0 && !std::isnormal(result[0])) return false;
    if (double(result[0]) * divisor[0] != numerator) mxcsr |= 0x20; // inexact
    auto next = pc + op.size();
    return uc_reg_write(uc, UC_X86_REG_MXCSR, &mxcsr) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_YMM0 + dst, result.data()) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RIP, &next) == UC_ERR_OK;
}

// Unicorn may decode VEX instructions as legacy SSE and silently ignore
// operands or upper-lane clearing. Intercept the same qualified encodings
// as the invalid-instruction fallback when the backend already decoded one.
inline VectorStep correct_vex(uc_engine* uc, auto& memory, uint64_t pc, uint32_t size) {
    constexpr VectorStep delegate{0, {}, nullptr};
    std::array<uint8_t, 4> op{};
    if (memory.fetch(pc, std::span(op).first(std::min<size_t>(size, op.size()))) != CopyResult::ok) return {};
    if (op[0] != 0xc5 && op[0] != 0xc4) return delegate;
    if (size == 4 && op[0] == 0xc5 && (op[1] & 7) == 2 && op[2] == 0x5e && op[3] >= 0xc0) {
        if (!correct_divide(uc, pc, op)) return {0, {}, "unsupported_vdivss"};
        return delegate;
    }
    if (op[0] == 0xc4 && op[3] == 0xf7) return bmi_step(uc, memory, pc, size);
    return vector_step(uc, memory, pc, size);
}
}
