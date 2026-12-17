#pragma once
#include "ps5/cpu.hpp"
#include "runtime/agc_indirect.hpp"
#include "runtime/agc_viewport.hpp"

#include <array>
#include <span>

namespace ps5::runtime {
// Both context wrappers can reuse the same stack record. Match the
// producer and the exact copied bytes before publishing a new list count.
class PendingContextPair {
    uint64_t frame{}, wrapper{}, source{}, pair{};
public:
    bool pending() const { return frame != 0; }

    void copied(uint64_t sp, uint64_t caller, uint64_t address, uint64_t word) {
        if (pending() || !sp || !caller || !address) throw std::runtime_error("invalid_context_copy");
        frame = sp;
        wrapper = caller;
        source = address;
        pair = word;
    }

    uint64_t add(cpu::Engine& engine, const cpu::Registers& args, uint64_t caller,
                 uint64_t address, uint64_t word) {
        if (!pending() || args.rsp != frame || caller != wrapper || address != source ||
            word != pair || args.rsi != 1) throw std::runtime_error("invalid_context_add");
        const auto result = agc_cx_add(engine, args);
        *this = {};
        return result;
    }
};

struct PostDrawContext {
    uint64_t sp{}, resume{}, state{};
    uint32_t selector{0x20};
    // A surface wrapper inserts one extra caller between the state helper
    // and the update frame. Bind it to the same selected target.
    struct Wrapper {
        uint64_t target{}, slot{}, resume{}, outer{};
    } wrapper{};

    // After the new surface is synchronized, the same line state is
    // selected on this stack through a distinct return.
    bool repeats_lines(const PostDrawContext& first, const PostDrawContext& surface) const {
        return selector == 0x28 && first.selector == selector && surface.selector == 0x20 &&
               sp && sp == first.sp && sp == surface.sp &&
               state && state == first.state && surface.state && state != surface.state &&
               resume && first.resume && surface.resume && resume != first.resume &&
               resume != surface.resume && first.resume != surface.resume;
    }

    // The restore reuses the triangle state, but enters through a
    // different return. It never starts a fresh register list.
    bool restores(const PostDrawContext& lines, const PostDrawContext& triangles) const {
        return sp && sp == lines.sp && sp == triangles.sp && selector == 0x20 &&
               triangles.selector == selector && lines.selector == 0x28 &&
               state && state == triangles.state && state != lines.state &&
               resume && resume != triangles.resume && resume != lines.resume;
    }

    // The second line selection on the new page must follow the
    // triangle restore, with a different return from all three callers.
    bool after_restore(const PostDrawContext& lines, const PostDrawContext& restore,
                       const PostDrawContext& original) const {
        return restore.restores(lines, original) && repeats_lines(lines, restore) &&
               original.resume && original.resume != resume && original.resume != lines.resume;
    }

    // The state wrapper reuses the viewport stack. Check the loop exit
    // still held by its parent before accepting either register pair.
    bool after_tiles(uint64_t frame, uint64_t bias, auto word) const {
        return frame && frame == sp && frame <= UINT64_MAX - 0x11f &&
               bias && bias <= UINT64_MAX - 0x2d773e0 &&
               selector == 0x27 && resume == bias + 0x26299d && state == bias + 0x2d773e0 &&
               uint32_t(word(sp + 0x108)) == 11 && word(sp + 0x110) == (144ull << 32) &&
               word(sp + 0x118) == ((11ull << 32) | 2544);
    }

    static constexpr bool supports_selector(uint32_t value) {
        return value == 0x16 || value == 0x20 || value == 0x21 || value == 0x22 || value == 0x23 ||
               value == 0x24 || value == 0x27 || value == 0x28 || value == 0x31 || value == 0x32;
    }

    bool selected(uint64_t owner, auto word) const {
        if (!supports_selector(selector)) return false;
        const uint64_t slot = 0x948 + selector * 32 + 8;
        return owner && owner <= UINT64_MAX - slot - 7 && state && state <= UINT64_MAX - 19 &&
               word(owner + slot) == state;
    }

    // The surface wrapper can outlive the state helper that used this frame.
    bool wrapper_matches(uint64_t owner, auto&& word) const {
        if (!wrapper.resume || !owner || !sp || sp > UINT64_MAX - 0x228) return false;
        if (!wrapper.target || !wrapper.slot || !wrapper.outer ||
            owner > UINT64_MAX - wrapper.slot || owner + wrapper.slot > UINT64_MAX - 7 ||
            word(owner + wrapper.slot) != wrapper.target || word(sp + 0x128) != wrapper.target ||
            word(sp + 0x130) != owner || word(sp + 0x138) != sp + 0x1a8 ||
            word(sp + 0x140) != wrapper.resume || word(sp + 0x188) != owner || word(sp + 0x190) != owner ||
            word(sp + 0x1a8) != sp + 0x228 || word(sp + 0x1b0) != wrapper.outer) return false;
        return true;
    }

