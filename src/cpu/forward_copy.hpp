#pragma once

#include "ps5/cpu.hpp"
#include <unicorn/unicorn.h>
#include <algorithm>
#include <bit>
#include <cstring>

namespace ps5::cpu::forward_copy {
// Recognize two post-increments of qword locals, a byte transfer, and a
// decrement/test of the preceding dword. Resolve locals from the encoding.
constexpr unsigned width = 52, instructions = 15;
inline bool increment(const uint8_t* op, uint8_t local, unsigned reg) {
    return op[0] == 0x48 && op[1] == 0x8b && op[2] == 0x45 && op[3] == local && // mov local,rax
           op[4] == 0x48 && op[5] == 0x89 && op[6] == 0xc0 + reg &&             // mov rax,tmp
           op[7] == 0x48 && op[8] == 0x83 && op[9] == 0xc0 + reg && op[10] == 1 &&
           op[11] == 0x48 && op[12] == 0x89 && op[13] == 0x45 + 8 * reg && op[14] == local;
}

inline bool matches(const uint8_t* op) {
    const auto src = static_cast<int8_t>(op[3]);
    if (src < -124 || src > -24) return false;
    const uint8_t counter = src - 4;
    return increment(op, src, 1) && op[15] == 0x8a && op[16] == 0x08 && // mov (rax),cl
           increment(op + 17, src + 16, 2) && op[32] == 0x88 && op[33] == 0x08 && // mov cl,(rax)
           op[34] == 0x8b && op[35] == 0x45 && op[36] == counter &&
           op[37] == 0x83 && op[38] == 0xc0 && op[39] == 0xff && // add -1,eax
           op[40] == 0x89 && op[41] == 0x45 && op[42] == counter &&
           op[43] == 0x83 && op[44] == 0xf8 && op[45] == 0 && // cmp 0,eax
           op[46] == 0x0f && op[47] == 0x85 && op[48] == 256 - width &&
           op[49] == 0xff && op[50] == 0xff && op[51] == 0xff;
}

// The instruction hook already charged the first load, which Unicorn will
// still execute. Leave a complete scalar iteration, including its flags,
// before the next budget stop or deadline poll. Never change RIP.
inline bool batch(uc_engine* uc, auto& memory, const uint8_t* op, uint64_t& remaining) {
    const auto available = (remaining & 1023) + 1;
    if (available < 2 * instructions || !matches(op)) return true;
    uint64_t rbp{};
    uint32_t flags{};
    if (uc_reg_read(uc, UC_X86_REG_RBP, &rbp) != UC_ERR_OK ||
        uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK ||
        (flags & 0x40100) || rbp < 128) return true; // single-step or alignment check
    const auto frame = rbp + static_cast<int8_t>(op[3]) - 4;
    std::array<uint8_t, 28> locals{};
    if (!memory.ordinary_data(frame, locals.size(), true) ||
        memory.read(frame, locals) != CopyResult::ok) return true;
    uint32_t count;
    uint64_t src, dst;
    std::memcpy(&count, locals.data(), 4);
    std::memcpy(&src, locals.data() + 4, 8);
    std::memcpy(&dst, locals.data() + 20, 8);
    if (count < 2 || count > INT32_MAX) return true;
    const auto n = std::min<uint64_t>(count, available / instructions) - 1;
    auto separate = [&](uint64_t p) { return p >= frame + locals.size() || (p < frame && frame - p > n); };
    if (!separate(src) || !separate(dst) || !memory.ordinary_data(src, n + 1, false) ||
        !memory.ordinary_data(dst, n + 1, true)) return true;

    // A forward LZ copy reads bytes already produced when the distance is
    // smaller than the length. Expand just that prefix in local storage.
    std::array<uint8_t, 1024 / instructions> bytes;
    const auto prefix = dst > src ? std::min(n, dst - src) : n;
    if (memory.read(src, std::span(bytes).first(prefix)) != CopyResult::ok) return true;
    for (auto i = prefix; i < n; ++i) bytes[i] = bytes[i - prefix];

    src += n;
    dst += n;
    count -= n;
    std::memcpy(locals.data(), &count, 4);
    std::memcpy(locals.data() + 4, &src, 8);
    std::memcpy(locals.data() + 20, &dst, 8);
    // Maintain the loop-entry registers even if cancellation interrupts
    // the following scalar iteration before it overwrites these values.
    const uint64_t rcx = (src & ~uint64_t{255}) | bytes[n - 1];
    const uint64_t rax = count;
    flags &= ~0x8d5u; // cmp positive count,0 clears OF,SF,ZF,AF,CF
    if (!(std::popcount(count & 255u) & 1)) flags |= 4;
    remaining -= n * instructions;
    return memory.write(dst - n, std::span(bytes).first(n)) == CopyResult::ok &&
           memory.write(frame, std::span(locals).first(12)) == CopyResult::ok &&
           memory.write(frame + 20, std::span(locals).last(8)) == CopyResult::ok &&
           uc_reg_write(uc, UC_X86_REG_RAX, &rax) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RCX, &rcx) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RDX, &dst) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags) == UC_ERR_OK;
}
}
