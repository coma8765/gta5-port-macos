#pragma once

#include "scoped_indexed_plan.hpp"

namespace ps5::runtime::live_profile {
namespace scoped_detail {
// Disambiguate register restoration from the same prefix on a draw stream.
// Inspect every header, including the tail, before selecting this executor.
inline size_t register_sync_prefix(const gpu::SubmissionCapture& capture, ScopedQueueRegisters& pending) {
    const std::span<const uint32_t> words(capture.commands.words);
    const auto first = ScopedQueueRegisters::register_prefix(capture, pending);
    if (!first || first == words.size()) return 0;
    size_t last = 0;
    bool scratch = false;
    for (size_t i = first; i < words.size();) {
        const auto count = scoped_graphics_sync_words(words.subspan(i));
        if (!count || count > words.size() - i) return 0;
        scratch |= words[i] == 0xc0081000;
        last = i;
        i += count;
    }
    if (words[last] != 0xc0064900) return 0;
    const auto* tail = words.data() + last;
    if (tail[2] == 0x42000000) return first;
    // A scratch barrier can finish with a plain 64-bit fence. Pure
    // register/release streams stay with ScopedQueueRegisters::execute.
    return scratch && inline_release(tail) && tail[2] == (2u << 29) &&
           (tail[3] || tail[4]) ? first : 0;
}
}

inline bool matches_scoped_register_sync(const gpu::SubmissionCapture& capture) {
    ScopedQueueRegisters pending;
    return scoped_detail::register_sync_prefix(capture, pending) != 0;
}

inline ScopedSyncResult execute_scoped_register_sync(cpu::Engine& engine, const services::ScopedMap& mappings,
        const gpu::SubmissionCapture& capture, ScopedQueueRegisters& registers, uint64_t descriptor,
        auto&& clock_ticks) {
    auto pending = registers;
    const auto first = scoped_detail::register_sync_prefix(capture, pending);
    if (!first) throw std::runtime_error("unsupported_scoped_submission");
    ScopedWriteSet journal(engine, mappings, capture, descriptor);
    ScopedIndexedPlan plan;
    plan.effects = decode_scoped_graphics_sync(std::span(capture.commands.words).subspan(first),
                                               capture.commands.address + first * 4);
    uint64_t label = 0;
    for (auto& step : plan.effects) {
        step.offset += first;
        switch (step.kind) {
        case SyncStep::nop: case SyncStep::event: break;
        case SyncStep::acquire: ++plan.sync.acquires; break;
        case SyncStep::dma: ++plan.sync.dma; break;
        case SyncStep::release:
            if (step.mask == UINT32_MAX) label = step.value;
            plan.sync.interrupt |= step.interrupt;
            ++plan.sync.releases;
            break;
        case SyncStep::wait:
            if (!label || (label & step.mask) != step.value)
                throw std::runtime_error("unsatisfied_scoped_wait");
            ++plan.sync.waits;
            break;
        default: throw std::runtime_error("unsupported_scoped_submission");
        }
    }
    // decode_scoped_graphics_sync validates every scratch sequence and
    // permits an interrupt only on the final release. A plain fence must
    // commit the same journal without signalling the graphics event queue.
    stage_scoped_indexed_sync(plan, journal, clock_ticks);
    journal.commit();
    registers = pending;
    return plan.sync;
}
}