    static bool compute_selected(uint64_t owner, uint64_t record, auto&& word) {
        constexpr uint64_t slot = 0x950 + 7 * 32;
        return owner && owner <= UINT64_MAX - slot - 7 && record && record <= UINT64_MAX - 19 &&
               word(owner + slot) == record;
    }

    bool matches(uint64_t frame, uint64_t caller, uint64_t owner, uint64_t dcb, auto word) const {
        return matches_frame(frame, caller, owner, dcb, state, selector, word);
    }

    bool matches_compute(uint64_t caller, uint64_t owner, uint64_t dcb, uint64_t record, auto&& word) const {
        return wrapper.resume && compute_selected(owner, record, word) &&
               matches_frame(sp, caller, owner, dcb, record, 7, word);
    }

private:
    bool matches_frame(uint64_t frame, uint64_t caller, uint64_t owner, uint64_t dcb,
                       uint64_t record, uint32_t index, auto&& word) const {
        const bool wrapped = wrapper.resume != 0;
        if (!sp || sp != frame || sp > UINT64_MAX - (wrapped ? 0x228 : 0x1d8) ||
            !caller || !resume || !dcb || !selected(owner, word)) return false;
        if (wrapped && !wrapper_matches(owner, word)) return false;
        return word(sp + 0x68) == sp + 0xb8 && word(sp + 0x90) == dcb &&
               word(sp + 0xa0) == record && word(sp + 0xb8) == sp + 0xe8 &&
               word(sp + 0xc0) == caller && uint32_t(word(sp + 0xd4)) == index &&
               word(sp + 0xd8) == owner && word(sp + 0xe8) == sp + (wrapped ? 0x138 : 0x158) &&
               word(sp + 0xf0) == resume &&
               (wrapped || (word(sp + 0x138) == owner && word(sp + 0x158) == sp + 0x1d8));
    }
};

// The sampler's final acquire shares the inner wrapper with earlier
// updates. Follow the outer frames back to the selected state and
// to the target that was installed on the new register page.
struct SamplerRestore {
    uint64_t sp{}, wrapper{}, resume{};

    uint32_t selector{0x28};

    bool matches(uint64_t frame, uint64_t dcb, uint64_t owner, uint64_t slot, uint64_t target,
                 const PostDrawContext& state, auto word) const {
        return sp && frame == sp && sp <= UINT64_MAX - 0x198 &&
               wrapper && resume && dcb && owner && target && slot &&
               slot <= UINT64_MAX - 7 && owner <= UINT64_MAX - slot - 7 &&
               state.sp == sp + 0x40 && state.selector == selector && state.selected(owner, word) &&
               word(owner + slot) == target &&
               word(sp + 0xa0) == dcb && word(sp + 0xa8) == target &&
               word(sp + 0xb8) == target && word(sp + 0xc8) == sp + 0xf8 &&
               word(sp + 0xe0) == state.state && word(sp + 0xe8) == target &&
               word(sp + 0xf8) == sp + 0x128 && word(sp + 0x100) == wrapper &&
               word(sp + 0x110) == target && word(sp + 0x128) == sp + 0x198 &&
               word(sp + 0x130) == resume;
    }
};

// The 0x24 sampler keeps its input in three stack slots. Unlike the
// following viewport, it does not use a render target from the owner table.
inline bool outer_sampler(uint64_t sp, uint64_t bias, uint64_t dcb, uint64_t owner,
                          const PostDrawContext& state, auto word) {
    if (!bias || bias > UINT64_MAX - 0x2d74c5c || !sp || sp > UINT64_MAX - 0x1ef ||
        !dcb || !owner || state.sp != sp + 16 || state.selector != 0x24 ||
        state.resume != bias + 0x262830 || !state.selected(owner, word)) return false;
    const auto input = bias + 0x2d74c5c;
    return word(sp + 0xa0) == dcb && word(sp + 0xa8) == input &&
           word(sp + 0xb0) == state.state && word(sp + 0xb8) == input &&
           word(sp + 0xc8) == sp + 0xf8 && word(sp + 0xd0) == bias + 0x35fa &&
           word(sp + 0xd8) == sp + 0xf8 && word(sp + 0xe0) == input &&
           word(sp + 0xe8) == owner && word(sp + 0xf8) == sp + 0x168 &&
           word(sp + 0x100) == bias + 0x262848 && word(sp + 0x148) == owner &&
           word(sp + 0x150) == owner && word(sp + 0x168) == sp + 0x1e8;
}

// The input address is shared with the earlier sampler. This caller
// keeps the DCB instead of the owner in the inner frame and returns
// through the completed viewport loop.
inline bool restored_sampler(uint64_t sp, uint64_t bias, uint64_t dcb, uint64_t owner,
                             const PostDrawContext& previous, auto word) {
    if (!sp || sp > UINT64_MAX - 0x1ef || !dcb || !bias || bias > UINT64_MAX - 0x2d773e0 ||
        !previous.after_tiles(sp + 16, bias, word) || !previous.selected(owner, word)) return false;
    const auto input = bias + 0x2d74c5c;
    return word(sp + 0xa0) == dcb && word(sp + 0xa8) == input && word(sp + 0xb8) == input &&
           word(sp + 0xc8) == sp + 0xf8 && word(sp + 0xd0) == bias + 0x35fa &&
           word(sp + 0xd8) == sp + 0xf8 && word(sp + 0xe0) == input &&
           word(sp + 0xe8) == dcb && word(sp + 0xf8) == sp + 0x168 &&
           word(sp + 0x100) == bias + 0x2629ca && word(sp + 0x148) == owner &&
           word(sp + 0x150) == owner && word(sp + 0x168) == sp + 0x1e8;
}

struct PixelWriterSite {
    uint32_t words{}, inner{}, outer{};
};

struct NestedContext {
    uint64_t sp{}, resume{}, state{};
    uint32_t selector{0x25};
    uint32_t selector_slot{};

