#pragma once

#include "fex_operand.hpp"
#include "vector.hpp"

namespace ps5::cpu {
// Unicorn 2.1.4 drops the top bit on full-width BEXTR and BZHI,
// sets BZHI carry one index too early and inverts CF for BLSI.
// Intercept both translated instructions and invalid-instruction retries.
inline VectorStep bmi_step(uc_engine* uc, auto& memory, uint64_t pc, unsigned decoded_size = 0) {
    constexpr VectorStep delegate{0, {}, nullptr};
    std::array<uint8_t, 10> op{}; // VEX3, opcode, ModRM, SIB, disp32.
    if (decoded_size && (decoded_size < 5 || decoded_size > op.size())) return delegate;
    auto fetch = [&](unsigned n) { return memory.fetch(pc, std::span(op).first(n)) == CopyResult::ok; };
    if (!fetch(decoded_size ? decoded_size : 5)) return delegate;
    constexpr int regs[]{UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
                         UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
                         UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
                         UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15};
    // Unicorn rejects ADCX and ADOX. Each uses a separate carry
    // chain and preserves all other arithmetic flags.
    if (op[0] == 0x66 || op[0] == 0xf3) {
        const unsigned rex = (op[1] & 0xf0) == 0x40 ? op[1] : 0;
        const unsigned i = rex ? 2 : 1;
        const unsigned size = i + 4;
        if (op[i] != 0x0f || op[i+1] != 0x38 || op[i+2] != 0xf6 ||
            (decoded_size && decoded_size != size)) return delegate;
        if (!decoded_size && rex && !fetch(size)) return delegate;
        const auto mr = op[i+3];
        if (mr < 0xc0 || pc > UINT64_MAX - size) return delegate;
        const auto dst = regs[((mr >> 3) & 7) | ((rex & 4) << 1)];
        const auto src = regs[(mr & 7) | ((rex & 1) << 3)];
        uint64_t x{}, y{};
        uint32_t flags{};
        if (uc_reg_read(uc, dst, &x) != UC_ERR_OK || uc_reg_read(uc, src, &y) != UC_ERR_OK ||
            uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK) return {};
        const auto mask = op[0] == 0x66 ? 1u : 0x800u;
        const bool carry = flags & mask;
        if (!(rex & 8)) {
            x = uint32_t(x);
            y = uint32_t(y);
        }
        uint64_t result = x + y + carry;
        if (!(rex & 8)) result = uint32_t(result);
        flags = (flags & ~mask) | ((result < x || (result == x && carry)) ? mask : 0);
        if (uc_reg_write(uc, dst, &result) != UC_ERR_OK ||
            uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK) return {};
        return {pc + size};
    }
    if (op[0] != 0xc4 || (op[1] & 31) != 2 || (op[2] & 3)) return delegate;
    const bool bzhi = op[3] == 0xf5;
    const bool blsi = op[3] == 0xf3 && (op[4] & 0x38) == 0x18;
    if (!bzhi && !blsi && op[3] != 0xf7) return delegate;
    if (op[2] & 4) return {}; // VEX.L=1 is reserved.
    const bool direct = op[4] >= 0xc0;
    const unsigned bits = op[2] & 128 ? 64 : 32;
    const auto rex = (~op[1] >> 5) & 7;
    // A SIB escape changes the displacement size. Determine the exact
    // length before fetching the rest, even on an invalid-instruction retry.
    unsigned size = decoded_size ? decoded_size : 5;
    if (direct && size != 5) return delegate;
    if (!direct && !decoded_size) {
        if ((op[4] & 7) == 4 && !fetch(6)) return {};
        size = decode_address(op, 4, rex, {}).length;
        if (!size || (size > 5 && !fetch(size))) return {};
    }
    if (pc > UINT64_MAX - size) return {};

    const int src = regs[(op[4] & 7) | ((~op[1] & 0x20) >> 2)];
    const int dst = regs[((op[4] >> 3) & 7) | ((~op[1] & 0x80) >> 4)];
    const int selector = regs[(~op[2] & 0x78) >> 3];
    uint64_t operand{}, control{};
    uint32_t flags{};
    if ((!blsi && uc_reg_read(uc, selector, &control) != UC_ERR_OK) ||
        uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK) return {};
    if (direct) {
        if (uc_reg_read(uc, src, &operand) != UC_ERR_OK) return {};
        if (bits == 32) operand = uint32_t(operand);
    } else {
        const auto recipe = decode_address(std::span(op).first(size), 4, rex, {});
        if (recipe.length != size) return delegate;
        uint64_t values[16]{};
        for (auto index : {recipe.base, recipe.index})
            if (index != FexOperand::none && uc_reg_read(uc, regs[index], &values[index]) != UC_ERR_OK) return {};
        const auto address = recipe.address(values, pc);
        std::array<uint8_t, 8> bytes{};
        const auto status = memory.read(address, std::span(bytes).first(bits / 8));
        if (status != CopyResult::ok)
            return {0, address, status == CopyResult::protected_access ? "read_protected" : "read_unmapped"};
        operand = std::bit_cast<uint64_t>(bytes);
    }
    const unsigned start = control & 255;
    uint64_t result;
    if (blsi) {
        result = operand & -operand;
        flags = (flags & ~0x8d5u) | (operand ? 1u : 0x40u) | ((result >> (bits - 1)) ? 0x80u : 0u);
    } else if (bzhi) {
        result = start >= bits ? operand : operand & ~(UINT64_MAX << start);
        // Keep the checked BMI convention of clearing undefined PF and AF.
        flags = (flags & ~0x8d5u) | (start >= bits) | (result ? 0u : 0x40u) |
                ((result >> (bits - 1)) ? 0x80u : 0u);
    } else {
        const unsigned length = (control >> 8) & 255;
        const uint64_t mask = length >= bits ? UINT64_MAX : (uint64_t{1} << length) - 1;
        result = start < bits ? (operand >> start) & mask : 0;
        // Clear OF and CF, set ZF from the result. Leave undefined flags alone.
        flags = (flags & ~0x841u) | (result ? 0u : 0x40u);
    }
    if (uc_reg_write(uc, blsi ? selector : dst, &result) != UC_ERR_OK ||
        uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK) return {};
    return {pc + size};
}
}
