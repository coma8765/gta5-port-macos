#pragma once
#include "ps5/cpu.hpp"
#include <unicorn/unicorn.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <type_traits>

namespace ps5::cpu::native_blocks {
// Enter at a taken short JNZ. Only a complete straight-line block ending in
// SUB r,1 or DEC qualifies. No memory, exceptions or interior edges.
// Keep the current JNZ for Unicorn so its ordinary branch/exit rules apply.
struct Block {
    struct Op { uint8_t code, dst, src; };
    std::array<Op, 12> ops{};
    std::array<uint8_t, 32> text{};
    uint64_t pc{};
    unsigned length{}, visits{}, count{}, counter{}, used{};
    // Keep the register mask in the low 16 bits of used.
    static constexpr unsigned wide_counter = 1u << 16, dec = 1u << 17;
    static constexpr unsigned extended_body = 1u << 18;
    static constexpr uint8_t wide = 0x04, immediate = 0x40;
    bool decode() {
        count = used = 0;
        if (length > text.size()) return false;
        unsigned written = 0;
        for (unsigned i = 0; i < length;) {
            uint8_t rex = 0;
            if ((text[i] & 0xf0) == 0x40) rex = text[i++];
            if (i+2 > length) return false;
            auto code = text[i++];
            const auto modrm = text[i++];
            if (modrm < 0xc0) return false;
            uint8_t dst = (modrm & 7) | ((rex & 1) << 3);
            uint8_t src = (modrm >> 3) & 7;
            if ((code == 0xff && src == 1 && i == length) ||
                (code == 0x83 && src == 5 && i+1 == length && text[i] == 1)) {
                if (!count || (written & (1u << dst))) return false;
                counter = dst;
                used |= 1u << dst;
                if (rex & 8) used |= wide_counter;
                if (code == 0xff) used |= dec;
                return true;
            }
            if (count == ops.size()) return false;
            if (code == 0x83) {
                if (i == length || src == 2 || src == 3 || src == 7) return false;
                // Group 1 extensions match the corresponding ALU opcode bits.
                code = immediate | (src << 3) | 1;
                src = text[i++];
            } else {
                src |= (rex & 4) << 1;
                if (code & 2) std::swap(dst,src);
                code &= ~2;
                switch (code) {
                case 0x01: case 0x29: case 0x31: case 0x89: case 0x21: case 0x09: break;
                default: return false;
                }
                used |= 1u << src;
            }
            if (rex & 8) code |= wide;
            if (code & (wide | immediate)) used |= extended_body;
            ops[count++] = {code,dst,src};
            written |= 1u << dst;
            used |= 1u << dst;
        }
        return false;
    }
};

class Cache {
    std::array<Block, 128> slots{};
    static constexpr int ids[]{
        UC_X86_REG_RAX,UC_X86_REG_RCX,UC_X86_REG_RDX,UC_X86_REG_RBX,
        UC_X86_REG_RSP,UC_X86_REG_RBP,UC_X86_REG_RSI,UC_X86_REG_RDI,
        UC_X86_REG_R8,UC_X86_REG_R9,UC_X86_REG_R10,UC_X86_REG_R11,
        UC_X86_REG_R12,UC_X86_REG_R13,UC_X86_REG_R14,UC_X86_REG_R15};
    static bool read(uc_engine* uc, int reg, uint64_t& value) {
        return uc_reg_read(uc, reg, &value) == UC_ERR_OK;
    }
public:
    uint64_t iterations{}, bytes{}, plain_hits{};
    bool loop(uc_engine* uc, const uint8_t* op, uint64_t pc, uint64_t& left,
              uint64_t stop, uint64_t service) {
        const unsigned length = 254u - op[1];
        if (length < 5 || length > 32 || length > pc % 4096 ||
            (stop && stop >= pc-length && stop < pc) ||
            (service && service >= pc-length && service < pc)) return true;
        auto& b = slots[(pc ^ (pc >> 7)) % slots.size()];
        if (b.pc != pc || b.length != length || std::memcmp(b.text.data(), op-length, length)) {
            b = {};
            b.pc = pc;
            b.length = length;
            std::memcpy(b.text.data(), op-length, length);
        }
        // Profile before decoding. Cache negative decisions as well.
        if (b.visits < 8) {
            if (++b.visits < 8) return true;
            if (!b.decode()) b.count = 0;
        }
        if (!b.count) return true;
        const auto cost = b.count + 2;
        // The hook decrements before polling. Never consume the instruction
        // that takes remaining to a multiple of 1024.
        const auto until_poll = left & 1023;
        if (!until_poll) return true;
        auto n = (until_poll - 1) / cost;
        uint32_t flags{};
        if (n < 4 || uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK ||
            (flags & 0x40140)) return true;
        uint64_t r[16]{};
        const unsigned regs = b.used & 0xffff;
        for (auto mask=regs; mask; mask &= mask-1) {
            const auto i = std::countr_zero(mask);
            if (!read(uc,ids[i],r[i])) return true;
        }
        const bool wide = b.used & Block::wide_counter;
        const auto start = wide ? r[b.counter] : uint32_t(r[b.counter]);
        if (start <= 4 || start > (wide ? INT64_MAX : INT32_MAX)) return true;
        n = std::min<uint64_t>(n, start-1);
        // DEC preserves CF from the last non-MOV operation, or from entry
        // when the entire body consists of moves.
        bool carry = flags & 1;
        unsigned first = 0;
        // Fold an invariant source modulo the destination width. Leave
        // the final iteration to the interpreter for exact carry and width.
        if (b.count == 1) {
            const auto [code,d,s] = b.ops[0];
            const bool imm = code & Block::immediate;
            if (imm || (s != d && s != b.counter)) {
                const auto y = imm ? uint64_t(int8_t(s)) : r[s];
                first = n-1;
                switch (code & ~(Block::wide | Block::immediate)) {
                case 0x01: r[d] += y*first; break;
                case 0x29: r[d] -= y*first; break;
                case 0x31: if (first & 1) r[d] ^= y; break;
                // MOV, AND and OR are idempotent with a fixed source.
                }
            }
        }
        // Keep ordinary 32-bit register loops free of per-op width,
        // immediate and carry handling when SUB overwrites all flags.
        auto execute = [&]<bool extended>() {
            using Word = std::conditional_t<extended,uint64_t,uint32_t>;
            for (unsigned j=first; j<n; ++j) {
                for (unsigned i=0; i<b.count; ++i) {
                    const auto [code,d,s] = b.ops[i];
                    const Word mask = extended && (code & Block::wide) ? UINT64_MAX : uint64_t(UINT32_MAX);
                    const Word x = r[d] & mask;
                    const Word y = (extended && (code & Block::immediate) ? uint64_t(int8_t(s)) : r[s]) & mask;
                    switch (extended ? code & ~(Block::wide | Block::immediate) : code) {
                    case 0x01: r[d]=(x+y)&mask; if constexpr (extended) carry=r[d]<x; break;
                    case 0x29: r[d]=(x-y)&mask; if constexpr (extended) carry=x<y; break;
                    case 0x31: r[d]=x^y; if constexpr (extended) carry=false; break;
                    case 0x89: r[d]=y; break;
                    case 0x21: r[d]=x&y; if constexpr (extended) carry=false; break;
                    case 0x09: r[d]=x|y; if constexpr (extended) carry=false; break;
                    }
                }
                r[b.counter] = start-j-1;
            }
        };
        if (b.used & (Block::extended_body | Block::dec)) execute.template operator()<true>();
        else execute.template operator()<false>();
        // Strictly positive result, no signed overflow or borrow.
        const auto last = uint32_t(r[b.counter]);
        flags &= ~0x8d5u;
        if ((b.used & Block::dec) && carry) flags |= 1;
        if ((last & 15) == 15) flags |= 0x10;
        if (!(std::popcount(last & 255u) & 1)) flags |= 4;
        for (auto mask=regs; mask; mask &= mask-1) {
            const auto i = std::countr_zero(mask);
            if (uc_reg_write(uc,ids[i],&r[i]) != UC_ERR_OK) return false;
        }
        if (uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK) return false;
        iterations += n;
        left -= n*cost;
        return true;
    }

