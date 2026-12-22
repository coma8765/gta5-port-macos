#pragma once

#include "scoped_indexed_plan.hpp"

namespace ps5::runtime::live_profile {
namespace scoped_detail {
// A compute-only batch on the graphics queue. Each launch sets fresh SH
// state, waits for previous work and ends before the closing barrier.
// The existing indexed journal can stage its effects without a display.
inline bool copy_stream(const gpu::SubmissionCapture& capture, ScopedIndexedPlan* plan) {
    const auto base = capture.commands.address;
    const std::span<const uint32_t> words = capture.commands.words;
    if (capture.origin != gpu::Origin::live || capture.queue_id != 1 || !base || base % 4 ||
        words.size() > gpu::max_submission_words || words.size() > (UINT64_MAX - base) / 4)
        return false;
    ScopedQueueRegisters restored;
    size_t at = ScopedQueueRegisters::register_prefix(capture, restored);
    if (!at && !words.empty() && words.front() != 0xc0064900) return false;
    auto sync = [&](size_t count) {
        uint64_t label = 0;
        for (auto step : decode_scoped_graphics_sync(words.subspan(at, count), base + at * 4)) {
            step.offset += at;
            if (step.kind == SyncStep::release && step.mask == UINT32_MAX) label = step.value;
            if (step.kind == SyncStep::wait && (!label || (label & step.mask) != step.value))
                return false;
            if (!plan) continue;
            switch (step.kind) {
            case SyncStep::nop: case SyncStep::event: break;
            case SyncStep::acquire: ++plan->sync.acquires; break;
            case SyncStep::dma: ++plan->sync.dma; break;
            case SyncStep::wait: ++plan->sync.waits; break;
            case SyncStep::release:
                ++plan->sync.releases;
                plan->sync.interrupt |= step.interrupt;
                break;
            default: return false;
            }
            plan->effects.push_back(step);
        }
        at += count;
        return true;
    };
    auto timestamp = [&] {
        return words.size() - at >= 8 && words[at] == 0xc0064900 &&
               words[at + 2] == 0x60000000 && sync(8);
    };
    auto barrier = [&] {
        if (words.size() - at < 55) return false;
        size_t i = at;
        for (auto event : {0x407u, 0x410u, 0x2eu, 0x2cu}) {
            if (words[i] != 0xc0004600 || words[i+1] != event) return false;
            i += 2;
        }
        return words[i] == 0xc0081000 && sync(55);
    };
    if (!timestamp()) return false;
    size_t launches = 0;
    while (at < words.size() && words[at] == 0xc0036300) {
        const auto p = words.subspan(at);
        if (++launches > gpu::max_submission_resources || p.size() < 21 ||
            (!p[1] && !p[2]) || p[1] % 4 || p[3] != 0x80000000 || !p[4] || p[4] > 0x3fff ||
            p[5] != 0xc00e7600 || p[6] != 0x240) return false;
        at += 21;
        if (!barrier() || words.size() - at < 5 || words[at] != 0xc0031500 ||
            !words[at+1] || !words[at+2] || !words[at+3] || words[at+4] != 0x41) return false;
        if (plan) plan->dispatches.push_back(at);
        at += 5;
    }
    return launches && barrier() && timestamp() && words.size() - at == 8 &&
           words[at] == 0xc0064900 && (words[at + 2] == 0x40000000 || words[at + 2] == 0x42000000) &&
           sync(8);
}
}

inline bool matches_scoped_copy(const gpu::SubmissionCapture& capture) {
    try { return scoped_detail::copy_stream(capture, nullptr); }
    catch (const std::runtime_error&) { return false; }
}

// The caller still verifies each indirect table, kernel and resource before
// staging the ordered shared-memory writes with stage_scoped_indexed_sync.
inline ScopedIndexedPlan plan_scoped_copy(const gpu::SubmissionCapture& capture) {
    gpu::validate_submission(capture);
    ScopedIndexedPlan plan;
    if (!scoped_detail::copy_stream(capture, &plan))
        throw std::runtime_error("unsupported_scoped_copy");
    return plan;
}
}
