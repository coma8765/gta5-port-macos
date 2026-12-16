#pragma once
#include "runtime/agc_compute_guard.hpp"
#include "runtime/native_startup.hpp"
#include "runtime/agc_topology.hpp"
#include "runtime/agc_pixel_frame.hpp"

namespace ps5::runtime {
inline bool valid_vertex_copy(cpu::Engine& engine, const cpu::Registers& r, const PlatformCall& site,
                              const NestedSurface& surface, uint64_t dcb, uint64_t base) {
    constexpr uint64_t size = 4 * 1024 * 1024, tail = 3 * 4096 + 512;
    const auto sp = site.rsp, vertices = site.options;
    if (!site.callers || !sp || sp > UINT64_MAX - 232 || r.rsp != sp ||
        r.rsi != site.source || r.rdi != site.output || site.length != 32 || r.rdx != site.length ||
        !vertices || vertices > (1ull << 48) - 192 || !engine.gpu_readable(vertices, 192) ||
        dcb < 36 || r.rsi != dcb - 36 || !valid_command_buffer(engine, dcb, base, 0) ||
        r.rdi != base + size - tail) return false;

    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes{};
        if (engine.memory().read(address, bytes) != cpu::CopyResult::ok) return uint64_t{};
        return std::bit_cast<uint64_t>(bytes);
    };
    if (!surface.storage || !surface.target || !surface.parent_resume ||
        !site.return_pc || word(sp) != site.return_pc || !site.callers->matches(r, word) ||
        word(sp + 56) != surface.storage || word(sp + 64) != dcb || word(sp + 72) != sp + 120 ||
        word(sp + 96) != surface.target || word(sp + 104) != surface.storage ||
        word(sp + 120) != sp + 232 || word(sp + 128) != surface.parent_resume ||
        word(dcb + 24) != r.rdi) return false;

    // The two interleaved views address the first and second halves
    // of each of six 32-byte records. Preserve the format words verbatim.
    for (uint64_t offset : {0u, 16u}) {
        const auto address = word(r.rsi + offset);
        if ((address & 0xffffffffffffull) != vertices + offset ||
            ((address >> 48) & 0x3fff) != 32 || uint32_t(word(r.rsi + offset + 8)) != 6)
            return false;
    }
    return true;
}

using VertexDescriptors = std::array<uint8_t, 32>;

// The copy helper has returned. Its outer frames still own the target
// and both views must match the descriptor bytes staged for this draw.
inline bool valid_vertex_config(cpu::Engine& engine, uint64_t sp, uint64_t id, uint64_t dst,
                                bool copied, const PlatformCall& upload, const NestedSurface& surface,
                                uint64_t dcb, uint64_t base, const VertexDescriptors& staged, bool drawing = false) {
    constexpr uint64_t tail = 4 * 1024 * 1024 - 3 * 4096;
    if (!sp || sp > UINT64_MAX - 0x128 || sp + 64 != upload.rsp || !id ||
        !upload.callers || !upload.callers->parent_resume || !surface.storage || !surface.target ||
        !surface.parent_resume || !valid_command_buffer(engine, dcb, base, 0) ||
        dst < base + tail || dst > base + tail + 4096 - 8 || (dst & 7) ||
        upload.output != base + tail - 512 || upload.source != dcb - 36) return false;
    auto& memory = engine.memory();
    auto word = [&](uint64_t address) -> std::optional<uint64_t> {
        std::array<uint8_t, 8> bytes{};
        if (memory.read(address, bytes) != cpu::CopyResult::ok) return {};
        return std::bit_cast<uint64_t>(bytes);
    };
    if (word(dcb + 24) != upload.output || word(sp + 0x78) != surface.storage ||
        word(sp + 0x80) != dcb || word(sp + 0x88) != sp + 0xb8 ||
        word(sp + 0x90) != upload.callers->parent_resume || word(sp + 0xa0) != surface.target ||
        word(sp + 0xa8) != surface.storage || word(sp + 0xb8) != sp + 0x128 ||
        word(sp + 0xc0) != surface.parent_resume) return false;
    VertexDescriptors current{};
    for (auto address : {upload.source, upload.output})
        if (memory.read(address, current) != cpu::CopyResult::ok || current != staged) return false;

    // The wrapper supplies one template register with a zero value.
    std::array<uint8_t, 4> reg{};
    if (memory.read(id, reg) != cpu::CopyResult::ok) return false;
    const uint64_t pair = std::bit_cast<uint32_t>(reg);
    // The draw CALL reuses the old source slot for its return PC. The
    // committed table entry remains live and must still match the template.
    return pair && (drawing || word(sp + 0x50) == pair) && (!(copied || drawing) || word(dst) == pair);
}

