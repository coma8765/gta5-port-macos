#pragma once

#include "gpu/draw_packet.hpp"
#include "gpu/submission.hpp"
#include "scoped_indirect.hpp"

#include <algorithm>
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
    uint32_t instances{1};
    bool context_pushed{};
};

namespace scoped_detail {
// Independent draws supply all their own active inputs. The caller checks
// the primitive at the draw, before a later write could hide an effect.
template<bool Independent>
inline ScopedChildState reduce_child(const gpu::SubmissionCapture& capture, ScopedPredicatedJump jump,
                                     const ScopedChildState& inherited, auto&& observe, auto&& primitive) {
    using W = uint32_t;
    using Words = std::span<const W>;
    static_assert(std::endian::native == std::endian::little);
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_child_draw");
    };
    require(capture.queue_id == 1 && !inherited.context_pushed &&
            jump.predicate && !(jump.predicate % 16) && jump.count && jump.count <= 0xfffff &&
            jump.child <= (uint64_t{1} << 48) - jump.count * 4);
    gpu::validate_submission(capture, gpu::Layout::disjoint);
    auto read = [&](uint64_t address, size_t count, bool table) {
        require(address && !(address % 4) && address <= (uint64_t{1} << 48) - count * 4);
        const auto it = std::ranges::find(capture.resources, address, &gpu::Resource::address);
        require(it != capture.resources.end() && it->bytes.size() == count * 4);
        observe(address,count*4,table);
        std::vector<W> result(count);
        std::memcpy(result.data(), it->bytes.data(), count * 4);
        return result;
    };
    const auto body = read(jump.child, jump.count, false);
    validate_scoped_jump_child(body);
    bool drawn = false;
    auto state = inherited;
    std::map<W, W> cx;
    gpu::DrawState setup;
    setup.instances = inherited.instances;

    // Pinned AnyPS5 7251c7a8 Graphics/src/State.cpp and DrawPrecheck.cpp.
    // Check for effects at each draw, before shader invocation. Disabled color
    // alone does not rule out depth copies, metadata passes or stream output.
    auto prove_draw = [&] {
        require(state.context_pushed && state.user_config.contains(0x242));
        const auto topology = state.user_config.at(0x242);
        require(topology == 4 || topology == 7 || topology == 17);
        // The initial route needs an unbound PS. Independent calls cannot
        // write a PS and must prove the inherited stage is inactive below.
        for (W reg : {8u, 0x48u, 0x88u, 0x108u, 0x148u})
            require(!state.shader.contains(reg) && !state.shader.contains(reg + 1));
        require(state.shader.contains(0xc8) == state.shader.contains(0xc9));
        for (W reg : {0x2e5u, 0x2e6u})
            require(!cx.contains(reg) || !cx.at(reg));

        auto value = [&](W reg) {
            require(cx.contains(reg));
            return cx.at(reg);
        };
        if constexpr (Independent) {
            // AnyPS5 7251c7a8 ClearStateContextRegisters, PixelProgramSkipped.
            // Operation 3 resets both masks and DB_SHADER_CONTROL to zero,
            // and DB_ALPHA_TO_MASK to 0xaa00. Use only these known defaults.
            auto cleared = [&](W reg, W reset = 0) { return cx.contains(reg) ? cx.at(reg) : reset; };
            require(!drawn && !cleared(0x8e) && !cleared(0x8f) && !(cleared(0x203) & 0x207c7) &&
                    !(cleared(0x2dc,0xaa00) & 1));
            primitive(state.shader);
            drawn = true;
        }
        // CB disabled (ROP is immaterial), DB tests disabled. Only allow
        // the in-place, single-sample drain controls or no drain at all.
        require(!(value(0x202) & ~0xff0000u) && !(value(0x200) & ~0x70u));
        require(value(0) == 0x60 || value(0) == 0);
        require((value(0x10) & 0xf) == 3 && !(value(0x2f8) & 7));
        for (W plane : {0u, 1u}) {
            require(value(0x12 + plane) == value(0x14 + plane) &&
                    (value(0x1a + plane) & 255) == (value(0x1c + plane) & 255));
        }
    };

