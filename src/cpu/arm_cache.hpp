#pragma once
#include "fex_operand.hpp"
#include "vector.hpp"

namespace ps5::cpu {
// A cached page can end inside a prefix. Keep partial candidates until
// the exact instruction can be fetched with execute permissions.
inline bool possible_cache(const uint8_t* p, size_t n) {
    if (!n) return false;
    const bool wb = p[0] == 0x66;
    unsigned i = wb || p[0] == 0x67;
    if (i < n && (p[i] & 0xf0) == 0x40) ++i;
    if (i == n) return true;
    if (p[i++] != 0x0f) return false;
    if (i == n) return true;
    if (p[i] == 0x01) return i + 1 == n || p[i+1] == 0xfc;
    return p[i] == 0xae && (i + 1 == n ||
           (p[i+1] < 0xc0 && (p[i+1] & 0x38) == (wb ? 0x30 : 0x38)));
}

// Unicorn silently skips CLFLUSH permission checks and rejects CLWB and
// CLZERO. Handle both a decoded instruction and an invalid-instruction retry.
inline VectorStep cache_step(uc_engine* uc, auto& memory, uint64_t pc, unsigned size = 0) {
    constexpr VectorStep delegate{0, {}, nullptr};
    std::array<uint8_t, 10> op{}; // 66, REX, 0F AE, ModRM, SIB, disp32
    if (size && (size < 3 || size > op.size())) return delegate;
    auto fetch = [&](unsigned n) { return memory.fetch(pc, std::span(op).first(n)) == CopyResult::ok; };
    if (!fetch(size ? size : 3)) return delegate;
    const unsigned narrow = op[0] == 0x67;
    if (op[narrow] == 0x0f && op[narrow+1] == 0x01) {
        const unsigned length = 3 + narrow;
        if ((size && size != length) || (!size && narrow && !fetch(length)) ||
            op[length-1] != 0xfc || pc > UINT64_MAX - length) return delegate;
        uint64_t rax{};
        if (uc_reg_read(uc, UC_X86_REG_RAX, &rax) != UC_ERR_OK) return {};
        static constexpr std::array<uint8_t, 64> zero{};
        const uint64_t line = (narrow ? uint32_t(rax) : rax) & ~uint64_t{63};
        const auto status = memory.write(line, zero);
        if (status != CopyResult::ok)
            return {0, line, status == CopyResult::protected_access ? "write_protected" : "write_unmapped"};
        return {pc + length};
    }
    const bool wb = op[0] == 0x66;
    unsigned pos = wb;
    const unsigned rex = (op[pos] & 0xf0) == 0x40 ? op[pos++] : 0;
    const unsigned modrm = pos + 2;
    if ((size && size <= modrm) || (!size && modrm > 2 && !fetch(modrm + 1))) return delegate;
    if (op[pos] != 0x0f || op[pos+1] != 0xae || op[modrm] >= 0xc0 ||
        (op[modrm] & 0x38) != (wb ? 0x30 : 0x38)) return delegate;
    if (!size) {
        if ((op[modrm] & 7) == 4 && !fetch(modrm + 2)) return {};
        size = decode_address(op, modrm, rex, {}).length;
        if (!size || !fetch(size)) return {};
    }
    const auto recipe = decode_address(std::span(op).first(size), modrm, rex, {});
    if (recipe.length != size || pc > UINT64_MAX - size) return delegate;
    constexpr int regs[]{UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
                         UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
                         UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
                         UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15};
    uint64_t values[16]{};
    for (auto index : {recipe.base, recipe.index})
        if (index != FexOperand::none && uc_reg_read(uc, regs[index], &values[index]) != UC_ERR_OK) return {};
    const auto address = recipe.address(values, pc);
    CopyResult status;
    if constexpr (requires { memory.probe_read(address, 1); }) status = memory.probe_read(address, 1);
    else {
        std::array<uint8_t, 1> byte;
        status = memory.read(address, byte);
    }
    if (status != CopyResult::ok)
        return {0, address, status == CopyResult::protected_access ? "read_protected" : "read_unmapped"};
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return {pc + size};
}
}