// A new register page separates the last stream descriptor block from
// the direct draw. Never derive the destination by subtracting one block.
struct DirectTail {
    static constexpr uint64_t previous = 0x3fca00;
    static constexpr uint64_t page = 0x3fba00;
    static constexpr uint64_t slot = page - 512;
    uint64_t writer{};
    const NestedSurface* nested{};
    uint32_t selector{0x17};

    // The outer update keeps the existing CX page. Its list restarts
    // after the 35 previous pairs and the 62 pairs from the sampled pass.
    bool outer{};
    uint32_t tile{};
    bool tile_owner(uint64_t sp, auto word, uint32_t index) const {
        if (!index || index >= gpu::outer_stream_limit) return false;
        const uint64_t first = gpu::outer_first(index);
        // While the SH packet is written, the parent retains the first
        // record, the count and the viewport iteration in packed fields.
        return sp && sp <= UINT64_MAX - 0x10f && word(sp + 0xc0) == (144ull << 32) &&
               uint32_t(word(sp + 0xc8)) == first && word(sp + 0x100) == (144ull << 32) &&
               word(sp + 0x108) == ((uint64_t(index) << 32) | first);
    }
    bool after_inputs() const { return nested && selector == 0x16; }
    bool after_static() const { return nested && selector == 0x1f; }
    bool post_clear() const { return nested && selector == 0x1d; }
    bool adjacent() const { return nested && (selector == 0x18 || post_clear()); }
    uint64_t source_slot() const {
        if (outer) return slot - 4096 - (1024 + 512 * tile);
        // The cleared target still owns the CX page. The two nested
        // blocks and eleven viewport draws precede this allocation.
        if (post_clear()) return register_page() - (2 + gpu::outer_stream_limit) * 512;
        // The last static descriptor sits just above the relocated
        // interpolant page, which the next clone must skip entirely.
        if (after_static()) return register_page() + 4096;
        if (adjacent() || after_inputs()) return register_page() - 512;
        return nested ? slot : previous;
    }
    uint64_t register_page() const {
        if (after_static() || after_inputs()) {
            constexpr auto layout = SplitLayout::for_call(ListSplit::after_static);
            return 4 * 1024 * 1024 - layout.new_page;
        }
        return (nested || outer) ? slot - 4096 : page;
    }
    uint64_t register_table() const {
        if (post_clear()) return register_page() + 268 * 8;
        const auto prior_pairs = tile ? 168 + 10 * (tile - 1) : 97;
        return register_page() + (outer ? prior_pairs : (adjacent() || after_inputs()) ? 35 : 0) * 8;
    }
    uint64_t destination_slot() const {
        // The input pass allocates its pixel block between the two descriptors.
        if (after_inputs()) return source_slot() - 128 - 512;
        return source_slot() - (outer || adjacent() ? 512 : 4096 + 512);
    }

    bool owner_matches(cpu::Engine& engine, uint64_t dcb, uint64_t bias, uint64_t owner,
                       DirectReturn caller) const {
        if (outer || tile || writer <= 0x110) return false;
        if (nested) return (selector == 0x17 || adjacent() || after_static() || after_inputs()) && nested->storage == owner &&
            valid_target_topology(engine, writer - 0x110, dcb, bias, *nested, selector, caller);
        return valid_direct_topology(engine, writer - 0x110, dcb, bias, owner, caller);
    }

