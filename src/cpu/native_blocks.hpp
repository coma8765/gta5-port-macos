#pragma once
#include "ps5/cpu.hpp"
#include <unicorn/unicorn.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

namespace ps5::cpu::native_blocks {
// Enter at a taken short JNZ. Only a complete straight-line block ending in
// SUB r32,1 qualifies. No memory, flags input, exceptions or interior edges.
// Keep the current JNZ for Unicorn so its ordinary branch/exit rules apply.
struct Block {
    struct Op { uint8_t code, dst, src; };
    std::array<Op, 12> ops{};
    std::array<uint8_t, 32> text{};
    uint64_t pc{};
    unsigned length{}, visits{}, count{}, counter{}, used{};
    bool decode() {
        if (length < 5 || text[length-3] != 0x83 || text[length-1] != 1 ||
            (text[length-2] & 0xfc) != 0xe8) return false;
        counter = text[length-2] & 3;
        used = 1u << counter;
        for (unsigned i = 0; i < length-3;) {
            if (count == ops.size() || i+2 > length-3) return false;
            const auto code = text[i++], modrm = text[i++];
            if ((modrm & 0xe4) != 0xc0) return false; // register-only EAX..EBX
            uint8_t dst = modrm & 3, src = (modrm >> 3) & 3;
            if (dst == counter) return false;
            switch (code) {
            case 0x01: case 0x29: case 0x31: case 0x89: case 0x21: case 0x09: break;
            default: return false;
            }
            ops[count++] = {code,dst,src};
            used |= (1u << dst) | (1u << src);
        }
        return true;
    }
};

class Cache {
    std::array<Block, 128> slots{};
    static constexpr int ids[]{UC_X86_REG_RAX,UC_X86_REG_RCX,UC_X86_REG_RDX,UC_X86_REG_RBX};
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
        uint64_t r[4]{};
        for (unsigned i=0; i<4; ++i)
            if ((b.used & (1u<<i)) && !read(uc,ids[i],r[i])) return true;
        const auto start = uint32_t(r[b.counter]);
        if (start <= 4 || start > INT32_MAX) return true;
        n = std::min<uint64_t>(n, start-1);
        for (unsigned j=0; j<n; ++j) {
            for (unsigned i=0; i<b.count; ++i) {
                const auto [code,d,s] = b.ops[i];
                const uint32_t x=r[d], y=r[s];
                switch (code) {
                case 0x01: r[d]=x+y; break;
                case 0x29: r[d]=x-y; break;
                case 0x31: r[d]=x^y; break;
                case 0x89: r[d]=y; break;
                case 0x21: r[d]=x&y; break;
                case 0x09: r[d]=x|y; break;
                }
            }
            r[b.counter] = start-j-1;
        }
        // SUB of one, strictly positive result, no signed overflow or borrow.
        const auto last = uint32_t(r[b.counter]);
        flags &= ~0x8d5u;
        if ((last & 15) == 15) flags |= 0x10;
        if (!(std::popcount(last & 255u) & 1)) flags |= 4;
        for (unsigned i=0; i<4; ++i)
            if ((b.used & (1u<<i)) && uc_reg_write(uc, ids[i], &r[i]) != UC_ERR_OK) return false;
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
