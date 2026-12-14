#pragma once
#include "ps5/cpu.hpp"
#include "runtime/agc_viewport.hpp"

#include <array>
#include <span>

namespace ps5::runtime {
struct NestedContext {
    uint64_t sp{}, resume{}, state{};

    bool matches(uint64_t frame, const NestedSurface& surface, uint64_t dcb, auto word) const {
        // The nested selector uses a fixed state record, after the
        // surface upload. Both callers retain the same storage and target.
        constexpr uint64_t slot = 0x948 + 0x25 * 32 + 8;
        return sp >= 16 && frame == sp && sp <= UINT64_MAX - 0x188 &&
               surface.sp && surface.sp == sp - 16 && surface.storage && surface.target &&
               surface.storage <= UINT64_MAX - slot - 7 && word(surface.storage + slot) == state &&
               surface.parent_resume && resume && state && state <= UINT64_MAX - 15 && dcb &&
               word(sp + 0x90) == dcb && word(sp + 0xa0) == state &&
               uint32_t(word(sp + 0xd4)) == 0x25 && word(sp + 0xd8) == surface.storage &&
               word(sp + 0xe8) == sp + 0x118 && word(sp + 0xf0) == resume &&
               word(sp + 0x100) == surface.target && word(sp + 0x108) == surface.storage &&
               word(sp + 0x118) == sp + 0x188 && word(sp + 0x120) == surface.parent_resume;
    }
};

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
