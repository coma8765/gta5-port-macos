#pragma once

#include "scoped_release.hpp"
#include "scoped_sync_decode.hpp"

#include <cstring>

namespace ps5::runtime::live_profile {
struct ScopedSyncResult {
    size_t releases{}, dma{}, waits{}, acquires{};
    bool interrupt{};
    bool blank_flip{};
};

namespace scoped_detail {
inline void publish_scoped_sync(std::span<const ReleaseWrite> writes, uint64_t base, size_t bytes,
                                auto&& store) {
    // Only scratch dwords can lie inside the command span. Apply the same
    // width to rollback so the neighboring NOP payload is never touched.
    publish_releases(writes, [&](uint64_t address, const auto& data) {
        const size_t width = address >= base && address - base < bytes ? 4 : 8;
        return store(address, std::span(data).first(width));
    });
}
}

// The dispatcher holds the guest paused throughout validation and publication.
// DMA here is only a packet-encoded immediate, never a host memory transfer.
template<class PrepareBlank = decltype([] {})>
inline ScopedSyncResult execute_scoped_sync(cpu::Engine& engine, const services::ScopedMap& mappings,
                                            const gpu::SubmissionCapture& capture, auto&& clock_ticks,
                                            uint64_t descriptor = 0, uint32_t registered_handle = 0,
                                            PrepareBlank prepare_blank = {}) {
    const auto& words = capture.commands.words;
    const auto base = capture.commands.address;
    const auto bytes = words.size() * sizeof(uint32_t);
    const bool compute = capture.queue_id > compute_begin && capture.queue_id <= compute_end;
    auto overlaps = [](uint64_t a, size_t n, uint64_t b, size_t m) {
        return a >= b ? a - b < m : b - a < n;
    };
    if (capture.origin != gpu::Origin::live || (capture.queue_id != 1 && !compute) || !capture.sequence ||
        words.empty() || words.size() > gpu::max_submission_words || base % 4 ||
        !mappings.gpu_readable(engine, base, bytes) ||
        (descriptor && overlaps(base, bytes, descriptor, 16)))
        throw std::runtime_error("unsupported_scoped_submission");
    auto& memory = engine.memory();
    std::vector<uint8_t> live(bytes);
    if (memory.read(base, live) != cpu::CopyResult::ok || std::memcmp(live.data(), words.data(), bytes))
        throw std::runtime_error("stale_scoped_commands");

    using scoped_detail::ReleaseWrite;
    std::vector<ReleaseWrite> writes;
    auto stage = [&](const SyncStep& step, size_t width) {
        const auto address = step.address;
        ReleaseWrite entry{address, step.value, {}, step.timestamp};
        if (!address || address % width || !mappings.gpu_writable(engine, address, width) ||
            !engine.gpu_readable(address, width) ||
            (descriptor && overlaps(address, width, descriptor, 16)) ||
            (width == 8 && overlaps(address, width, base, bytes)) ||
            memory.read(address, std::span(entry.before).first(width)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_scoped_release_target");
        writes.push_back(entry);
    };

    ScopedSyncResult result;
    bool blank = false;
    enum class Phase { idle, initialized, released, waited };
    auto phase = Phase::idle;
    uint64_t payload = 0, end = 0, label = 0;
    auto require = [](bool valid) {
        if (!valid) throw std::runtime_error("unsupported_scoped_submission");
    };
    for (const auto& step : decode_scoped_sync(words, base)) {
        switch (step.kind) {
        case SyncStep::write_data: // Only the indexed path proves this scratch sequence.
            throw std::runtime_error("unsupported_scoped_submission");
        case SyncStep::blank_flip:
            require(!compute && phase == Phase::idle && !blank && registered_handle &&
                    step.value == registered_handle);
            blank = true;
            break;
        case SyncStep::event:
            // All prior work is already retired in this synchronous subset.
            require(phase == Phase::idle);
            break;
        case SyncStep::nop:
            require(phase == Phase::idle);
            payload = base + (step.offset + 1) * 4;
            end = base + (step.offset + step.length) * 4;
            break;
        case SyncStep::dma:
            require(phase == Phase::idle);
            label = step.address;
            if (label < payload || label >= end)
                throw std::runtime_error("invalid_scoped_release_target");
            stage(step, 4);
            phase = Phase::initialized;
            ++result.dma;
            break;
        case SyncStep::release:
            if (step.mask == UINT32_MAX) {
                require(phase == Phase::initialized && step.address == label && !step.timestamp);
                stage(step, 4);
                phase = Phase::released;
            } else {
                require(phase == Phase::idle && step.mask == UINT64_MAX);
                if (step.address) stage(step, 8);
            }
            result.interrupt |= step.interrupt;
            ++result.releases;
            break;
        case SyncStep::wait:
            require(phase == Phase::released && step.address == label && step.mask);
            if ((writes.back().value & step.mask) != step.value)
                throw std::runtime_error("unsatisfied_scoped_wait");
            phase = Phase::waited;
            ++result.waits;
            break;
        case SyncStep::acquire:
            require(phase == Phase::waited);
            phase = Phase::idle;
            payload = end = 0;
            ++result.acquires;
            break;
        }
    }
    require(phase == Phase::idle && (result.acquires || result.interrupt));
    if (blank) prepare_blank();
    scoped_detail::sample_release_times(writes, mappings, clock_ticks);
    scoped_detail::publish_scoped_sync(writes, base, bytes, [&](uint64_t address, auto data) {
        return memory.write(address, data);
    });
    result.blank_flip = blank;
    return result;
}
}
