#pragma once

#include "scoped_submit.hpp"
#include "gpu/empty_context.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <span>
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
namespace scoped_detail {
inline bool inline_release(const uint32_t* p) {
    // Event 0x28, index 5, no GCR operations, memory destination.
    // Cache policy does not alter the label value on shared host memory.
    return p[0] == 0xc0064900 && (p[1] & ~0x06000000u) == 0x528 &&
           (p[2] == (3u << 29) || p[2] == (2u << 29)) && !p[7];
}

inline size_t execute_release_tail(cpu::Engine& engine, const services::ScopedMap& mappings,
                                      const gpu::SubmissionCapture& capture, auto&& clock_ticks,
                                      uint64_t descriptor, size_t first) {
    const auto& words = capture.commands.words;
    const auto base = capture.commands.address;
    const auto bytes = words.size() * sizeof(uint32_t);
    const bool compute = capture.queue_id > compute_begin && capture.queue_id <= compute_end;
    if (capture.origin != gpu::Origin::live || (capture.queue_id != 1 && !compute) || !capture.sequence ||
        words.empty() || words.size() > gpu::max_submission_words || first >= words.size() || (words.size() - first) % 8 ||
        base % 4 || !mappings.owns_virtual(base, bytes) || !engine.gpu_readable(base, bytes))
        throw std::runtime_error("unsupported_scoped_submission");
    auto& memory = engine.memory();
    // A state-only prefix still belongs to the immutable command range.
    if (first) {
        std::vector<uint8_t> live(first * sizeof(uint32_t));
        if (memory.read(base, live) != cpu::CopyResult::ok ||
            std::memcmp(live.data(), words.data(), live.size()))
            throw std::runtime_error("stale_scoped_commands");
    }
    std::vector<ReleaseWrite> writes;
    writes.reserve((words.size() - first) / 8);
    auto combine = [](uint32_t lo, uint32_t hi) { return lo | (uint64_t(hi) << 32); };
    for (size_t i = first; i < words.size(); i += 8) {
        std::array<uint8_t, 32> live{};
        if (memory.read(base + i * 4, live) != cpu::CopyResult::ok ||
            !std::ranges::equal(std::bit_cast<std::array<uint32_t, 8>>(live),
                                std::span(words).subspan(i, 8)))
            throw std::runtime_error("stale_scoped_commands");
        const auto* p = words.data() + i;
        const bool timestamp = p[2] == (3u << 29);
        if (!inline_release(p))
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
    return (words.size() - first) / 8;
}
}

inline size_t execute_scoped_releases(cpu::Engine& engine, const services::ScopedMap& mappings,
                                      const gpu::SubmissionCapture& capture, auto&& clock_ticks,
                                      uint64_t descriptor = 0) {
    return scoped_detail::execute_release_tail(engine, mappings, capture, clock_ticks, descriptor, 0);
}

// Queue 1 may set compute, pixel and vertex user data before a release-only tail.
// No dispatch is implied. Publish the register changes only after the labels.
struct ScopedQueueRegisters {
    std::array<uint32_t, 16> words{};
    std::array<bool, 16> present{};

    // AnyPS5 7251c7a8 DrawRegisterKey.cpp tracks 32 user slots at 0xc and 0x8c.
    std::array<uint32_t, 32> pixel{};
    std::array<bool, 32> pixel_present{};
    std::array<uint32_t, 32> vertex{};
    std::array<bool, 32> vertex_present{};

    // ACB queue IDs are guest queue + 1. Keep their compute user data
    // independent of the graphics queue's SH bank and of one another.
    struct ComputeUsers {
        std::array<uint32_t,16> words{};
        std::array<bool,16> present{};
        template<class A> void checkpoint(A& ar) { ar(words,present); }
    };
    std::array<ComputeUsers,compute_end-compute_begin> async{};