    bool views(cpu::Engine& engine, uint64_t sp, uint64_t dcb, uint64_t base, uint64_t cursor,
               uint64_t bias, uint64_t owner, const PlatformCall& first, const VertexDescriptors& staged,
               DirectReturn caller) const {
        if (writer <= 0x110 || !cursor || !owner_matches(engine, dcb, bias, owner, caller) ||
            sp != writer + 0x70 || !valid_command_buffer(engine, dcb, base, cursor, true, base + destination_slot()) ||
            first.source != dcb - 36 || first.length != staged.size() || !first.options ||
            first.options > (1ull << 48) - 192 || !engine.gpu_readable(first.options, 192)) return false;
        const auto words = std::bit_cast<std::array<uint64_t, 4>>(staged);
        for (auto i : {0u, 2u})
            if ((words[i] & 0xffffffffffffull) != first.options + i * 8 ||
                ((words[i] >> 48) & 0x3fff) != 32 || uint32_t(words[i + 1]) != 6) return false;
        VertexDescriptors bytes{};
        return engine.memory().read(first.source, bytes) == cpu::CopyResult::ok && bytes == staged &&
               (caller == DirectReturn::views ||
                (engine.memory().read(base + destination_slot(), bytes) == cpu::CopyResult::ok && bytes == staged));
    }

    bool config(cpu::Engine& engine, uint64_t sp, uint64_t dcb, uint64_t base, uint64_t cursor,
                uint64_t bias, uint64_t owner, const PlatformCall& first, const VertexDescriptors& staged,
                uint64_t id, uint64_t dst, bool copied, bool draw = false) const {
        if (sp > UINT64_MAX - 0x50 ||
            !views(engine, sp + 64, dcb, base, cursor, bias, owner, first, staged,
                   draw ? DirectReturn::draw : DirectReturn::config) ||
            dst < base + 0x3fd000 || dst > base + 0x3fdff8 || dst % 8 || !engine.gpu_readable(dst, 8))
            return false;
        std::array<uint8_t, 4> reg{};
        if (!id || engine.memory().read(id, reg) != cpu::CopyResult::ok ||
            std::bit_cast<uint32_t>(reg) != 0x24a) return false;
        auto zero_base = [&](uint64_t address) {
            std::array<uint8_t, 8> bytes{};
            return engine.memory().read(address, bytes) == cpu::CopyResult::ok &&
                   std::bit_cast<uint64_t>(bytes) == 0x24a;
        };
        return (draw || zero_base(sp + 0x50)) && (!(copied || draw) || zero_base(dst));
    }

    bool matches(cpu::Engine& engine, const cpu::Registers& args, uint64_t bias, uint64_t dcb,
                 uint64_t base, uint64_t cursor, uint64_t owner, const VertexDescriptors& staged) const {
        if (tile && (!outer || !tile_owner(writer, [&](uint64_t a) {
                std::array<uint8_t, 8> bytes{};
                return engine.memory().read(a, bytes) == cpu::CopyResult::ok
                    ? std::bit_cast<uint64_t>(bytes) : uint64_t{};
            }, tile))) return false;
        if (writer <= 0x110 || writer > UINT64_MAX - 0x1a8 || args.rsp != writer + 64 ||
            args.rbp != args.rsp + 0x28 || !cursor || args.rdx != 512 ||
            !valid_command_buffer(engine, dcb, base, cursor, true, base + destination_slot()) ||
            args.rsi != base + source_slot() || args.rdi != base + destination_slot() ||
            (outer ? (nested || !valid_outer_writer(engine, writer, dcb, bias, owner, true))
                   : !owner_matches(engine, dcb, bias, owner, DirectReturn::views))) return false;
        std::array<uint8_t, 16> frame{};
        VertexDescriptors live{};
        return engine.memory().read(args.rbp, frame) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint64_t, 2>>(frame) ==
                   std::array<uint64_t, 2>{writer + 0x98, bias + 0x24ee9} &&
               engine.memory().read(args.rsi, live) == cpu::CopyResult::ok && live == staged;
    }
};

