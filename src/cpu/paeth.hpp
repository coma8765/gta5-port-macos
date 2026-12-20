#pragma once

#include "paeth_pattern.hpp"
#include "ps5/cpu.hpp"
#include <unicorn/unicorn.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace ps5::cpu::paeth {
template<class T> inline T load(const uint8_t* p) {
    T value;
    std::memcpy(&value, p, sizeof value);
    return value;
}

// The instruction hook has charged the first index load. Batch only
// complete iterations before the next poll and execute that load normally.
inline bool batch(uc_engine* uc, auto& memory, const uint8_t* op, uint64_t pc,
                  uint64_t stop, uint64_t& remaining) {
    // Landing exactly on a multiple of 1024 skips the poll, since the
    // next instruction hook decrements remaining before testing it.
    const auto until_poll = remaining & 1023;
    if (!until_poll) return true;
    const auto available = until_poll - 1;
    const auto slot = int8_t(op[2]);
    if (available < 68 || slot < -88 || slot > -64 || stop - pc < 123) return true;
    const auto delta = load<int32_t>(op + after_call - 4);
    // The exit and call displacements are the two variable fields. Compare
    // every other byte against a template compiled once per stack layout.
    static constexpr auto templates = [] {
        std::array<std::array<uint8_t, 123>, 25> table{};
        for (int i = 0; i < 25; ++i) table[i] = scanline(i - 88, 0, 0).code;
        return table;
    }();
    const auto& expected = templates[slot + 88];
    if (std::memcmp(op, expected.data(), 8) ||
        std::memcmp(op + 12, expected.data() + 12, after_call - 4 - 12) ||
        std::memcmp(op + after_call, expected.data() + after_call, expected.size() - after_call))
        return true;
    const uint64_t ret = pc + after_call, target = ret + delta;
    static constexpr auto helper = predictor().code;
    if (stop - target < helper.size() || target % 4096 > 4096 - helper.size()) return true;
    const auto* body = memory.immutable_text(uc, target);
    if (!body || std::memcmp(body, helper.data(), helper.size())) return true;

    uint64_t rbp{}, rsp{};
    uint32_t flags{};
    if (uc_reg_read(uc, UC_X86_REG_RBP, &rbp) != UC_ERR_OK ||
        uc_reg_read(uc, UC_X86_REG_RSP, &rsp) != UC_ERR_OK ||
        uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK ||
        (flags & 0x40100) || rsp < 40 || rsp > rbp || rbp - rsp < 196 ||
        !memory.ordinary_data(rsp - 40, rbp - rsp + 40, true)) return true;
    const uint64_t index = rbp + slot;
    std::array<uint8_t, 104> frame;
    if (memory.read(index - 40, frame) != CopyResult::ok) return true;
    const auto end = load<int32_t>(frame.data());
    const auto prior = load<uint64_t>(frame.data() + 8);
    const auto output = load<uint64_t>(frame.data() + 16);
    const auto stride = load<int32_t>(frame.data() + 28);
    const auto i = load<int32_t>(frame.data() + 40);
    const auto input = load<uint64_t>(frame.data() + 96);
    if (stride < 1 || stride > 4 || i < stride || i >= end || end - i < 2) return true;
    auto row = [&](uint64_t p, bool write) {
        return memory.ordinary_data(p, end, write) && (p >= rbp || p + end <= rsp - 40);
    };
    auto overlap = [&](uint64_t a, uint64_t b) { return std::max(a,b) - std::min(a,b) < uint64_t(end); };
    if (!row(input, false) || !row(prior, false) || !row(output, true) ||
        overlap(input, output) || overlap(prior, output)) return true;

    // Each helper executes at least 35 instructions, plus 33 in the caller.
    // Keep at least one iteration for Unicorn before leaving the loop.
    const unsigned n = std::min<uint64_t>(end - i - 1, available / 68);
    std::array<uint8_t, 15> raw;
    std::array<uint8_t, 19> up, out;
    if (memory.read(input + i, std::span(raw).first(n)) != CopyResult::ok ||
        memory.read(prior + i - stride, std::span(up).first(n + stride)) != CopyResult::ok ||
        memory.read(output + i - stride, std::span(out).first(stride)) != CopyResult::ok) return true;
    unsigned used = 0, k = 0;
    std::array<int32_t, 8> red{};
    for (; k < n; ++k) {
        const int a = out[k], b = up[k + stride], c = up[k];
        const int p = a + b - c, da = std::abs(p - a), db = std::abs(p - b), dc = std::abs(p - c);
        // Each taken comparison still costs three instructions. Selection
        // of c falls through and avoids the final unconditional jump.
        const bool left = da <= db && da <= dc;
        const int value = left ? a : db <= dc ? b : c;
        const unsigned charge = 33 + 27 + 3 + (da <= db ? 3 : 0) + (left ? 0 : 3)
                                + (left || db <= dc ? 3 : 2);
        if (used + charge > available) break;
        used += charge;
        red = {dc, db, da, p, c, b, a, value};
        out[k + stride] = uint8_t(raw[k] + value);
    }
    if (!k) return true;

    // Reproduce the last CALL's return slot, helper locals, scratch,
    // ADD index flags and all clobbered registers, even on cancellation.
    std::array<uint8_t, 40> call;
    std::memcpy(call.data(), red.data(), 32);
    std::memcpy(call.data() + 32, &ret, 8);
    const uint32_t next = i + k, scratch = raw[k - 1];
    const uint64_t rax = next, rcx = next - 1, rdx = out[k + stride - 1], rdi = red[6], rsi = red[5];
    flags &= ~0x8d5u;
    if (!(next & 15)) flags |= 16; // carry out of bit three
    if (!(std::popcount(next & 255u) & 1)) flags |= 4;
    remaining -= used;
    return memory.write(rsp - 40, call) == CopyResult::ok &&
           memory.write(index - 108, std::bit_cast<std::array<uint8_t, 4>>(scratch)) == CopyResult::ok &&
           memory.write(index, std::bit_cast<std::array<uint8_t, 4>>(next)) == CopyResult::ok &&
           memory.write(output + i, std::span(out).subspan(stride, k)) == CopyResult::ok &&
           uc_reg_write(uc, UC_X86_REG_RAX, &rax) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RCX, &rcx) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RDX, &rdx) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RDI, &rdi) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RSI, &rsi) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags) == UC_ERR_OK;
}
}
