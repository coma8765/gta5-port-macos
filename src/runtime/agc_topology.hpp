#pragma once
#include "ps5/cpu.hpp"
#include "runtime/agc_pair.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
// The clear leaves the render target installed while the guest selects
// triangle state. Recheck both slots against the pinned profile.
inline bool valid_post_clear_selection(cpu::Engine& engine, uint64_t bias, const NestedSurface& surface,
                                       uint32_t selector = 0x1d) {
    auto matches = [&](uint64_t offset, auto value) {
        std::array<uint8_t, sizeof(value)> bytes{};
        return engine.memory().read(surface.storage + offset, bytes) == cpu::CopyResult::ok &&
               std::bit_cast<decltype(value)>(bytes) == value;
    };
    if (selector == 0x16) {
        return bias && bias <= UINT64_MAX - 0x2d77248 && surface.storage &&
               surface.storage <= UINT64_MAX - 0xc17 && surface.resume == bias + 0x261d85 &&
               surface.parent_resume == bias + 0x262c3a && surface.target == bias + 0x2d7635c &&
               matches(0x6f0, surface.target) && matches(0xc08, 0u) && matches(0xc10, bias + 0x2d77248);
    }
    const bool next = selector == 0x1f;
    if ((!next && selector != 0x1d) || bias > UINT64_MAX - 0x2d77320 || !surface.storage ||
        surface.storage > UINT64_MAX - (next ? 0xd37 : 0xcf7) || surface.resume != bias + 0x261d85 ||
        surface.parent_resume != bias + (next ? 0x262b4e : 0x262ac2) || surface.target != bias + 0x2d76134)
        return false;
    return matches(0x6d8, surface.target) && matches(next ? 0xd28 : 0xce8, 0u) &&
           matches(next ? 0xd30 : 0xcf0, bias + (next ? 0x2d77320 : 0x2d772f0));
}

// Shared graphics data only. The caller chain, outer owner and allowed
// returns remain separate requirements of valid_topology.
struct TopologyState {
    uint64_t sp, dcb;
    uint32_t expected;
    bool lines;

    uint64_t selector_offset() const { return 0x948 + expected * 32; }

    bool selected(auto& read, uint64_t owner, uint64_t slot, uint64_t expected_state) const {
        uint64_t selected{}, saved{};
        if (!read(owner + slot, selected) || selected != expected_state || !read(sp + 0x1c0, saved))
            return false;
        // The high dword holds the selected mode for lines.
        return lines ? selected <= UINT32_MAX && saved == (selected | (1ull << 32)) : saved == selected;
    }

    bool inputs(auto& read, uint64_t& state) const {
        uint64_t saved_dcb{};
        uint32_t index{};
        return read(sp + 0x1c8, saved_dcb) && saved_dcb == dcb &&
               read(sp + 0x1f4, index) && index == expected &&
               read(sp + 0x1f8, state) && state && state <= UINT64_MAX - selector_offset() - 3;
    }

