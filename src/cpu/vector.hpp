#pragma once
#include "ps5/cpu.hpp"
#include <unicorn/unicorn.h>
#include <bit>

namespace ps5::cpu {
// Narrow two-byte VEX fallback. Ordinary execution remains with Unicorn.
// Never use privileged host writes for guest memory operands.
struct VectorStep {
    uint64_t next{};
    std::optional<uint64_t> fault;
    const char* detail = "invalid_instruction";
};

inline VectorStep vector_step(uc_engine* uc, GuestMemory& memory, uint64_t pc) {
    using Vector = std::array<uint32_t, 8>;
    auto read = [&](int id, auto& value) { return uc_reg_read(uc, id, &value) == UC_ERR_OK; };
    auto write = [&](int id, const auto& value) { return uc_reg_write(uc, id, &value) == UC_ERR_OK; };
    std::array<uint8_t, 8> op{};
    if (memory.read(pc, std::span(op).first(3)) != CopyResult::ok || op[0] != 0xc5) return {};
    if (op[1] == 0xf8 && op[2] == 0x77) {
        for (int i = 0; i < 16; ++i) {
            Vector lanes{};
            if (!read(UC_X86_REG_XMM0 + i, lanes) || !write(UC_X86_REG_YMM0 + i, lanes)) return {};
        }
        return {pc + 3};
    }
    if (memory.read(pc, std::span(op).first(4)) != CopyResult::ok) return {};
    const int reg = (op[3] >> 3 & 7) | ((~op[1] & 128) >> 4);
    const int rm = op[3] & 7, mod = op[3] >> 6;
    const auto pp = op[1] & 3;
    const bool wide = op[1] & 4;
    const auto length = wide ? 32u : 16u;
    Vector value{};
    if (mod == 3 && ((op[2] == 0x57 && pp == 0) || (op[2] == 0x76 && pp == 1))) {
        const auto lhs = (~op[1] & 120) >> 3;
        Vector x{}, y{};
        if (!read(UC_X86_REG_YMM0 + lhs, x) || !read(UC_X86_REG_YMM0 + rm, y)) return {};
        for (unsigned i = 0; i < length / 4; ++i)
            value[i] = op[2] == 0x57 ? (x[i] ^ y[i]) : (x[i] == y[i] ? UINT32_MAX : 0);
        if (!write(UC_X86_REG_YMM0 + reg, value)) return {};
        return {pc + 4};
    }
    if ((op[1] & 0x78) != 0x78 || mod == 3 || rm == 4) return {};
    if (!(pp == 2 && (op[2] == 0x6f || op[2] == 0x7f)) &&
        !(pp == 0 && (op[2] == 0x10 || op[2] == 0x11))) return {};
    const bool store = op[2] == 0x7f || op[2] == 0x11;
    constexpr int bases[]{UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
                          UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI};
    const bool relative = mod == 0 && rm == 5;
    const auto bytes = relative || mod == 2 ? 8u : mod == 1 ? 5u : 4u;
    if (memory.read(pc, std::span(op).first(bytes)) != CopyResult::ok) return {};
    uint64_t address = pc + bytes;
    if (!relative && !read(bases[rm], address)) return {};
    if (bytes == 5) address += static_cast<int8_t>(op[4]);
    if (bytes == 8) address += std::bit_cast<int32_t>(std::array{op[4], op[5], op[6], op[7]});
    auto data = std::span(reinterpret_cast<uint8_t*>(value.data()), length);
    if (store && !read(UC_X86_REG_YMM0 + reg, value)) return {};
    const auto status = store ? memory.write(address, data) : memory.read(address, data);
    if (status != CopyResult::ok) {
        const bool denied = status == CopyResult::protected_access;
        return {0, address, store ? (denied ? "write_protected" : "write_unmapped") :
                                    (denied ? "read_protected" : "read_unmapped")};
    }
    if (!store && !write(UC_X86_REG_YMM0 + reg, value)) return {};
    return {pc + bytes};
}
}
