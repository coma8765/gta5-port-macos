#pragma once
#include "scoped_scissors.hpp"
#include "scoped_child_draw.hpp"
#include "scoped_compute.hpp"
#include "scoped_graphics_plan.hpp"
#include "scoped_sync.hpp"

namespace ps5::runtime::live_profile {
struct ScopedGraphicsResult {
    ScopedSyncResult sync;
    uint32_t handle{}, index{};
    uint64_t argument{};
    uint64_t gpu_us{}; // Metal execution only when reported for this flip.
};

// Fresh graphics state only. Every write is checked against every captured
// dependency, including predicates. Aliasing work requires a different
// executor with read-after-write forwarding and is rejected here.
inline ScopedGraphicsResult stage_scoped_graphics(const gpu::SubmissionCapture& capture,
    std::span<const ScopedGraphicsUnit> units, std::span<const ScopedDispatchState> dispatches,
    ScopedWriteSet& writes, auto&& clock_ticks) {
    using Unit = ScopedGraphicsUnit;
    ScopedGraphicsResult result;
    ScopedChildState state;
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_graphics_state");
    };
    require(capture.queue_id == 1);
    const auto words = std::span(capture.commands.words);
    size_t next = 0;
    for (const auto& unit : units) {
        const auto p = words.subspan(unit.offset, unit.length);
        require(!result.handle || unit.kind == Unit::sync);
        switch (unit.kind) {
        case Unit::sync: {
            std::optional<uint32_t> label;
            for (const auto& step : unit.effects) {
                switch (step.kind) {
                case SyncStep::event: case SyncStep::nop: break;
                case SyncStep::acquire: ++result.sync.acquires; break;
                case SyncStep::dma:
                    writes.stage_scratch(unit.offset, step.address, uint32_t(step.value));
                    ++result.sync.dma;
                    break;
                case SyncStep::release:
                    if (step.mask == UINT32_MAX) {
                        label = uint32_t(step.value);
                        writes.stage_scratch(unit.offset, step.address, *label);
                    } else if (step.address) {
                        const uint64_t value = step.timestamp ? clock_ticks() : step.value;
                        writes.stage(step.address, std::bit_cast<std::array<uint8_t,8>>(value));
                    }
                    ++result.sync.releases;
                    result.sync.interrupt |= step.interrupt;
                    break;
                case SyncStep::wait:
                    require(label && (*label & step.mask) == step.value);
                    ++result.sync.waits;
                    break;
                default: require(false);
                }
            }
            break;
        }
        case Unit::registers:
            if (p[0] == 0xc0036300 || p[0] == 0xc0036400 || p[0] == 0xc0039f00) {
                auto& bank = p[0] == 0xc0036300 ? state.shader : state.user_config;
                const auto address = p[1] | (uint64_t(p[2]) << 32);
                const auto size = size_t(p[4]) * 8;
                const auto data = p[0] == 0xc0036300 ? scoped_chain_table(capture, address, size)
                                                      : scoped_input(capture, address, size);
                for (size_t off = 0; off < data.size(); off += 8) {
                    std::array<uint32_t,2> pair;
                    std::memcpy(pair.data(), data.data() + off, 8);
                    require(pair[0] <= 0xffff);
                    if (p[0] == 0xc0039f00) {
                        // A child pushes a cleared CX bank. Parent scissor
                        // state can survive until the next indexed draw.
                        for (const auto& [reg, value] : initial_scissors)
                            if (pair[0] == reg) require(pair[1] == value);
                        continue;
                    }
                    require(pair[0] < 0x400);
                    bank[pair[0]] = pair[1];
                }
            } else {
                require(p[1] >= 0x240 && p[1] + p.size() - 2 <= 0x250);
                for (size_t i = 2; i < p.size(); ++i)
                    state.shader[p[1] + i - 2] = p[i];
            }
            break;
        case Unit::dispatch:
            // Whole-resource stores assume group IDs begin at zero.
            for (uint32_t reg = 0x204; reg <= 0x206; ++reg)
                require(!state.shader.contains(reg) || !state.shader.at(reg));
            require(next < dispatches.size() && dispatches[next].offset == unit.offset);
            stage_scoped_compute(capture, dispatches[next++], writes);
            break;
        case Unit::conditional: {
            const auto jump = scoped_predicated_jump(p);
            if (std::bit_cast<uint64_t>(scoped_input_words<2>(capture, jump.predicate)))
                state = scoped_noop_child(capture, jump, state);
            break;
        }
        case Unit::render_wait: require(!result.handle); break;
        case Unit::flip:
            require(!result.handle);
            result.handle = p[1];
            result.index = p[2];
            result.argument = p[4] | (uint64_t(p[5]) << 32);
            break;
        }
    }
    // The flip completes through the queue ticket. Only an interrupting
    // release requests notification, independently of compute.
    require(next == dispatches.size() && result.handle);
    return result;
}
}
