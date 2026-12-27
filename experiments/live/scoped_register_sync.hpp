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
    for (size_t i = first; i < words.size();) {
        const auto count = scoped_graphics_sync_words(words.subspan(i));
        if (!count || count > words.size() - i) return 0;
        last = i;
        i += count;
    }
    return words[last] == 0xc0064900 && words[last+2] == 0x42000000 ? first : 0;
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
    if (!plan.sync.interrupt) throw std::runtime_error("unsupported_scoped_submission");
    stage_scoped_ordered(plan, journal, clock_ticks, [](size_t) {
        throw std::runtime_error("unexpected_scoped_register_work");
    });
    journal.commit();
    registers = pending;
    return plan.sync;
}
}
