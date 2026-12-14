#pragma once
#include "ps5/cpu.hpp"

#include <array>
#include <span>

namespace ps5::runtime {
// The guest combines a template register ID with either a full dword
// or a zero-extended byte. Recheck both inputs when committing the copy.
inline bool valid_context_pair(cpu::Engine& engine, uint64_t template_address, uint64_t value_address,
                               bool byte_value, uint64_t source, uint64_t table_destination, bool copied) {
    std::array<uint8_t, 8> expected{}, data{};
    auto& memory = engine.memory();
    if (!template_address || !value_address || !source || !table_destination ||
        !engine.gpu_readable(table_destination, data.size()) ||
        memory.read(template_address, std::span(expected).first(4)) != cpu::CopyResult::ok ||
        memory.read(value_address, std::span(expected).subspan(4, byte_value ? 1 : 4)) != cpu::CopyResult::ok ||
        memory.read(source, data) != cpu::CopyResult::ok || data != expected) return false;
    return !copied || (memory.read(table_destination, data) == cpu::CopyResult::ok && data == expected);
}
}
