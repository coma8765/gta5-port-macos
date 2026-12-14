#pragma once
#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <cstring>

namespace ps5::runtime {
// The wrapper calls the interpolant helper, restores its caller's stack,
// then tail-jumps to primitive setup. Inspect only the pinned code sites.
inline bool valid_prim_tail(cpu::Engine& engine, uint64_t wrapper,
                            uint64_t interpolant, uint64_t primitive) try {
    static_assert(std::endian::native == std::endian::little);
    if (!wrapper || wrapper > UINT64_MAX - 0x78 || !interpolant || !primitive) return false;
    auto branch = [&](uint64_t pc, uint8_t opcode, uint64_t target) {
        std::array<uint8_t, 5> code{};
        engine.read(pc, code);
        if (code[0] != opcode) return false;
        int32_t displacement{};
        std::memcpy(&displacement, code.data() + 1, sizeof(displacement));
        const auto next = pc + code.size();
        if (displacement < 0)
            return target < next && next - target == uint64_t(-int64_t(displacement));
        return target >= next && target - next == uint64_t(displacement);
    };
    return branch(wrapper + 0x4a, 0xe8, interpolant) && branch(wrapper + 0x73, 0xe9, primitive);
} catch (const std::runtime_error&) {
    return false;
}
}