// The next primitive writer clones the previous 512-byte block into
// the adjacent downward allocation. Neither block may touch commands.
inline bool valid_tail_copy(cpu::Engine& engine, const cpu::Registers& r, uint64_t bias,
                            uint64_t dcb, uint64_t base, uint64_t cursor, const VertexDescriptors& staged,
                            bool following = false, uint64_t restored_tail = 0) {
    constexpr uint64_t tail = 4 * 1024 * 1024 - 3 * 4096;
    const auto sp = r.rsp;
    if (!sp || sp > UINT64_MAX - 0x1b8 || !bias || bias > UINT64_MAX - 0x263b32 ||
        !cursor || !valid_command_buffer(engine, dcb, base, cursor, true) ||
        r.rbp != sp + 0x28 || r.rdx != 512 || r.rdi != r.rsi - 512) return false;
    // After the input draw the previous descriptor is below the relocated CX page.
    if (restored_tail) {
        if (!following || restored_tail != base + 4 * 1024 * 1024 - 0x8880 || r.rsi != restored_tail)
            return false;
    } else if (r.rsi != base + tail - (following ? 1024 : 512)) return false;
    const auto parent = restored_tail ? 0x262c72 : following ? 0x2623d6 : 0x26236f;
    auto frame = [&](uint64_t offset, uint64_t parent, uint64_t resume) {
        std::array<uint8_t, 16> data{};
        return engine.memory().read(sp + offset, data) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint64_t, 2>>(data) ==
                   std::array<uint64_t, 2>{sp + parent, bias + resume};
    };
    std::array<uint8_t, 8> down{};
    VertexDescriptors source{};
    return frame(0x28, 0x58, 0x24ee9) && frame(0x58, 0x98, 0x1a242) &&
           frame(0x98, 0xc8, 0x261d56) && frame(0xc8, 0x138, parent) &&
           frame(0x138, 0x1b8, 0x263b32) &&
           engine.memory().read(dcb + 24, down) == cpu::CopyResult::ok &&
           std::bit_cast<uint64_t>(down) == r.rdi &&
           engine.memory().read(r.rsi, source) == cpu::CopyResult::ok && source == staged;
}

inline bool valid_stream_views(cpu::Engine& engine, const cpu::Registers& r, const PlatformCall& site,
                               const PlatformCall& upload, uint64_t dcb, uint64_t base, uint64_t cursor,
                               uint64_t bias, uint64_t owner, const VertexDescriptors& previous,
                               bool following = false, const DirectTail* outer = nullptr,
                               uint64_t restored_tail = 0) {
    constexpr uint64_t capacity = 300 * 0x2000, mapping = 38 * 65536;
    const auto sp = r.rsp, stream = upload.output;
    if (restored_tail && (outer || !following || restored_tail != base + 0x3f7780)) return false;
    const auto slot = restored_tail ? restored_tail - 512 :
                      base + (outer ? outer->destination_slot() : following ? 0x3fca00 : 0x3fcc00);
    if (!sp || sp > UINT64_MAX - 0x188 || sp != site.rsp || r.rbp != sp + 0x28 ||
        !bias || bias > UINT64_MAX - 0x263b32 || !owner || !cursor || dcb < 68 ||
        !stream || stream > (1ull << 48) - mapping || !upload.options || upload.length != mapping ||
        !engine.gpu_readable(stream, mapping) || !valid_command_buffer(engine, dcb, base, cursor, true) ||
        site.options != stream || r.rdi != site.output || r.rdi != slot ||
        r.rsi != site.source || r.rsi != dcb - 68 || r.rdx != site.length || r.rdx != 32) return false;

    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes{};
        if (engine.memory().read(address, bytes) != cpu::CopyResult::ok) return uint64_t{};
        return std::bit_cast<uint64_t>(bytes);
    };
    VertexDescriptors cloned{};
    if (word(dcb + 24) != r.rdi || word(upload.options) != stream ||
        word(sp + 0x28) != sp + 0x68 || word(sp + 0x30) != bias + 0x1a242 ||
        word(sp + 0x48) != dcb || engine.memory().read(r.rdi, cloned) != cpu::CopyResult::ok ||
        cloned != previous) return false;
    if (outer) {
        if (outer->tile && (outer->tile >= gpu::outer_stream_limit || word(sp + 0x90) != (144ull << 32) ||
            word(sp + 0x98) != ((uint64_t(outer->tile) << 32) | (gpu::outer_first(outer->tile))))) return false;
        if (!outer->outer || outer->nested || !outer->writer || !following || sp < 0x70 ||
            outer->writer != sp - 0x70 || word(sp + 0x68) != sp + 0xd8 ||
            word(sp + 0x70) != bias + 0x262935 || word(sp + 0xb8) != owner ||
            word(sp + 0xc0) != owner || word(sp + 0xd8) != sp + 0x158 ||
            word(sp + 0xe0) != bias + 0x263b32) return false;
    } else if (word(sp + 0x40) != (following ? bias + 0x1c839 : dcb) ||
               word(sp + 0x68) != sp + 0x98 || word(sp + 0x70) != bias + 0x261d56 ||
               word(sp + 0x98) != sp + 0x108 || word(sp + 0xa0) != bias + (restored_tail ? 0x262c72 : following ? 0x2623d6 : 0x26236f) ||
               word(sp + 0xe8) != owner || word(sp + 0xf0) != owner ||
               word(sp + 0x108) != sp + 0x188 || word(sp + 0x110) != bias + 0x263b32) return false;
    // Capacity excludes the final 32 KiB of alignment padding. This is
    // independent of how many vertices the guest will actually draw.
    for (uint64_t offset : {0, 16})
        if (word(r.rsi + offset) != ((32ull << 48) | (stream + offset)) ||
            uint32_t(word(r.rsi + offset + 8)) != capacity / 32) return false;
    return true;
}

