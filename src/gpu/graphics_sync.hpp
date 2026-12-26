#pragma once

#include "gpu/sync_span.hpp"

#include <algorithm>
#include <array>

namespace ps5::gpu {

// AnyPS5 Command/src/Memory.cpp preserves GCR bit 15. The additional
// writeback does not remove the invalidate bits from the global acquire.
// Accept these controls only after the scratch sequence validates.
inline constexpr bool graphics_scratch_acquire(uint64_t control) {
    return control == 0x103c0 || control == 0x103e0 || control == 0x183c0;
}

// Size of one sync unit in dwords, including the entire inseparable
// NOP / immediate DMA / release / tagged wait / acquire scratch sequence.
// This is a header classifier only. Check remaining.size() before slicing.
inline size_t graphics_sync_words(std::span<const uint32_t> remaining) {
    if (remaining.empty()) return 0;
    switch (remaining.front()) {
    case 0xc0081000: return 47;
    case 0xc0004600: return 2;
    case 0xc0064900:
    case 0xc0065800: return 8;
    default: return 0;
    }
}

// Decode a contiguous sync span. base is the guest byte address of words[0]
// (zero for standalone structural decoding). Offsets and lengths are dwords
// relative to this span. The caller owns target validation, ordered execution
// and checking that interrupt releases also terminate the enclosing stream.
inline std::vector<SyncStep> decode_graphics_sync(std::span<const uint32_t> words,
                                                  uint64_t base = 0, bool after_buffer_flush = false) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_submission");
    };
    require(!words.empty() && base % 4 == 0 && words.size() <= (UINT64_MAX - base) / 4);
    std::vector<SyncStep> steps;
    for (size_t at = 0; at < words.size();) {
        const auto remaining = words.subspan(at);
        const auto length = graphics_sync_words(remaining);
        require(length && length <= remaining.size());
        const auto p = remaining.first(length);
        // AnyPS5 7251c7a8 Pm4.cpp Validate: unaddressed partial/cache
        // flushes and graphics ACQUIRE_MEM. Preserve GCR for the executor.
        if (p[0] == 0xc0004600) {
            require(p[1] == 0x407 || p[1] == 0x410 || p[1] == 0x2e || p[1] == 0x2c);
            steps.push_back({SyncStep::event, at, length, 0, p[1]});
        } else if (p[0] == 0xc0065800) {
            require(p[3] == 0xff && !p[5] && p[6] == 0x19);
            require((!p[1] && p[2] == UINT32_MAX && !p[4] &&
                     (p[7] == 0x103c0 || (after_buffer_flush && p[7] == 0x103e0))) ||
                    (p[1] == 0x4000 && p[2] == 0xfffffffe && p[4] == 1 && !p[7]));
            steps.push_back({SyncStep::acquire, at, length, 0, p[7]});
        } else if (p[0] == 0xc0064900) {
            const bool timestamp = p[2] == (3u << 29);
            const bool interrupt = p[2] == ((2u << 29) | (2u << 24));
            const auto address = p[3] | (uint64_t(p[4]) << 32);
            const auto value = p[5] | (uint64_t(p[6]) << 32);
            require((p[1] & ~0x06000000u) == 0x528 && !p[7] && address % 8 == 0 &&
                    (timestamp || p[2] == (2u << 29) || (interrupt && address && length == remaining.size())));
            steps.push_back({SyncStep::release, at, length, address, value, UINT64_MAX, timestamp, interrupt});
        } else {
            const auto start = base ? base + at * 4 : 0;
            // The strict decoder checks all scratch fields, including the
            // closing global acquire. The graphics-only GCR variants share
            // that layout. Adapt only this field for structural validation,
            // leaving the input and returned cache operation unchanged.
            std::array<uint32_t, 47> scratch;
            require(p.size() == scratch.size());
            std::copy(p.begin(), p.end(), scratch.begin());
            if (graphics_scratch_acquire(p.back())) scratch.back() = 0x320;
            for (auto step : decode_sync_span(scratch, start)) {
                if (step.kind == SyncStep::dma && start)
                    require(step.address >= start + 4 && step.address < start + 40);
                if (step.kind == SyncStep::acquire) step.value = p.back();
                step.offset += at;
                steps.push_back(step);
            }
        }
        at += length;
    }
    return steps;
}

} // namespace ps5::gpu
