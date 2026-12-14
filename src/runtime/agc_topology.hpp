#pragma once
#include "ps5/cpu.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
// Use the UC copy's stack pointer as the common anchor. The inner frames
// change during interpolation and primitive setup, but these callers remain.
inline bool valid_topology(cpu::Engine& engine, uint64_t sp, uint64_t dcb, uint64_t bias) {
    static_assert(std::endian::native == std::endian::little);
    if (!sp || sp > UINT64_MAX - 0x28f || bias > UINT64_MAX - 0x2d74368 - 0x41c - 3 ||
        dcb != bias + 0x2d74368) return false;
    auto read = [&](uint64_t address, auto& value) {
        return engine.memory().read(address, {reinterpret_cast<uint8_t*>(&value), sizeof(value)}) ==
               cpu::CopyResult::ok;
    };
    auto frame = [&](uint64_t offset, uint64_t parent, uint64_t resume) {
        std::array<uint64_t, 2> words{};
        return read(sp + offset, words) && words[0] == sp + parent && words[1] == bias + resume;
    };
    if (!frame(0x1a8, 0x1d8, 0x1c839) || !frame(0x1d8, 0x208, 0x26165a)) return false;
    if (!frame(0x208, 0x278, 0x2621e1)) {
        // The second bind is qualified only for the path that skipped the optional draw.
        uint64_t input{};
        if (!frame(0x208, 0x278, 0x2622b2) || !read(sp + 0x288, input) || input) return false;
    }
    // The outer caller passes constant index 0x26. Selector zero chooses
    // topology four, which the guest stores before writing the UC pair.
    constexpr uint64_t selector_offset = 0x948 + 0x26 * 32;
    uint64_t saved_dcb{}, state{}, outer_state{};
    uint32_t index{}, selector{}, saved_selector{}, topology{};
    return read(sp + 0x1c8, saved_dcb) && saved_dcb == dcb &&
           read(sp + 0x1f4, index) && index == 0x26 &&
           read(sp + 0x1f8, state) && state && state <= UINT64_MAX - selector_offset - 3 &&
           read(sp + 0x258, outer_state) && outer_state == state &&
           read(state + selector_offset, selector) && selector == 0 &&
           read(sp + 0x1d4, saved_selector) && saved_selector == selector &&
           read(dcb + 0x41c, topology) && topology == 4;
}
}
