#pragma once

#include "gpu/draw_packet.hpp"
#include "gpu/submission.hpp"
#include "scoped_indirect.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <map>
#include <span>
#include <stdexcept>
#include <vector>

namespace ps5::runtime::live_profile {
// The caller supplies the complete inherited graphics state. An empty map
// means known empty, never unavailable. CX is restored by the paired pop.
struct ScopedChildState {
    std::map<uint32_t, uint32_t> shader, user_config;
    uint32_t instances{};
    bool context_pushed{};
};

// Call only after an ordered true predicate and proof that no earlier writes
// invalidate the captured command or table bytes. The return value contains
// the surviving register changes. This makes no statement about presentation.
inline ScopedChildState scoped_noop_child(const gpu::SubmissionCapture& capture,
                                         ScopedPredicatedJump jump, const ScopedChildState& inherited) {
    using W = uint32_t;
    using Words = std::span<const W>;
    static_assert(std::endian::native == std::endian::little);
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_child_draw");
    };
    require(capture.queue_id == 1 && !inherited.context_pushed && !inherited.shader.contains(8) &&
            jump.predicate && !(jump.predicate % 16) && jump.count && jump.count <= 0xfffff &&
            jump.child <= (uint64_t{1} << 48) - jump.count * 4);
    gpu::validate_submission(capture, gpu::Layout::disjoint);
    auto read = [&](uint64_t address, size_t count) {
        require(address && !(address % 4));
        const auto it = std::ranges::find(capture.resources, address, &gpu::Resource::address);
        require(it != capture.resources.end() && it->bytes.size() == count * 4);
        std::vector<W> result(count);
        std::memcpy(result.data(), it->bytes.data(), count * 4);
        return result;
    };
    const auto body = read(jump.child, jump.count);
    validate_scoped_jump_child(body);
    Words remaining(body);
    auto take = [&](W header, size_t n) {
        require(remaining.size() >= n && remaining.front() == header);
        const auto packet = remaining.first(n);
        remaining = remaining.subspan(n);
        return packet;
    };
    auto padding = [&] {
        while (!remaining.empty() && (remaining.front() & 0xc000ffffu) == 0xc0001000u) {
            const W h = remaining.front();
            const auto p = take(h, h == 0xffff1000u ? 1 : 2 + ((h >> 16) & 0x3fff));
            require(std::ranges::all_of(p.subspan(1), [](W v) { return !v; }));
        }
    };
    // AnyPS5 7251c7a8 Pm4.cpp::ApplyContextState and QueueState.hpp:
    // operation 3 pushes and clears only context. SH and UC remain live.
    const auto push = take(0xc0031068, 5);
    require(push[1] == 3 && !push[2] && !push[3] && !push[4]);
    padding();
    const auto event = take(0xc0004600, 2)[1];
    require(event == 0x2c || event == 0x2e);
    auto state = inherited;
    std::map<W, W> cx;
    auto table = [&](W header, auto& bank) {
        const auto p = take(header, 5);
        require(p[3] == 0x80000000u && p[4] && p[4] <= 0x3fff);
        const auto pairs = read(p[1] | (uint64_t(p[2]) << 32), 2 * p[4]);
        for (size_t i = 0; i < pairs.size(); i += 2) {
            // Plain bank-relative offsets only. UC index type also changes
            // separate queue state, outside this nonindexed subset.
            const auto reg = pairs[i];
            require(reg <= 0xffff && !(header == 0xc0036400 && reg == 0x243));
            bank[reg] = pairs[i + 1];
        }
    };
    // Require one complete setup, in any order, before proving the no-op.
    gpu::DrawState setup;
    std::array<W, 4> seen{};
    try {
        for (auto& header : seen) {
            padding();
            require(!remaining.empty());
            require(std::ranges::find(seen, remaining.front()) == seen.end());
            header = remaining.front();
            const auto offset = body.size() - remaining.size();
            switch (header) {
            case 0xc0039f00: table(header, cx); break;
            case 0xc0036300: table(header, state.shader); break;
            case 0xc0036400: table(header, state.user_config); break;
            case 0xc0002f00: require(setup.update(take(header, 2), offset)); break;
            default: require(false);
            }
        }
        padding();
        const auto offset = body.size() - remaining.size();
        const auto draw = setup.decode(take(0xc0012d00, 3), offset);
        require(draw.instances == 1 && draw.count == 3 && draw.initiator == 2 &&
                state.user_config.contains(0x242) && state.user_config.at(0x242) == 17);
        state.instances = draw.instances;
    } catch (const gpu::Error&) {
        throw std::runtime_error("unsupported_scoped_child_draw");
    }
    padding();
    const auto pop = take(0xc0011068, 3);
    require(pop[1] == 2 && !pop[2]);
    padding();
    require(remaining.empty());

    // Pinned Graphics/src/State.cpp::DecodeColorMetadataPass,
    // outOfPlacePlanes and DecodeDepthRenderControl. Require explicit fields
    // rather than depending on implicit clear-state defaults. Mode 2 is a
    // real fast-clear eliminate and cannot use this path.
    auto value = [&](W reg) {
        require(cx.contains(reg));
        return cx.at(reg);
    };
    require(value(0x202) == 0xcc0000 && value(0) == 0x60 && value(0x200) == 0x70);
    require((value(0x10) & 0xf) == 3 && !(value(0x2f8) & 7));
    for (W plane : {0u, 1u}) {
        require(value(0x12 + plane) == value(0x14 + plane) &&
                (value(0x1a + plane) & 255) == (value(0x1c + plane) & 255));
    }
    // DepthSurface.cpp::DepthRenderControlDrains returns false at one
    // sample. DrawPrecheck.cpp::precheckDraw returns Nothing with color
    // disabled, no PS binding and both DB tests disabled.
    require(!state.shader.contains(8));
    return state;
}
}
