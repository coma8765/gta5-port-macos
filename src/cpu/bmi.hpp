#pragma once

#include "vector.hpp"

namespace ps5::cpu {
// Intel SDM vol. 2, BEXTR (VEX.LZ.0F38.W0 F7 /r). Unicorn 2.1.4
// drops bit 31 for length >= 32 and can shift in high register bits.
// For BZHI r64 (VEX.LZ.0F38.W1 F5 /r) it sets CF at 63 and
// drops bit 63 even for indices >= 64.
// Unicorn also inverts CF for register BLSI r32.
// Intercept both translated instructions and invalid-instruction retries.
inline VectorStep bmi_step(uc_engine* uc, auto& memory, uint64_t pc, unsigned decoded_size = 0) {
    constexpr VectorStep delegate{0, {}, nullptr};
    if (decoded_size && decoded_size != 5 && decoded_size != 6) return delegate;
    std::array<uint8_t, 6> op{};
    if (memory.fetch(pc, std::span(op).first(5)) != CopyResult::ok ||
        op[0] != 0xc4 || (op[1] & 31) != 2 || (op[2] & 3)) return delegate;
    const bool bzhi = op[3] == 0xf5 && (op[2] & 128) && op[4] >= 0xc0;
    const bool blsi = op[3] == 0xf3 && !(op[2] & 128) && (op[4] & 0xf8) == 0xd8;
    if (!bzhi && !blsi && (op[3] != 0xf7 || (op[2] & 128))) return delegate;
    if (op[2] & 4) return {}; // VEX.L=1 is reserved.
    const unsigned mod = op[4] >> 6;
    const bool direct = mod == 3;
    if (!direct && (mod != 1 || (op[4] & 7) == 4)) return delegate; // Only base + disp8, no SIB.
    const unsigned size = direct ? 5 : 6;
    if (decoded_size && decoded_size != size) return delegate;
    if (pc > UINT64_MAX - size || (!direct && memory.fetch(pc, op) != CopyResult::ok)) return {};

    constexpr int regs[]{UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
                         UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
                         UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
                         UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15};
    const int src = regs[(op[4] & 7) | ((~op[1] & 0x20) >> 2)];
    const int dst = regs[((op[4] >> 3) & 7) | ((~op[1] & 0x80) >> 4)];
    const int selector = regs[(~op[2] & 0x78) >> 3];
    uint64_t operand{}, control{};
    uint32_t flags{};
    if (uc_reg_read(uc, src, &operand) != UC_ERR_OK ||
        (!blsi && uc_reg_read(uc, selector, &control) != UC_ERR_OK) ||
        uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK) return {};
    if (!direct) {
        const uint64_t address = operand + static_cast<int8_t>(op[5]);
        std::array<uint8_t, 4> bytes{};
        const auto status = memory.read(address, bytes);
        if (status != CopyResult::ok)
            return {0, address, status == CopyResult::protected_access ? "read_protected" : "read_unmapped"};
        operand = std::bit_cast<uint32_t>(bytes);
    }
    const unsigned start = control & 255;
    uint64_t result;
    if (blsi) {
        const auto source = uint32_t(operand);
        result = source & -source;
        flags = (flags & ~0x8d5u) | (source ? 1u : 0x40u) | ((result >> 31) ? 0x80u : 0u);
    } else if (bzhi) {
        result = start >= 64 ? operand : operand & ~(UINT64_MAX << start);
        // Keep the checked BMI convention of clearing undefined PF and AF.
        flags = (flags & ~0x8d5u) | (start >= 64) | (result ? 0u : 0x40u) |
                ((result >> 63) ? 0x80u : 0u);
    } else {
        const unsigned length = std::min<unsigned>((control >> 8) & 255, 32);
        const uint64_t mask = (uint64_t{1} << length) - 1;
        result = start < 32 ? (uint32_t(operand) >> start) & mask : 0;
        // Clear OF and CF, set ZF from the result. Leave undefined flags alone.
        flags = (flags & ~0x841u) | (result ? 0u : 0x40u);
    }
    if (uc_reg_write(uc, blsi ? selector : dst, &result) != UC_ERR_OK ||
        uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK) return {};
    return {pc + size};
}
}