    bool config_owner(uint64_t frame, const NestedSurface& surface, uint64_t caller,
                      uint64_t dcb, auto word) const {
        if (selector == 0x1f || selector == 0x16) {
            // Both restarts use the same wrapper. Pin the parent, target
            // and state to the selected pass before accepting its UC pair.
            if (dcb <= 0x2d74368) return false;
            const auto bias = dcb - 0x2d74368;
            const bool inputs = selector == 0x16;
            return bias <= UINT64_MAX - 0x2d77320 &&
                   surface.parent_resume == bias + (inputs ? 0x262c3a : 0x262b4e) &&
                   surface.target == bias + (inputs ? 0x2d7635c : 0x2d76134) &&
                   state == bias + (inputs ? 0x2d77248 : 0x2d77320) && surface.resume == bias + 0x261d85 &&
                   resume == bias + 0x261d95 && caller == bias + 0x261637 &&
                   config_frame(frame, surface, caller, dcb, word) &&
                   word(surface.storage + (inputs ? 0x6f0 : 0x6d8)) == surface.target;
        }
        return (selector == 0x17 || selector == 0x18) && config_frame(frame, surface, caller, dcb, word);
    }

    // The post-clear caller appends to the live UC list. It must never
    // qualify as a restart, even with the same triangle pair and frame.
    bool clear_config_owner(uint64_t frame, const NestedSurface& surface, uint64_t caller,
                            uint64_t dcb, auto word) const {
        return selector == 0x1d && config_frame(frame, surface, caller, dcb, word) &&
               word(surface.storage + 0x6d8) == surface.target;
    }

    bool config_frame(uint64_t frame, const NestedSurface& surface, uint64_t caller,
                      uint64_t dcb, auto word) const {
        return frame && frame <= UINT64_MAX - 0x2c8 && caller &&
               state && state <= UINT64_MAX - 19 && matches(frame + 0x140, surface, dcb, word) &&
               word(frame + 0x1a8) == frame + 0x1f8 && word(frame + 0x200) == caller &&
               word(frame + 0x170) == (4ull << 32 | 0x242);
    }

    bool matches(uint64_t frame, const NestedSurface& surface, uint64_t dcb, auto word) const {
        // The nested selector uses a fixed state record, after the
        // surface upload. Both callers retain the same storage and target.
        const uint64_t slot = 0x950 + uint64_t(selector) * 32;
        if (selector_slot) {
            if (slot != selector_slot) return false;
        } else if (selector != 0x25 && selector != 0x17 && selector != 0x18 &&
                   selector != 0x1d && selector != 0x1f) return false;
        return sp >= 16 && frame == sp && sp <= UINT64_MAX - 0x188 &&
               surface.sp && surface.sp == sp - 16 && surface.storage && surface.target &&
               surface.storage <= UINT64_MAX - slot - 7 && word(surface.storage + slot) == state &&
               surface.parent_resume && resume && state && state <= UINT64_MAX - 15 && dcb &&
               word(sp + 0x90) == dcb && word(sp + 0xa0) == state &&
               word(sp + 0xb8) == sp + 0xe8 &&
               uint32_t(word(sp + 0xd4)) == selector && word(sp + 0xd8) == surface.storage &&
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
