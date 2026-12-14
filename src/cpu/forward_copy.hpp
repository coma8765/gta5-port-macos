#pragma once

#include "ps5/cpu.hpp"
#include <unicorn/unicorn.h>
#include <algorithm>
#include <bit>
#include <cstring>

namespace ps5::cpu::forward_copy {
// Both loops store CL through a post-incremented cursor and decrement
// a dword counter. The byte comes from a source cursor or a fixed local.
constexpr unsigned width = 52, fill_width = 38;
inline bool increment(const uint8_t* op, uint8_t local, unsigned reg) {
    return op[0] == 0x48 && op[1] == 0x8b && op[2] == 0x45 && op[3] == local && // mov local,rax
           op[4] == 0x48 && op[5] == 0x89 && op[6] == 0xc0 + reg &&             // mov rax,tmp
           op[7] == 0x48 && op[8] == 0x83 && op[9] == 0xc0 + reg && op[10] == 1 &&
           op[11] == 0x48 && op[12] == 0x89 && op[13] == 0x45 + 8 * reg && op[14] == local;
}

template<bool fill>
inline bool matches(const uint8_t* op, int counter) {
    if (counter < (fill ? -123 : -128) || counter > -28) return false;
    if constexpr (fill) {
        if (op[0] != 0x8a || op[1] != 0x4d) return false; // mov local,cl
        op += 3;
    } else {
        if (!increment(op, counter + 4, 1) || op[15] != 0x8a || op[16] != 0x08) return false;
        op += 17;
    }
    if (!increment(op, counter + 20, 2)) return false;
    op += 15;
    const auto slot = uint8_t(counter);
    return op[0] == 0x88 && op[1] == 0x08 && // mov cl,(rax)
           op[2] == 0x8b && op[3] == 0x45 && op[4] == slot &&
           op[5] == 0x83 && op[6] == 0xc0 && op[7] == 0xff && // add -1,eax
           op[8] == 0x89 && op[9] == 0x45 && op[10] == slot &&
           op[11] == 0x83 && op[12] == 0xf8 && op[13] == 0 && // cmp 0,eax
           op[14] == 0x0f && op[15] == 0x85 && op[16] == 256 - (fill ? fill_width : width) &&
           op[17] == 0xff && op[18] == 0xff && op[19] == 0xff;
}

// The instruction hook already charged the first load, which Unicorn will
// still execute. Leave a complete scalar iteration, including its flags,
// before the next budget stop or deadline poll. Never change RIP.
template<bool fill = false>
inline bool batch(uc_engine* uc, auto& memory, const uint8_t* op, uint64_t& remaining) {
    const auto available = (remaining & 1023) + 1;
    constexpr unsigned instructions = fill ? 11 : 15;
    const int counter = fill ? int8_t(op[2]) + 5 : int8_t(op[3]) - 4;
    if (available < 2 * instructions || !matches<fill>(op, counter)) return true;
    uint64_t rbp{};
    uint32_t flags{};
    if (uc_reg_read(uc, UC_X86_REG_RBP, &rbp) != UC_ERR_OK ||
        uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK ||
        (flags & 0x40100) || rbp < 128) return true; // single-step or alignment check
    const auto frame = rbp + counter;
    std::array<uint8_t, 28> locals{};
    if (!memory.ordinary_data(frame, locals.size(), true) ||
        memory.read(frame, locals) != CopyResult::ok) return true;
    uint32_t count;
    uint64_t rcx, dst;
    std::memcpy(&count, locals.data(), 4);
    std::memcpy(&dst, locals.data() + 20, 8);
    if (count < 2 || count > INT32_MAX) return true;
    const auto n = std::min<uint64_t>(count, available / instructions) - 1;
    auto separate = [&](uint64_t p) { return p >= frame + locals.size() || (p < frame && frame - p > n); };
    if (!separate(dst) || !memory.ordinary_data(dst, n + 1, true)) return true;
    std::array<uint8_t, 1024 / instructions> bytes;
    if constexpr (fill) {
        const auto value = frame - 5;
        if ((dst <= value && value - dst <= n) || !memory.ordinary_data(value, 1, false) ||
            memory.read(value, std::span(bytes).first(1)) != CopyResult::ok ||
            uc_reg_read(uc, UC_X86_REG_RCX, &rcx) != UC_ERR_OK) return true;
        std::fill_n(bytes.begin(), n, bytes[0]);
    } else {
        // A forward LZ copy can read bytes already produced in this batch.
        uint64_t src;
        std::memcpy(&src, locals.data() + 4, 8);
        if (!separate(src) || !memory.ordinary_data(src, n + 1, false)) return true;
        const auto prefix = dst > src ? std::min(n, dst - src) : n;
        if (memory.read(src, std::span(bytes).first(prefix)) != CopyResult::ok) return true;
        for (auto i = prefix; i < n; ++i) bytes[i] = bytes[i - prefix];
        src += n;
        rcx = src;
        std::memcpy(locals.data() + 4, &src, 8);
    }
    dst += n;
    count -= n;
    std::memcpy(locals.data(), &count, 4);
    std::memcpy(locals.data() + 20, &dst, 8);
    // Maintain the loop-entry registers even if cancellation interrupts
    // the following scalar iteration before it overwrites these values.
    rcx = (rcx & ~uint64_t{255}) | bytes[n - 1];
    const uint64_t rax = count;
    flags &= ~0x8d5u; // cmp positive count,0 clears OF,SF,ZF,AF,CF
    if (!(std::popcount(count & 255u) & 1)) flags |= 4;
    remaining -= n * instructions;
    return memory.write(dst - n, std::span(bytes).first(n)) == CopyResult::ok &&
           memory.write(frame, std::span(locals).first(fill ? 4 : 12)) == CopyResult::ok &&
           memory.write(frame + 20, std::span(locals).last(8)) == CopyResult::ok &&
           uc_reg_write(uc, UC_X86_REG_RAX, &rax) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RCX, &rcx) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RDX, &dst) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags) == UC_ERR_OK;
}
}