// The short outer draw selects a later range in the streamed buffer.
// Its caller retains the vertex base in the low half of a packed slot.
inline bool valid_outer_config(cpu::Engine& engine, uint64_t sp, uint64_t id, uint64_t dst,
                               bool copied, const PlatformCall& views, uint64_t dcb, uint64_t base,
                               uint64_t cursor, uint64_t bias, uint64_t owner, const VertexDescriptors& staged,
                               const DirectTail& tail, bool drawing = false) {
    if (!tail.outer || tail.nested || !tail.writer || sp < 0x30 || tail.writer != sp - 0x30 ||
        sp > UINT64_MAX - 0x19f || !bias || bias > UINT64_MAX - 0x263b32 || !id ||
        !owner || !cursor || dcb < 68 || views.rsp != sp + 64 || views.source != dcb - 68 ||
        !valid_command_buffer(engine, dcb, base, cursor, true, base + tail.destination_slot()) ||
        views.output != base + tail.destination_slot() || dst < base + 0x3fd000 ||
        dst > base + 0x3fdff8 || dst % 8 || !engine.gpu_readable(dst, 8)) return false;
    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes{};
        return engine.memory().read(address, bytes) == cpu::CopyResult::ok
            ? std::bit_cast<uint64_t>(bytes) : uint64_t{};
    };
    if (word(sp + 0x68) != sp + 0xa8 || word(sp + 0x70) != bias + (drawing ? 0x1a27a : 0x1a25b) ||
        word(sp + 0x88) != dcb || word(sp + 0xa8) != sp + 0x118 ||
        word(sp + 0xb0) != bias + 0x262935 || word(sp + 0xf8) != owner ||
        word(sp + 0x100) != owner || word(sp + 0x118) != sp + 0x198 ||
        word(sp + 0x120) != bias + 0x263b32) return false;
    // UC restart, pair copy, publication and draw are separate guest returns.
    // The preceding pair must remain installed throughout this interval.
    if (tail.tile && (dst < base + 0x3fd008 || word(dst - 8) !=
        ((uint64_t(gpu::outer_first(tail.tile - 1)) << 32) | 0x24a))) return false;
    VertexDescriptors current{};
    for (auto address : {views.source, views.output})
        if (engine.memory().read(address, current) != cpu::CopyResult::ok || current != staged) return false;
    if (tail.tile >= gpu::outer_stream_limit) return false;
    const uint64_t first = gpu::outer_first(tail.tile);
    const uint64_t pair = (first << 32) | 0x24a;
    const uint64_t iteration = uint64_t(tail.tile) << 32;
    std::array<uint8_t, 4> reg{};
    return engine.memory().read(id, reg) == cpu::CopyResult::ok && std::bit_cast<uint32_t>(reg) == 0x24a &&
           word(sp + 0x80) == first << 32 && uint32_t(word(sp + 0x98)) == first &&
           word(sp + 0xd8) == (iteration | first) && word(sp + 0xd0) == (144ull << 32) &&
           (drawing ? copied : word(sp + 0x50) == pair) && (!copied || word(dst) == pair);
}

