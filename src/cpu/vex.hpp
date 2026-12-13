#pragma once

#include "vector.hpp"

#include <array>
#include <cfenv>
#include <cmath>
#include <cstdint>

namespace ps5::cpu {
// Unicorn 2.1.4 executes two-byte VEX VDIVSS as legacy DIVSS, ignoring
// VEX.vvvv. Correct the register form at the instruction boundary. Guest
// memory operands and other instruction lengths remain with the backend.
inline bool correct_vex(uc_engine* uc, GuestMemory& memory, uint64_t pc, uint32_t size) {
    std::array<uint8_t, 4> op{};
    if (uc_mem_read(uc, pc, op.data(), size) != UC_ERR_OK) return false;
    if (op[0] != 0xc5) return true;
    // Legacy translations may leave the upper half of the YMM register
    // intact or ignore VEX.vvvv. Resolve only the qualified register forms.
    if ((size == 3 && op[1] == 0xf8 && op[2] == 0x77) ||
        (size == 4 && op[3] >= 0xc0 && ((op[2] == 0x57 && (op[1] & 3) == 0) ||
                                       (op[2] == 0x76 && (op[1] & 3) == 1)))) {
        auto step = vector_step(uc, memory, pc);
        return step.next && uc_reg_write(uc, UC_X86_REG_RIP, &step.next) == UC_ERR_OK;
    }
    if (op[0] != 0xc5 || (op[1] & 7) != 2 || op[2] != 0x5e || op[3] < 0xc0) return true;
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
}