    // Each repeated byte consumes one instruction hook. Retain at least
    // one scalar byte and the terminating zero-count pass for Unicorn.
    bool string_op(uc_engine* uc, auto& memory, bool copy, uint64_t& left) {
        uint64_t count{}, dst{}, value{};
        uint32_t flags{};
        if ((left & 1023) < 16 || !read(uc, UC_X86_REG_RCX, count) || count < 17 ||
            !read(uc, UC_X86_REG_RDI, dst) || !read(uc, copy ? UC_X86_REG_RSI : UC_X86_REG_RAX, value) ||
            uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK || (flags & 0x40500)) return true;
        const auto n = std::min<uint64_t>(count-1, (left & 1023) - 1);
        if (!memory.ordinary_data(dst,n+1,true)) return true;
        std::array<uint8_t,1024> buf;
        auto data = std::span(buf).first(n);
        if (copy) {
            if (!memory.ordinary_data(value,n+1,false) ||
                (dst > value && dst-value < n) || memory.read(value,data) != CopyResult::ok) return true;
            value += n;
        } else std::fill(data.begin(),data.end(),uint8_t(value));
        if (memory.write(dst,data) != CopyResult::ok) return false;
        dst += n;
        count -= n;
        left -= n;
        bytes += n;
        return uc_reg_write(uc,UC_X86_REG_RDI,&dst) == UC_ERR_OK &&
            uc_reg_write(uc,UC_X86_REG_RCX,&count) == UC_ERR_OK &&
            (!copy || uc_reg_write(uc,UC_X86_REG_RSI,&value) == UC_ERR_OK);
    }
};
}