    template<class A> void checkpoint(A& ar) {
        // Original archives serialized the compute presence bits immediately
        // after words. A version tag outside the boolean domain distinguishes
        // complete graphics user banks from the old 20/8-slot projections.
        uint8_t version = 3;
        ar(words, version);
        if (version < 3) async = {};
        if (version == 2 || version == 3) {
            ar(present, pixel, pixel_present, vertex, vertex_present);
            if (version == 3) ar(async);
            return;
        }
        if (version > 1) throw std::runtime_error("checkpoint_invalid_queue_registers");
        present[0] = version != 0;
        for (size_t i = 1; i < present.size(); ++i) ar(present[i]);
        auto legacy = [&](auto& bank, size_t count) {
            bank.fill({});
            for (size_t i = 0; i < count; ++i) ar(bank[i]);
        };
        legacy(pixel, 20);
        legacy(pixel_present, 20);
        legacy(vertex, 8);
        legacy(vertex_present, 8);
    }

    bool update(uint32_t reg, std::span<const uint32_t> values) {
        auto bank = [&](uint32_t base, auto& dst, auto& valid) {
            if (reg < base || reg - base >= dst.size() || values.empty() ||
                values.size() > dst.size() - (reg - base)) return false;
            std::copy(values.begin(), values.end(), dst.begin() + (reg - base));
            std::fill_n(valid.begin() + (reg - base), values.size(), true);
            return true;
        };
        return bank(0x240, words, present) || bank(0xc, pixel, pixel_present) ||
               bank(0x8c, vertex, vertex_present);
    }

    // Mixed graphics streams can begin with the same register writes.
    // Select this path only for a complete, non-interrupting release tail.
    static bool matches(const gpu::SubmissionCapture& capture) {
        const auto& commands = capture.commands.words;
        ScopedQueueRegisters scratch;
        const size_t first = release_prefix(capture, scratch);
        if (!first || first == commands.size() || (commands.size() - first) % 8) return false;
        for (size_t i = first; i < commands.size(); i += 8)
            if (!scoped_detail::inline_release(commands.data() + i)) return false;
        return true;
    }

    size_t execute(cpu::Engine& engine, const services::ScopedMap& mappings,
                   const gpu::SubmissionCapture& capture, auto&& clock_ticks,
                   uint64_t descriptor = 0) {
        auto pending = *this;
        const auto first = release_prefix(capture, pending);
        if (!first) throw std::runtime_error("unsupported_scoped_submission");
        const auto releases = scoped_detail::execute_release_tail(engine, mappings, capture, clock_ticks, descriptor, first);
        *this = pending;
        return releases;
    }

    static size_t register_prefix(const gpu::SubmissionCapture& capture, ScopedQueueRegisters& pending) {
        if (capture.queue_id != 1) return 0;
        return parse_prefix(capture, gpu::empty_context_prefix(capture.commands.words),
            [&](uint32_t reg, auto values) { return pending.update(reg,values); });
    }

private:
    static size_t release_prefix(const gpu::SubmissionCapture& capture, ScopedQueueRegisters& pending) {
        if (capture.queue_id == 1) return register_prefix(capture,pending);
        if (capture.queue_id <= compute_begin || capture.queue_id > compute_end) return 0;
        auto& bank = pending.async[capture.queue_id - 1 - compute_begin];
        return parse_prefix(capture,0,[&](uint32_t reg, auto values) {
            const auto slot = reg - 0x240u;
            if (slot >= bank.words.size() || values.size() > bank.words.size() - slot) return false;
            std::copy(values.begin(), values.end(), bank.words.begin()+slot);
            std::fill_n(bank.present.begin()+slot, values.size(), true);
            return true;
        });
    }

    static size_t parse_prefix(const gpu::SubmissionCapture& capture, size_t start, auto update_bank) {
        const auto& commands = capture.commands.words;
        if (commands.size() > gpu::max_submission_words) return 0;
        size_t i = start;
        while (i < commands.size() && (commands[i] & 0xc000ffffu) == 0xc0007600u) {
            const size_t count = (commands[i] >> 16) & 0x3fffu;
            if (!count || count + 2 > commands.size() - i) return 0;
            if (!update_bank(commands[i + 1], std::span(commands).subspan(i + 2, count))) return 0;
            i += count + 2;
        }
        return i == start ? 0 : i;
    }
};
}
