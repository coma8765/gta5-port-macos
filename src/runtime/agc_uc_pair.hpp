#pragma once
#include "ps5/cpu.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
// The guest clears five template bits, then ORs the entire state dword.
inline bool valid_uc_pair(cpu::Engine& engine, uint64_t layout, uint64_t value_address,
                          uint64_t source, uint64_t dst, bool copied) {
    static_assert(std::endian::native == std::endian::little);
    using Pair = std::array<uint32_t, 2>;
    std::array<uint8_t, 8> pattern{}, data{};
    std::array<uint8_t, 4> state{};
    auto& memory = engine.memory();
    if (!layout || !value_address || !source || !dst || !engine.gpu_readable(dst, data.size()) ||
        memory.read(layout, pattern) != cpu::CopyResult::ok ||
        memory.read(value_address, state) != cpu::CopyResult::ok ||
        memory.read(source, data) != cpu::CopyResult::ok) return false;
    auto expected = std::bit_cast<Pair>(pattern);
    expected[1] = (expected[1] & ~31u) | std::bit_cast<uint32_t>(state);
    if (std::bit_cast<Pair>(data) != expected) return false;
    return !copied || (memory.read(dst, pattern) == cpu::CopyResult::ok && pattern == data);
}
}
