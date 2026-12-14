#pragma once
#include "ps5/cpu.hpp"
#include "runtime/agc_pair.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
// Use the UC copy's stack pointer as the common anchor. The inner frames
// change during interpolation and primitive setup, but these callers remain.
inline bool valid_topology(cpu::Engine& engine, uint64_t sp, uint64_t dcb, uint64_t bias,
                           const NestedContext* nested = nullptr, const NestedSurface* surface = nullptr,
                           const PostDrawContext* post = nullptr, uint64_t owner = 0) {
    static_assert(std::endian::native == std::endian::little);
    if ((post && nested) || bool(post) != bool(owner) || bool(nested) != bool(surface) ||
        !sp || sp > UINT64_MAX - 0x2a8 || bias > UINT64_MAX - 0x2d74368 - 0x41c - 3 ||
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
    if (nested) {
        uint64_t target{}, selected{};
        if (!surface || nested->sp != sp + 0x120 || surface->sp != sp + 0x110 ||
            !nested->state || !nested->resume || !surface->parent_resume ||
            !surface->storage || surface->storage > UINT64_MAX - 0xdf7 ||
            !read(surface->storage + 0xdf0, selected) || selected != nested->state ||
            !read(sp + 0x220, target) || !target || target != surface->target ||
            !frame(0x208, 0x238, nested->resume - bias) ||
            !frame(0x238, 0x2a8, surface->parent_resume - bias)) return false;
    } else if (post) {
        uint64_t selected{}, saved{}, parent{};
        if (!owner || owner > UINT64_MAX - 0xd57 || sp > UINT64_MAX - 0x2f8 ||
            post->sp != sp + 0x120 || !post->state || post->resume != bias + 0x262334 ||
            !frame(0x208, 0x278, 0x262334) || !read(sp + 0x278, parent) || parent != sp + 0x2f8 ||
            !read(owner + 0xd50, selected) || selected != post->state ||
            !read(sp + 0x1c0, saved) || saved != selected) return false;
    } else if (!frame(0x208, 0x278, 0x2621e1)) {
        // The second bind is qualified only for the path that skipped the optional draw.
        uint64_t input{};
        if (!frame(0x208, 0x278, 0x2622b2) || !read(sp + 0x288, input) || input) return false;
    }
    // Each caller uses its own selector slot. Selector zero chooses
    // topology four, which the guest stores before writing the UC pair.
    const uint32_t expected = nested ? 0x25 : post ? 0x20 : 0x26;
    const uint64_t selector_offset = 0x948 + expected * 32;
    uint64_t saved_dcb{}, state{}, outer_state{};
    uint32_t index{}, selector{}, saved_selector{}, topology{};
    return read(sp + 0x1c8, saved_dcb) && saved_dcb == dcb &&
           read(sp + 0x1f4, index) && index == expected &&
           read(sp + 0x1f8, state) && state && state <= UINT64_MAX - selector_offset - 3 &&
           (!nested || state == surface->storage) && (!post || state == owner) &&
           read(sp + (nested ? 0x228 : 0x258), outer_state) && outer_state == state &&
           read(state + selector_offset, selector) && selector == 0 &&
           read(sp + 0x1d4, saved_selector) && saved_selector == selector &&
           read(dcb + 0x41c, topology) && topology == 4;
}

inline bool valid_target_topology(cpu::Engine& engine, uint64_t sp, uint64_t dcb, uint64_t bias,
                                  const NestedSurface& surface) {
    // This caller supplies topology four directly, without the selector
    // helper frame. Read the saved outer frames as one bounded range.
    if (!sp || sp > UINT64_MAX - 0x268 || bias > UINT64_MAX - 0x2d74787 ||
        dcb != bias + 0x2d74368 || surface.sp != sp + 0xd0 || !surface.storage ||
        !surface.target || !surface.parent_resume) return false;
    std::array<uint64_t, 12> saved{};
    std::array<uint8_t, sizeof(saved)> data{};
    std::array<uint8_t, 4> topology{};
    if (engine.memory().read(sp + 0x1a8, data) != cpu::CopyResult::ok ||
        engine.memory().read(dcb + 0x41c, topology) != cpu::CopyResult::ok ||
        std::bit_cast<uint32_t>(topology) != 4) return false;
    saved = std::bit_cast<decltype(saved)>(data);
    return saved[0] == sp + 0x1c8 && saved[1] == bias + 0x1c85f &&
           saved[2] == surface.storage && saved[3] == dcb &&
           saved[4] == sp + 0x1f8 && saved[5] == bias + 0x261d9f &&
           (saved[6] >> 32) == 0x25 && saved[7] == surface.target &&
           saved[8] == surface.storage && saved[10] == sp + 0x268 &&
           saved[11] == surface.parent_resume;
}
}
