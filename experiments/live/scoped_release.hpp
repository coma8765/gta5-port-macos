#pragma once

#include "scoped_submit.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <vector>

namespace ps5::runtime::live_profile {
namespace scoped_detail {
using ReleaseBytes = std::array<uint8_t, 8>;
struct ReleaseWrite {
    uint64_t address, value;
    ReleaseBytes before;
    bool timestamp;
};

inline void publish_releases(std::span<const ReleaseWrite> writes, auto&& store) {
    size_t attempted = 0;
    try {
        for (const auto& entry : writes) {
            ++attempted; // A throwing engine write may already have touched the label.
            if (store(entry.address, std::bit_cast<ReleaseBytes>(entry.value)) != cpu::CopyResult::ok)
                throw std::runtime_error("scoped_release_write_failed");
        }
    } catch (...) {
        bool restored = true;
        while (attempted) {
            const auto& undo = writes[--attempted];
            try {
                if (store(undo.address, undo.before) != cpu::CopyResult::ok) restored = false;
            } catch (...) {
                restored = false; // Still try to restore earlier writes.
            }
        }
        if (!restored) throw std::runtime_error("scoped_release_rollback_failed");
        throw;
    }
}
}

// AnyPS5 7251c7a8 libSceAgcDriver/Execution/src/Pm4.cpp, ReleaseMemValue
// and DecodeLabelWrite. Scoped queues have no outstanding work. Only
// timestamp and immediate releases without interrupts can retire inline.
inline size_t execute_scoped_releases(cpu::Engine& engine, const services::ScopedMap& mappings,
                                      const gpu::SubmissionCapture& capture, auto&& clock_ticks,
                                      uint64_t descriptor = 0) {
    const auto& words = capture.commands.words;
    const auto base = capture.commands.address;
    const auto bytes = words.size() * sizeof(uint32_t);
    const bool compute = capture.queue_id > compute_begin && capture.queue_id <= compute_end;
    if (capture.origin != gpu::Origin::live || (capture.queue_id != 1 && !compute) || !capture.sequence ||
        words.empty() || words.size() > gpu::max_submission_words || words.size() % 8 ||
        base % 4 || !mappings.owns_virtual(base, bytes) || !engine.gpu_readable(base, bytes))
        throw std::runtime_error("unsupported_scoped_submission");
    auto& memory = engine.memory();
    using scoped_detail::ReleaseWrite;
    std::vector<ReleaseWrite> writes;
    writes.reserve(words.size() / 8);
    auto combine = [](uint32_t lo, uint32_t hi) { return lo | (uint64_t(hi) << 32); };
    for (size_t i = 0; i < words.size(); i += 8) {
        std::array<uint8_t, 32> live{};
        if (memory.read(base + i * 4, live) != cpu::CopyResult::ok ||
            !std::ranges::equal(std::bit_cast<std::array<uint32_t, 8>>(live),
                                std::span(words).subspan(i, 8)))
            throw std::runtime_error("stale_scoped_commands");
        const auto* p = words.data() + i;
        // Event 0x28, index 5, no GCR operations, memory destination.
        // Cache policy does not alter the label value on shared host memory.
        const bool timestamp = p[2] == (3u << 29);
        if (p[0] != 0xc0064900 || (p[1] & ~0x06000000u) != 0x528 ||
            (!timestamp && p[2] != (2u << 29)) || p[7])
            throw std::runtime_error("unsupported_scoped_submission");
        const auto address = combine(p[3], p[4]);
        if (!address) continue;
        auto aliases = [address](uint64_t start, size_t size) {
            return address >= start ? address - start < size : start - address < 8;
        };
        ReleaseWrite entry{address, combine(p[5], p[6]), {}, timestamp};
        if (address % 8 || !mappings.owns_virtual(address, 8) || !engine.gpu_writable(address, 8) ||
            aliases(base, bytes) || (descriptor && aliases(descriptor, 16)) ||
            memory.read(address, entry.before) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_scoped_release_target");
        writes.push_back(entry);
    }
    // Sample only after the entire buffer passes validation. No guest thread
    // runs during publication, so multiple releases to one label remain ordered.
    for (auto& entry : writes)
        if (entry.timestamp) entry.value = clock_ticks();
    scoped_detail::publish_releases(writes, [&](uint64_t address, const auto& data) {
        return memory.write(address, data);
    });
    return words.size() / 8;
}
}