// The UC writer reuses the descriptor upload's outer frames but has
// already overwritten one of the saved DCB slots with its own arguments.
inline bool valid_stream_config(cpu::Engine& engine, uint64_t sp, uint64_t id, uint64_t dst,
                                bool copied, const PlatformCall& views, uint64_t dcb, uint64_t base,
                                uint64_t cursor, uint64_t bias, uint64_t owner, const VertexDescriptors& staged,
                                bool drawing = false, bool following = false, uint64_t restored_tail = 0) {
    constexpr uint64_t tail = 4 * 1024 * 1024 - 3 * 4096;
    const auto destination = restored_tail ? restored_tail - 512 : base + tail - (following ? 1536 : 1024);
    if (restored_tail && (!following || restored_tail != base + 0x3f7780)) return false;
    if (!sp || sp > UINT64_MAX - 0x1c8 || sp + 64 != views.rsp || !id || !owner || !cursor ||
        !bias || bias > UINT64_MAX - 0x263b32 || dcb < 68 || views.source != dcb - 68 ||
        !valid_command_buffer(engine, dcb, base, cursor, true) || views.output != destination ||
        dst < base + tail || dst > base + tail + 4088 || (dst & 7) || !engine.gpu_readable(dst, 8))
        return false;
    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes{};
        if (engine.memory().read(address, bytes) != cpu::CopyResult::ok) return uint64_t{};
        return std::bit_cast<uint64_t>(bytes);
    };
    if (word(dcb + 24) != views.output || word(sp + 0x68) != sp + 0xa8 ||
        word(sp + 0x70) != bias + (drawing ? 0x1a27a : 0x1a25b) || word(sp + 0x88) != dcb ||
        word(sp + 0xa8) != sp + 0xd8 || word(sp + 0xb0) != bias + 0x261d56 ||
        word(sp + 0xd8) != sp + 0x148 || word(sp + 0xe0) != bias + (restored_tail ? 0x262c72 : following ? 0x2623d6 : 0x26236f) ||
        word(sp + 0x128) != owner || word(sp + 0x130) != owner ||
        word(sp + 0x148) != sp + 0x1c8 || word(sp + 0x150) != bias + 0x263b32) return false;
    VertexDescriptors current{};
    for (auto address : {views.source, views.output})
        if (engine.memory().read(address, current) != cpu::CopyResult::ok || current != staged) return false;
    std::array<uint8_t, 4> reg{};
    if (engine.memory().read(id, reg) != cpu::CopyResult::ok) return false;
    const auto index = std::bit_cast<uint32_t>(reg);
    const uint64_t first = restored_tail ? gpu::restored_stream_first : following ? 24 : 0;
    const auto count = restored_tail ? gpu::restored_stream_count : following ? 12u : 24u;
    if (!index || (restored_tail && index != 0x24a) ||
        (following && (word(sp + 0x98) != first || uint32_t(word(sp + 0xc8)) != count ||
                       (!drawing && word(sp + 0x80) != (first << 32))))) return false;
    const uint64_t pair = index | (first << 32);
    // The draw wrapper reuses the pair's old stack slot. Its outer
    // caller retains the requested vertex count in the low dword.
    if (drawing) return copied && pair && word(dst) == pair && uint32_t(word(sp + 0xc8)) == count;
    return pair && word(sp + 0x50) == pair && (!copied || word(dst) == pair);
}
}
