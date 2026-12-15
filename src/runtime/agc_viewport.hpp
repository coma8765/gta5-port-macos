#pragma once
#include "gpu/commands.hpp"
#include "ps5/cpu.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
struct NestedSurface {
    uint64_t sp{}, resume{}, parent_resume{}, target{}, storage{};
};

inline bool valid_surface_frame(uint64_t sp, uint64_t dcb, uint64_t pass,
                                const NestedSurface& nested, auto word, uint64_t owner = 0, uint64_t target = 0,
                                uint64_t slot = 0x690) {
    if (bool(owner) != bool(target) || sp > UINT64_MAX - 0x198 || word(sp + 0xd8) != sp + 0xf8 || word(sp + 0xe8) != dcb)
        return false;
    // The nested caller passes the target directly in two frames. It
    // cannot consume a pass opened by the state-backed caller.
    if (nested.sp && sp == nested.sp) {
        return !owner && !pass && nested.target && nested.storage && nested.resume && nested.parent_resume &&
               word(sp + 0xf0) == nested.target && word(sp + 0x110) == nested.target &&
               word(sp + 0x118) == nested.storage && word(sp + 0xf8) == sp + 0x128 &&
               word(sp + 0x100) == nested.resume && word(sp + 0x128) == sp + 0x198 &&
               word(sp + 0x130) == nested.parent_resume;
    }
    const auto state = word(sp + 0x148);
    if (owner) {
        // Each post-draw target has its own storage slot and return.
        return (slot == 0x680 || slot == 0x690 || slot == 0x698 || slot == 0x6a0 || slot == 0x6b0 || slot == 0x6c0 ||
                slot == 0x6d0 || slot == 0x6e0 || slot == 0x6e8) && owner == state &&
               owner <= UINT64_MAX - slot - 7 && sp <= UINT64_MAX - 0x1e8 &&
               pass && word(sp + 0x100) == pass && word(sp + 0xf8) == sp + 0x168 &&
               word(sp + 0x150) == owner && word(sp + 0x168) == sp + 0x1e8 &&
               word(owner + slot) == target && word(sp + 0xf0) == target;
    }
    return word(sp + 0xf8) == sp + 0x168 && pass && word(sp + 0x100) == pass &&
           state && state <= UINT64_MAX - 0x687 && word(state + 0x680) == word(sp + 0xf0);
}

struct OuterViewport {
    using Bytes = std::array<uint8_t, 10 * 8>;
    uint64_t destination{};
    Bytes snapshot{};

    bool frame(uint64_t sp, uint64_t bias, uint64_t dcb, uint64_t owner, auto word,
               bool restore = false) const {
        const uint64_t resume = restore ? 0x262965 : 0x2628fb;
        return sp && sp <= UINT64_MAX - 0x22f && bias && bias <= UINT64_MAX - 0x263b32 &&
               owner && dcb && word(sp + 0x100) == dcb && word(sp + 0x138) == sp + 0x1a8 &&
               word(sp + 0x140) == bias + resume && word(sp + 0x188) == owner &&
               word(sp + 0x190) == owner && word(sp + 0x1a8) == sp + 0x228 &&
               word(sp + 0x1b0) == bias + 0x263b32;
    }

    // The second viewport opens a new list at the end of the first.
    // Preserve the last ten register pairs while the guest is executing.
    bool closes(cpu::Engine& engine, uint64_t table, uint64_t count, uint64_t next, uint32_t tile = 1) const {
        if (!destination || !table || !tile || count != (tile == 1 ? 71 : 10) || table > UINT64_MAX - 8 * count ||
            next != table + count * 8 || destination != next - snapshot.size()) return false;
        Bytes bytes{};
        return engine.memory().read(destination, bytes) == cpu::CopyResult::ok && bytes == snapshot;
    }

    // At loop exit the guest restores the original rectangle. The
    // preceding draw is still the last tile, not an additional slice.
    bool restored(uint64_t sp, auto word) const {
        return sp && sp <= UINT64_MAX - 0x16f &&
               word(sp + 0xc8) == 320 && word(sp + 0xd0) == 180 &&
               word(sp + 0xe8) == 320 && uint32_t(word(sp + 0xf0)) == 0 &&
               uint32_t(word(sp + 0x158)) == gpu::outer_stream_limit &&
               word(sp + 0x160) == (144ull << 32) &&
               word(sp + 0x168) == ((uint64_t(gpu::outer_stream_limit) << 32) |
                                    gpu::outer_first(gpu::outer_stream_limit - 1));
    }

    bool next_tile(uint64_t sp, auto word, uint32_t tile = 1) const {
        if (tile == gpu::outer_stream_limit) return restored(sp, word);
        if (!tile || tile >= gpu::outer_stream_limit) return false;
        const uint64_t left = tile % 4 * 320;
        const uint64_t top = tile / 4 * 180;
        const uint64_t right = left + 320;
        return sp && sp <= UINT64_MAX - 0x16f &&
               word(sp + 0xc8) == right && word(sp + 0xd0) == top + 180 &&
               word(sp + 0xe8) == ((top << 32) | right) && uint32_t(word(sp + 0xf0)) == left &&
               word(sp + 0x160) == (144ull << 32) && word(sp + 0x168) == ((uint64_t(tile) << 32) | gpu::outer_first(tile - 1));
    }

    // The guest can change both the stack values and the copied list
    // between callbacks. Preserve what was supplied to the copy.
    bool check(cpu::Engine& engine, uint64_t source, uint64_t dst, bool add) {
        Bytes bytes{};
        if (!dst || !source || dst > UINT64_MAX - sizeof(bytes) || source > UINT64_MAX - sizeof(bytes) ||
            engine.memory().read(source, bytes) != cpu::CopyResult::ok) return false;
        if (add) return destination == dst && bytes == snapshot;
        if (destination) return false;
        destination = dst;
        snapshot = bytes;
        return true;
    }
};

// The guest computes the values on its stack. Only the register IDs are
// fixed by the template. After memcpy the full table must match the stack.
template<size_t Count = 10>
inline bool valid_viewport_source(cpu::Engine& engine, uint64_t template_address, uint64_t source) {
    static_assert(Count == 10 || Count == 16); // Viewport or color target.
    using Words = std::array<uint32_t, 2 * Count>;
    std::array<uint8_t, sizeof(Words)> expected{}, data{};
    auto& memory = engine.memory();
    if (!template_address || !source ||
        memory.read(template_address, expected) != cpu::CopyResult::ok ||
        memory.read(source, data) != cpu::CopyResult::ok) return false;
    const auto ids = std::bit_cast<Words>(expected);
    const auto pairs = std::bit_cast<Words>(data);
    for (size_t i = 0; i < pairs.size(); i += 2)
        if (pairs[i] != ids[i]) return false;
    return true;
}

template<size_t Count = 10>
inline bool valid_viewport(cpu::Engine& engine, uint64_t template_address, uint64_t source,
                           uint64_t table_destination, bool copied) {
    std::array<uint8_t, Count * 8> src{}, dst{};
    if (!table_destination || !engine.gpu_readable(table_destination, src.size()) ||
        !valid_viewport_source<Count>(engine, template_address, source)) return false;
    return !copied || (engine.memory().read(source, src) == cpu::CopyResult::ok &&
                       engine.memory().read(table_destination, dst) == cpu::CopyResult::ok && src == dst);
}
}
