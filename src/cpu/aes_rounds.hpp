#pragma once

#ifdef __ARM_FEATURE_AES
#include "aes_pattern.hpp"
#include "ps5/cpu.hpp"
#include <arm_neon.h>
#include <unicorn/unicorn.h>
#include <algorithm>
#include <cstring>

namespace ps5::cpu::aes_rounds {
// The charged CMP executes normally after the batch. Leave every
// checkpoint, deadline poll and instruction budget stop to the hook.
inline bool batch(uc_engine* uc, auto& memory, const uint8_t* op, uint64_t pc,
                  uint64_t stop, uint64_t& remaining) {
    constexpr unsigned cost = 14 + 10; // loop instructions plus intrinsic
    const auto available = remaining & 1023;
    const auto slot = int8_t(op[2]);
    if (available <= cost || slot > -72 || stop - pc < width) return true;
    int32_t delta;
    std::memcpy(&delta, op + after_call - 4, 4);
    const auto expected = loop(slot, delta);
    if (std::memcmp(op, expected.code.data(), width)) return true;
    const uint64_t ret = pc + after_call, target = ret + delta;
    static constexpr auto helper = intrinsic().code;
    if (stop - target < helper.size() || target % 4096 > 4096 - helper.size()) return true;
    const auto* body = memory.immutable_text(uc, target);
    if (!body || std::memcmp(body, helper.data(), helper.size())) return true;

    uint64_t rsp{}, rbp{};
    uint32_t flags{};
    std::array<uint64_t, 4> ymm{};
    if (uc_reg_read(uc, UC_X86_REG_RBP, &rbp) != UC_ERR_OK ||
        uc_reg_read(uc, UC_X86_REG_RSP, &rsp) != UC_ERR_OK ||
        uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK ||
        (flags & 0x40100) || rsp < 80 || rsp > rbp || rbp - rsp < uint64_t(-slot) ||
        !memory.ordinary_data(rsp - 80, rbp - (rsp - 80), true)) return true;
    // Restrict the fast path to the existing scalar backend's unambiguous
    // mixed-width case. Upper lanes must already be zero.
    for (int reg : {UC_X86_REG_YMM0, UC_X86_REG_YMM1})
        if (uc_reg_read(uc, reg, ymm.data()) != UC_ERR_OK || ymm[2] || ymm[3]) return true;
    const auto index = rbp + slot;
    std::array<uint8_t, 72> frame;
    if (memory.read(index, frame) != CopyResult::ok) return true;
    uint32_t i;
    uint64_t table;
    std::memcpy(&i, frame.data(), 4);
    std::memcpy(&table, frame.data() + 64, 8);
    if (i >= 10 || !memory.ordinary_data(table, 160, false) ||
        !(table >= rbp || table + 160 <= rsp - 80)) return true;
    const unsigned n = std::min<uint64_t>(10 - i, (available - 1) / cost);
    std::array<uint8_t, 160> keys;
    if (memory.read(table + 16 * i, std::span(keys).first(16 * n)) != CopyResult::ok) return true;
    uint8x16_t state = vld1q_u8(frame.data() + 40), prior{}, operand{};
    for (unsigned j = 0; j < n; ++j) {
        prior = state;
        operand = vld1q_u8(keys.data() + j * 16);
        // x86 XORs the operand after inverse mixing. ARM AESD XORs first.
        state = veorq_u8(vaesimcq_u8(vaesdq_u8(prior, vdupq_n_u8(0))), operand);
    }

    // Restore the final call's spills and return slot, preserving the
    // untouched gap just below the return address.
    std::array<uint8_t, 64> spills;
    for (int offset : {0, 32}) {
        vst1q_u8(spills.data() + offset, operand);
        vst1q_u8(spills.data() + offset + 16, prior);
    }
    const uint64_t rax = i + n, rcx = (rax - 1) * 16;
    flags &= ~0x8d5u; // ADD ending in [1,10] can set only parity
    if (!(std::popcount(rax) & 1)) flags |= 4;
    std::array<uint8_t, 32> xmm0{}, xmm1{};
    vst1q_u8(xmm0.data(), state);
    vst1q_u8(xmm1.data(), operand);
    remaining -= n * cost;
    return memory.write(rsp - 80, spills) == CopyResult::ok &&
           memory.write(rsp - 8, std::bit_cast<std::array<uint8_t, 8>>(ret)) == CopyResult::ok &&
           memory.write(index + 40, std::span(xmm0).first(16)) == CopyResult::ok &&
           memory.write(index, std::bit_cast<std::array<uint8_t, 4>>(uint32_t(rax))) == CopyResult::ok &&
           uc_reg_write(uc, UC_X86_REG_YMM0, xmm0.data()) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_YMM1, xmm1.data()) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RAX, &rax) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RCX, &rcx) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags) == UC_ERR_OK;
}
}
#endif
