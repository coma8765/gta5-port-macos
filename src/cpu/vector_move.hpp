#pragma once
#include "ps5/cpu.hpp"
#include <unicorn/unicorn.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

namespace ps5::cpu::vector_move {
// Four unaligned YMM loads followed by four stores one record to the
// left. Each group reads all its bytes before writing, and no earlier
// store can touch a later source. A single checked snapshot is equivalent.
inline constexpr uint8_t loop[] = {
    0xc5,0xfc,0x10,0x46,0xc0, 0xc5,0xfc,0x10,0x4e,0xe0,
    0xc5,0xfc,0x10,0x16,      0xc5,0xfc,0x10,0x5e,0x20,
    0xc5,0xfc,0x11,0x46,0xb0, 0xc5,0xfc,0x11,0x4e,0xd0,
    0xc5,0xfc,0x11,0x56,0xf0, 0xc5,0xfc,0x11,0x5e,0x10,
    0x48,0x83,0xee,0x80, 0x48,0x83,0xc7,0xf8, 0x75,0xcf
};
inline constexpr size_t width = sizeof(loop);

// VMOVUPS [rcx-16] -> xmm0 -> [rcx], then step down one record.
// All stores land above every subsequent source. Keep one full iteration
// for ordinary execution before the branch exits or a poll becomes due.
inline constexpr uint8_t backward[] = {
    0xc5,0xf8,0x10,0x41,0xf0, 0xc5,0xf8,0x11,0x01,
    0x48,0x83,0xc1,0xf0, 0x48,0x39,0xf9, 0x77,0xee
};
static_assert(sizeof(backward) <= width);

inline bool shift_right(uc_engine* uc, auto& memory, uint64_t& remaining) {
    uint64_t cursor{}, begin{};
    uint32_t flags{};
    if (uc_reg_read(uc,UC_X86_REG_RCX,&cursor) != UC_ERR_OK ||
        uc_reg_read(uc,UC_X86_REG_RDI,&begin) != UC_ERR_OK ||
        uc_reg_read(uc,UC_X86_REG_EFLAGS,&flags) != UC_ERR_OK ||
        (flags & 0x40100) || cursor > INT64_MAX || cursor <= begin ||
        (cursor-begin)%16) return true;

    constexpr size_t instructions = 5;
    const auto groups = std::min((cursor-begin)/16, ((remaining & 1023)+1)/instructions);
    if (groups < 2 || !memory.ordinary_data(cursor-groups*16,groups*16+16,true)) return true;
    const auto skipped = groups-1, bytes = skipped*16;
    cursor -= bytes;
    alignas(32) std::array<uint8_t,16*(1024/instructions)> storage;
    auto snapshot = std::span(storage).first(bytes);
    if (memory.read(cursor,snapshot) != CopyResult::ok) return true;
    if (memory.write(cursor+16,snapshot) != CopyResult::ok) return false;

    // CMP has a strictly positive signed result with no low-nibble borrow.
    flags = (flags & ~0x8d5u) | (std::popcount(uint8_t(cursor-begin))%2 ? 0u : 4u);
    alignas(32) std::array<uint8_t,32> ymm{};
    std::memcpy(ymm.data(),storage.data(),16);
    remaining -= skipped*instructions;
    return uc_reg_write(uc,UC_X86_REG_YMM0,ymm.data()) == UC_ERR_OK &&
           uc_reg_write(uc,UC_X86_REG_RCX,&cursor) == UC_ERR_OK &&
           uc_reg_write(uc,UC_X86_REG_EFLAGS,&flags) == UC_ERR_OK;
}

inline bool batch(uc_engine* uc, auto& memory, const uint8_t* op, uint64_t& remaining) {
    if (!std::memcmp(op,backward,sizeof(backward))) return shift_right(uc,memory,remaining);
    if (std::memcmp(op,loop,width)) return true;
    uint64_t cursor{}, count{};
    uint32_t flags{};
    if (uc_reg_read(uc,UC_X86_REG_RSI,&cursor) != UC_ERR_OK ||
        uc_reg_read(uc,UC_X86_REG_RDI,&count) != UC_ERR_OK ||
        uc_reg_read(uc,UC_X86_REG_EFLAGS,&flags) != UC_ERR_OK ||
        (flags & 0x40100) || cursor < 80 || count > INT64_MAX || count%8) return true;

    // The first load has already been charged. Leave a complete ordinary
    // iteration before the next poll, stop or exit, including the backedge.
    constexpr size_t instructions = 11;
    const auto groups = std::min(count/8, ((remaining & 1023)+1)/instructions);
    if (groups < 2 || cursor > UINT64_MAX - groups*128 ||
        !memory.ordinary_data(cursor-80,groups*128+16,true)) return true;
    const auto skipped = groups-1, bytes = skipped*128;
    alignas(32) std::array<uint8_t,128*(1024/instructions)> storage;
    auto snapshot = std::span(storage).first(bytes);
    if (memory.read(cursor-64,snapshot) != CopyResult::ok) return true;
    if (memory.write(cursor-80,snapshot) != CopyResult::ok) return false;
    cursor += bytes;
    count -= skipped*8;
    // ADD RDI,-8 with positive, nonzero result. Preserve non-arithmetic flags.
    flags = (flags & ~0x8d5u) | 1u | (count%16 ? 0u : 16u) |
            (std::popcount(uint8_t(count))%2 ? 0u : 4u);
    for (int i=0; i<4; ++i)
        if (uc_reg_write(uc,UC_X86_REG_YMM0+i,storage.data()+bytes-128+32*i) != UC_ERR_OK)
            return false;
    remaining -= skipped*instructions;
    return uc_reg_write(uc,UC_X86_REG_RSI,&cursor) == UC_ERR_OK &&
           uc_reg_write(uc,UC_X86_REG_RDI,&count) == UC_ERR_OK &&
           uc_reg_write(uc,UC_X86_REG_EFLAGS,&flags) == UC_ERR_OK;
}
}
