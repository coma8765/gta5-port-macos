#pragma once
#include "ps5/cpu.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
// The guest computes the values on its stack. Only the register IDs are
// fixed by the template. After memcpy the full table must match the stack.
template<size_t Count = 10>
inline bool valid_viewport(cpu::Engine& engine, uint64_t template_address, uint64_t source,
                           uint64_t table_destination, bool copied) {
    static_assert(Count == 10 || Count == 16); // Viewport or color target.
    using Words = std::array<uint32_t, 2 * Count>;
    std::array<uint8_t, sizeof(Words)> expected{}, data{};
    auto& memory = engine.memory();
    if (!template_address || !source || !table_destination ||
        !engine.gpu_readable(table_destination, data.size()) ||
        memory.read(template_address, expected) != cpu::CopyResult::ok ||
        memory.read(source, data) != cpu::CopyResult::ok) return false;
    const auto ids = std::bit_cast<Words>(expected);
    const auto pairs = std::bit_cast<Words>(data);
    for (size_t i = 0; i < pairs.size(); i += 2)
        if (pairs[i] != ids[i]) return false;
    return !copied || (memory.read(table_destination, expected) == cpu::CopyResult::ok && expected == data);
}
}