    bool mode(auto& read, uint64_t state) const {
        uint32_t selector{}, saved_selector{}, topology{};
        return read(state + selector_offset(), selector) && selector == (lines ? 1u : 0u) &&
               read(sp + 0x1d4, saved_selector) && saved_selector == selector &&
               read(dcb + 0x41c, topology) && topology == (lines ? 2u : 4u);
    }
};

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
    const bool lines = post && post->selector == 0x28;
    const TopologyState data{sp, dcb, nested ? nested->selector : post ? post->selector : 0x26, lines};
    if (!frame(0x1a8, 0x1d8, lines ? 0x1c826 : 0x1c839) || !frame(0x1d8, 0x208, 0x26165a)) return false;
    if (nested) {
        uint64_t target{}, selected{};
        const bool inputs = nested->selector == 0x16;
        if (inputs || nested->selector == 0x1d || nested->selector == 0x1f) {
            uint32_t index{};
            uint64_t saved{}, owner_a{}, owner_b{};
            const auto record = inputs ? 0x2d77248 : nested->selector == 0x1f ? 0x2d77320 : 0x2d772f0;
            if ((inputs && nested->selector_slot != 0xc10) ||
                !valid_post_clear_selection(engine, bias, *surface, nested->selector) ||
                nested->state != bias + record || nested->resume != bias + 0x261d95 ||
                sp > UINT64_MAX - 0x328 || !frame(0x2a8, 0x328, 0x263b32) ||
                !read(sp + 0x1c0, saved) || saved != nested->state ||
                !read(sp + 0x21c, index) || index != nested->selector ||
                !read(sp + 0x288, owner_a) || owner_a != surface->storage ||
                !read(sp + 0x290, owner_b) || owner_b != surface->storage) return false;
        } else if (nested->selector != 0x25 && nested->selector != 0x17 && nested->selector != 0x18) return false;
        const uint64_t slot = 0x950 + nested->selector * 32;
        if (!surface || nested->sp != sp + 0x120 || surface->sp != sp + 0x110 ||
            !nested->state || !nested->resume || !surface->parent_resume ||
            !surface->storage || surface->storage > UINT64_MAX - slot - 7 ||
            !read(surface->storage + slot, selected) || selected != nested->state ||
            !read(sp + 0x220, target) || !target || target != surface->target ||
            !frame(0x208, 0x238, nested->resume - bias) ||
            !frame(0x238, 0x2a8, surface->parent_resume - bias)) return false;
    } else if (post) {
        uint64_t parent{};
        const uint64_t slot = 0x948 + uint64_t(post->selector) * 32 + 8;
        const uint64_t resume = post->resume - bias;
        switch (post->selector) {
        case 0x20:
            if (resume != 0x262334 && resume != 0x2623a1 &&
                resume != 0x262428 && resume != 0x26247d &&
                resume != 0x262501 && resume != 0x2625f3 && resume != 0x262613 &&
                resume != 0x2626c1) return false;
            break;
        case 0x22: if (resume != 0x2623e8) return false; break;
        case 0x23: if (resume != 0x262408) return false; break;
        case 0x24: if (resume != 0x2623c8 && resume != 0x262830) return false; break;
        case 0x16:
        case 0x21:
        case 0x27: {
            uint64_t exit{}, count{}, range{};
            uint32_t input{};
            if (post->selector == 0x21 && (!read(sp + 0x1f0, input) || input != bias + 0x2d74c5c))
                return false;
            if (post->selector == 0x16 && post->state != bias + 0x2d77248) return false;
            if ((post->selector == 0x16 ? resume != 0x262c84 :
                 post->selector == 0x21 ? resume != 0x262a32 && resume != 0x262c64 : resume != 0x26299d) ||
                !read(sp + 0x228, exit) || uint32_t(exit) != 11 ||
                !read(sp + 0x230, count) || count != (144ull << 32) ||
                !read(sp + 0x238, range) || range != ((11ull << 32) | 2544)) return false;
            break;
        }
        case 0x32: if (resume != 0x2626e1) return false; break;
        case 0x31: if (resume != 0x262633) return false; break;
        case 0x28:
            if (resume != 0x262381 && resume != 0x26245d &&
                resume != 0x2624c6 && resume != 0x2625d3) return false;
            break;
        default: return false;
        }
        if (!owner || owner > UINT64_MAX - slot - 7 || sp > UINT64_MAX - 0x2f8 ||
            post->sp != sp + 0x120 || !post->state ||
            !frame(0x208, 0x278, resume) || !read(sp + 0x278, parent) || parent != sp + 0x2f8 ||
            !data.selected(read, owner, slot, post->state)) return false;
    } else if (!frame(0x208, 0x278, 0x2621e1)) {
        // The second bind is qualified only for the path that skipped the optional draw.
        uint64_t input{};
        if (!frame(0x208, 0x278, 0x2622b2) || !read(sp + 0x288, input) || input) return false;
    }
    uint64_t state{}, outer_state{};
    return data.inputs(read, state) &&
           (!nested || state == surface->storage) && (!post || state == owner) &&
           read(sp + (nested ? 0x228 : 0x258), outer_state) && outer_state == state &&
           data.mode(read, state);
}

// The fourth topology caller returns directly to the update frame.
// Its local mode overwrites the upper half of one saved owner pointer.
enum class DirectReturn : uint64_t { topology = 0x1c85f, views = 0x1c87c, config = 0x1c887, draw = 0x1c895 };

inline bool valid_direct_topology(cpu::Engine& engine, uint64_t sp, uint64_t dcb, uint64_t bias,
                                  uint64_t owner, DirectReturn caller = DirectReturn::topology) {
    if (!sp || sp > UINT64_MAX - 0x2b8 || !owner || owner > UINT32_MAX ||
        bias > UINT64_MAX - 0x2d74787 || dcb != bias + 0x2d74368) return false;
    std::array<uint8_t, 20 * sizeof(uint64_t)> bytes{};
    std::array<uint8_t, 4> mode{};
    if (engine.memory().read(sp + 0x1a8, bytes) != cpu::CopyResult::ok ||
        engine.memory().read(dcb + 0x41c, mode) != cpu::CopyResult::ok ||
        std::bit_cast<uint32_t>(mode) != 4) return false;
    auto saved = std::bit_cast<std::array<uint64_t, 20>>(bytes);
    return saved[0] == sp + 0x1c8 && saved[1] == bias + uint64_t(caller) &&
           saved[2] == (owner | (5ull << 32)) && saved[3] == dcb &&
           saved[4] == sp + 0x238 && saved[5] == bias + 0x26273c &&
           saved[14] == owner && saved[15] == owner &&
           saved[18] == sp + 0x2b8 && saved[19] == bias + 0x263b32;
}

