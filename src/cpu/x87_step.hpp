#pragma once
#include "checked_x87.hpp"
#include "fex_operand.hpp"
#include "vector.hpp"

namespace ps5::cpu::x87 {
// A page can end in a prefix. Decode candidates again with checked fetches
// before touching any registers or memory operands.
inline bool candidate(const uint8_t* p, unsigned n) {
    if (!n) return false;
    if (*p == 0xc4 || *p == 0xc5) {
        const auto prefix = *p == 0xc4 ? 3u : 2u;
        // Opcode AE in the 0F38 map selects VFNMSUB213PS/PD.
        if (prefix == 3 && n > 1 && (p[1] & 0x9f) != 0x81) return false;
        if (n >= prefix && p[prefix-1] != (prefix == 3 ? 0x78 : 0xf8)) return false;
        return n <= prefix || p[prefix] == 0xae;
    }
    if ((*p & 0xf0) == 0x40) {
        if (n == 1) return true;
        ++p;
        --n;
    }
    if (*p == 0x0f) return n == 1 || p[1] == 0x77 || p[1] == 0xae;
    return *p == 0x9b || (*p & 0xf8) == 0xd8;
}

inline VectorStep checked_step(uc_engine* uc, auto& memory, uint64_t pc, unsigned size) {
    constexpr VectorStep delegate{0, {}, nullptr};
    std::array<uint8_t, 10> buf{};
    if (size > buf.size()) return delegate;
    unsigned n = size ? size : 1;
    auto fetch = [&] { return memory.fetch(pc, std::span(buf).first(n)) == CopyResult::ok; };
    if (!fetch() || !candidate(buf.data(), n)) return delegate;
    if (!size) {
        // Invalid translations may not supply a decoded length.
        while (n < buf.size()) {
            ++n;
            if (!fetch()) { --n; break; }
        }
    }
    unsigned pos = 0, rex = 0;
    if (buf[0] == 0xc5 || buf[0] == 0xc4) {
        if (buf[0] == 0xc5) {
            if (n < 4 || buf[1] != 0xf8) return delegate;
            pos = 2;
        } else {
            if (n < 5 || (buf[1] & 0x9f) != 0x81 || buf[2] != 0x78) return delegate;
            rex = (~buf[1] >> 5) & 3;
            pos = 3;
        }
        if (buf[pos] != 0xae || (buf[pos+1] & 0x30) != 0x10) return delegate;
    } else {
        if ((buf[pos] & 0xf0) == 0x40) rex = buf[pos++];
        if (pos >= n) return delegate;
        if (buf[pos] == 0x0f) {
            if (++pos >= n || (buf[pos] != 0x77 && buf[pos] != 0xae)) return delegate;
        } else if ((buf[pos] & 0xf8) != 0xd8 && buf[pos] != 0x9b) return delegate;
    }
    const auto op = buf[pos++];
    const bool has_modrm = op != 0x77 && op != 0x9b;
    if (has_modrm && pos == n) return delegate;
    const uint8_t mr = has_modrm ? buf[pos] : 0;
    const auto form = describe(op, mr);
    if (form.kind == Kind::other || (form.fx() && (rex & 8))) return delegate;
    auto recipe = form.bytes ? decode_address(std::span(buf).first(n), pos, rex, {}) : FexOperand{};
    const unsigned length = form.bytes ? recipe.length : pos + has_modrm;
    if (!length || (size && length != size)) return delegate;
    arm_native::X87Bank bank(uc, arm_native::transfer_x87);
    if (form.kind != Kind::mxcsr && !bank.acquire()) return {};
    if (form.waiting && bank.pending()) return {0, {}, "x87_pending_exception"};

    uint64_t address{};
    std::array<uint8_t, 512> bytes{};
    if (form.bytes) {
        constexpr int gpr[]{UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
                            UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
                            UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
                            UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15};
        uint64_t values[16]{};
        for (unsigned i : {recipe.base, recipe.index})
            if (i < 16 && uc_reg_read(uc, gpr[i], &values[i]) != UC_ERR_OK) return {};
        address = recipe.address(values, pc);
        if (form.fx() && (address & 15)) return {0, address, "unaligned_fx_state"};
        auto grant = [&](unsigned width) {
            return form.write ? memory.probe_write(address, width) :
                                memory.read(address, std::span(bytes).first(width));
        };
        const auto result = grant(form.bytes);
        if (result != CopyResult::ok) {
            const unsigned first = 4096 - address % 4096;
            if (first < form.bytes && grant(first) == CopyResult::ok) address += first;
            const bool denied = result == CopyResult::protected_access;
            return {0, address, form.write ? (denied ? "write_protected" : "write_unmapped") :
                                             (denied ? "read_protected" : "read_unmapped")};
        }
    }
    uint32_t mxcsr{}, flags{};
    uint64_t rax{};
    alignas(16) uint8_t xmm[16 * 16];
    const bool ax = op == 0xdf && mr == 0xe0;
    const bool uses_flags = mr >= 0xc0 && (op == 0xda || op == 0xdb || op == 0xdf) && !form.control();
    if ((ax && uc_reg_read(uc, UC_X86_REG_RAX, &rax) != UC_ERR_OK) ||
        (uses_flags && uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK) ||
        (form.uses_mxcsr() && uc_reg_read(uc, UC_X86_REG_MXCSR, &mxcsr) != UC_ERR_OK)) return {};
    if (form.fx() && form.write)
        for (int i = 0; i < 16; ++i)
            if (uc_reg_read(uc, UC_X86_REG_XMM0 + i, xmm + i*16) != UC_ERR_OK) return {};
    const auto prior_flags = flags;
    bool store = false;
    if (!apply(form, op, mr, bank, bytes.data(), pc, address, mxcsr, xmm, rax, flags, store))
        return {0, {}, "invalid_mxcsr"};
    // The save area must be fully accessible even though the trailing
    // reserved and software-owned bytes are never overwritten.
    if (store) {
        const auto result = memory.write(address, std::span(bytes).first(form.fx() ? 416 : form.bytes));
        if (result != CopyResult::ok)
            return {0, address, result == CopyResult::protected_access ? "write_protected" : "write_unmapped"};
    }
    if (form.restore())
        for (int i = 0; i < 16; ++i)
            if (uc_reg_write(uc, UC_X86_REG_XMM0 + i, xmm + i*16) != UC_ERR_OK) return {};
    if ((form.uses_mxcsr() && !form.write && uc_reg_write(uc, UC_X86_REG_MXCSR, &mxcsr) != UC_ERR_OK) ||
        (ax && uc_reg_write(uc, UC_X86_REG_RAX, &rax) != UC_ERR_OK) ||
        (flags != prior_flags && uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK)) return {};
    bank.dirty = form.changes_state(op, mr);
    if (!bank.publish()) return {};
    return {pc + length};
}
}