    auto write = [&](W op, W reg, W value) {
        require(reg < 0x400);
        if constexpr (Independent) {
            require(!drawn && state.context_pushed);
            if (op == 0x63 || op == 0x76)
                require(reg == 0xc8 || reg == 0xc9 || reg == 0x80 || reg == 0x8a || reg == 0x8b);
            if (op == 0x64 || op == 0x79)
                require(reg == 0x242 || reg == 0x24a || reg == 0x25b || reg == 0x25f || reg == 0x262);
        }
        if (op == 0x9f || op == 0x69) {
            require(state.context_pushed);
            cx[reg] = value;
        } else if (op == 0x63 || op == 0x76) {
            state.shader[reg] = value;
        } else {
            require(reg != 0x243); // index type also changes separate queue state
            state.user_config[reg] = value;
        }
    };
    size_t budget = gpu::max_submission_bytes / 4;
    try {
        // Structural preflight above checked every packet boundary.
        for (size_t at = 0; at < body.size();) {
            const auto offset = at;
            const W h = body[at];
            if (h == 0x80000000 || h == 0xffff1000) {
                ++at;
                continue;
            }
            require(h >> 30 == 3);
            const auto p = Words(body).subspan(at, 2 + ((h >> 16) & 0x3fff));
            at += p.size();
            const W op = (h >> 8) & 255;
            if (h == 0xc0031068) {
                // ApplyContextState operation 3 saves and clears only CX.
                require(!state.context_pushed && p[1] == 3 && !p[2] && !p[3] && !p[4]);
                if constexpr (Independent) require(!drawn);
                state.context_pushed = true;
                cx.clear();
            } else if (h == 0xc0011068) {
                require(state.context_pushed && p[1] == 2 && !p[2]);
                if constexpr (Independent) require(drawn);
                state.context_pushed = false;
            } else if ((h & 0xffff) == 0x1000) {
                require(std::ranges::all_of(p.subspan(1), [](W v) { return !v; }));
            } else if (h == 0xc0004600) {
                require(p[1] == 0x2c || p[1] == 0x2e || p[1] == 0x407 || p[1] == 0x410);
            } else if (h == 0xc0039f00 || h == 0xc0036300 || h == 0xc0036400) {
                require(p[3] == 0x80000000u && p[4] && p[4] <= 0x3fff && 2 * p[4] <= budget);
                budget -= 2 * p[4];
                const auto pairs = read(p[1] | (uint64_t(p[2]) << 32), 2 * p[4], true);
                for (size_t i = 0; i < pairs.size(); i += 2)
                    write(op, pairs[i], pairs[i + 1]);
            } else if (!(h & 255) && (op == 0x69 || op == 0x76 || op == 0x79)) {
                require(p.size() >= 3 && p[1] < 0x400 && p.size() - 2 <= 0x400 - p[1]);
                for (size_t i = 2; i < p.size(); ++i)
                    write(op, p[1] + W(i - 2), p[i]);
            } else if (h == 0xc0002f00) {
                if constexpr (Independent) require(!drawn && state.context_pushed);
                require(setup.update(p, offset));
            } else if (h == 0xc0012d00) {
                const auto draw = setup.decode(p, offset);
                require(draw.initiator == 2);
                if constexpr (Independent)
                    require(draw.count == 3 && draw.instances <= gpu::generic_vertex_budget/3);
                prove_draw();
            } else {
                require(false);
            }
        }
    } catch (const gpu::Error&) {
        throw std::runtime_error("unsupported_scoped_child_draw");
    }
    if constexpr (Independent) require(drawn);
    require(!state.context_pushed);
    state.instances = setup.instances;
    return state;
}
} // namespace scoped_detail

// Call only after an ordered true predicate and proof that no earlier writes
// invalidate the captured command or table bytes.
inline ScopedChildState scoped_noop_child(const gpu::SubmissionCapture& capture,
                                         ScopedPredicatedJump jump, const ScopedChildState& inherited) {
    return scoped_detail::reduce_child<false>(capture,jump,inherited,[](auto...){},[](const auto&){});
}
}