// The resource writer takes over the topology frame. Its parent returns
// to the same update but the inner return now follows the shader call.
inline bool valid_direct_writer(cpu::Engine& engine, uint64_t sp, uint64_t dcb, uint64_t bias,
                                uint64_t owner) {
    if (sp <= 0x110 || !valid_direct_topology(engine, sp - 0x110, dcb, bias, owner, DirectReturn::views))
        return false;
    std::array<uint8_t, 16> bytes{};
    return engine.memory().read(sp + 0x68, bytes) == cpu::CopyResult::ok &&
           std::bit_cast<std::array<uint64_t, 2>>(bytes) ==
               std::array<uint64_t, 2>{sp + 0x98, bias + 0x24edd};
}

inline bool valid_target_topology(cpu::Engine& engine, uint64_t sp, uint64_t dcb, uint64_t bias,
                                  const NestedSurface& surface, uint32_t selector = 0x25,
                                  DirectReturn caller = DirectReturn::topology) {
    // This caller supplies topology four directly, without the selector
    // helper frame. Read the saved outer frames as one bounded range.
    if (!sp || sp > UINT64_MAX - 0x268 || bias > UINT64_MAX - 0x2d74787 ||
        dcb != bias + 0x2d74368 || surface.sp != sp + 0xd0 || !surface.storage ||
        !surface.target || !surface.parent_resume) return false;
    if (selector == 0x16 || selector == 0x1d || selector == 0x1f) {
        // Both the topology call and the SH writer retain the same update
        // frame. The selector helper has already returned at this point.
        if ((caller != DirectReturn::topology && caller != DirectReturn::views &&
             caller != DirectReturn::config && caller != DirectReturn::draw) ||
            !valid_post_clear_selection(engine, bias, surface, selector) || sp > UINT64_MAX - 0x2e8)
            return false;
        std::array<uint8_t, 48> outer{};
        if (engine.memory().read(sp + 0x248, outer) != cpu::CopyResult::ok) return false;
        const auto frame = std::bit_cast<std::array<uint64_t, 6>>(outer);
        if (frame[0] != surface.storage || frame[1] != surface.storage ||
            frame[4] != sp + 0x2e8 || frame[5] != bias + 0x263b32) return false;
    } else if (selector != 0x25 && selector != 0x17 && selector != 0x18) return false;
    std::array<uint64_t, 12> saved{};
    std::array<uint8_t, sizeof(saved)> data{};
    std::array<uint8_t, 4> topology{};
    if (engine.memory().read(sp + 0x1a8, data) != cpu::CopyResult::ok ||
        engine.memory().read(dcb + 0x41c, topology) != cpu::CopyResult::ok ||
        std::bit_cast<uint32_t>(topology) != 4) return false;
    saved = std::bit_cast<decltype(saved)>(data);
    return saved[0] == sp + 0x1c8 && saved[1] == bias + uint64_t(caller) &&
           saved[2] == surface.storage && saved[3] == dcb &&
           saved[4] == sp + 0x1f8 && saved[5] == bias + 0x261d9f &&
           (saved[6] >> 32) == selector && saved[7] == surface.target &&
           saved[8] == surface.storage && saved[10] == sp + 0x268 &&
           saved[11] == surface.parent_resume;
}

inline bool valid_nested_writer(cpu::Engine& engine, uint64_t sp, uint64_t dcb, uint64_t bias,
                                const NestedSurface& target, uint32_t selector = 0x17) {
    if (sp <= 0x110 || (selector != 0x16 && selector != 0x17 && selector != 0x18 && selector != 0x1d && selector != 0x1f) ||
        !valid_target_topology(engine, sp - 0x110, dcb, bias, target, selector, DirectReturn::views))
        return false;
    std::array<uint8_t, 16> bytes{};
    return engine.memory().read(sp + 0x68, bytes) == cpu::CopyResult::ok &&
           std::bit_cast<std::array<uint64_t, 2>>(bytes) ==
               std::array<uint64_t, 2>{sp + 0x98, bias + 0x24edd};
}
}
