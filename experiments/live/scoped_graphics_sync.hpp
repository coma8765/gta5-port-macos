#pragma once

#include "scoped_sync_decode.hpp"

#include <algorithm>
#include <array>

namespace ps5::runtime::live_profile {

// The ordered WRITE_DATA barrier owns a 32-byte aligned-label region
// within the physical NOP. The clear and release target its first dword.
// Keep inventory and planning on the same proof before treating the label
// as command scratch instead of a separate guest allocation.
inline constexpr size_t write_barrier_words = 53;
inline uint64_t indexed_write_label(std::span<const uint32_t> words, uint64_t base) {
    if (!base || base % 4 || base > (1ull << 48) - 4 * write_barrier_words ||
        words.size() < write_barrier_words || words[0] != 0xc0081000) return 0;
    const auto label = (base + 11) & ~uint64_t{7};
    const auto lo = uint32_t(label), hi = uint32_t(label >> 32);
    for (size_t i = 1; i < 10; ++i)
        if (words[i] && !(base + i * 4 == label && words[i] == 1)) return 0;
    // As in gpu::SyncState, the acquire covers all 256-byte blocks
    // intersecting the scratch region, including a possible page crossing.
    const uint32_t blocks = ((lo & 255) + 32 + 255) / 256;
    const auto gcr = words[52];
    if (gcr != 0x300 && gcr != 0x320) return 0;
    const std::array<uint32_t, write_barrier_words-10> expected{
        0xc0033700, 0x100200, lo, hi, 0,
        0xc0064900, 0x52d, 0x20010000, lo, hi, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000 | hi, lo,
        0xc0053c00, 0x13, lo, hi, 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x80000000, blocks, 0, uint32_t(label >> 8), uint32_t(label >> 40), 0x19, 0x9000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, gcr};
    return std::ranges::equal(words.subspan(10, expected.size()), expected) ? label : 0;
}

// Size of one sync unit in dwords, including the entire inseparable
// NOP / immediate DMA / release / tagged wait / acquire scratch sequence.
// This is a header classifier only. Check remaining.size() before slicing.
inline size_t scoped_graphics_sync_words(std::span<const uint32_t> remaining) {
    if (remaining.empty()) return 0;
    switch (remaining.front()) {
    case 0xc0081000: return 47;
    case 0xc0004600: return 2;
    case 0xc0064900:
    case 0xc0065800: return 8;
    default: return 0;
    }
}

enum class AcquireContext { ordinary, opening, buffer_flush };

// Decode a contiguous sync span. base is the guest byte address of words[0]
// (zero for standalone structural decoding). Offsets and lengths are dwords
// relative to this span. The caller owns target validation, ordered execution
// and checking that interrupt releases also terminate the enclosing stream.
inline std::vector<SyncStep> decode_scoped_graphics_sync(std::span<const uint32_t> words,
                                                         uint64_t base = 0,
                                                         AcquireContext context = AcquireContext::ordinary) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_submission");
    };
    require(!words.empty() && base % 4 == 0 && words.size() <= (UINT64_MAX - base) / 4);
    std::vector<SyncStep> steps;
    for (size_t at = 0; at < words.size();) {
        const auto remaining = words.subspan(at);
        const auto length = scoped_graphics_sync_words(remaining);
        require(length && length <= remaining.size());
        const auto p = remaining.first(length);
        // AnyPS5 7251c7a8 Pm4.cpp Validate: unaddressed partial/cache
        // flushes and graphics ACQUIRE_MEM. Preserve GCR for the executor.
        if (p[0] == 0xc0004600) {
            require(p[1] == 0x407 || p[1] == 0x410 || p[1] == 0x2e || p[1] == 0x2c);
            steps.push_back({SyncStep::event, at, length, 0, p[1]});
        } else if (p[0] == 0xc0065800) {
            require(p[6] == 0x19);
            if (context == AcquireContext::opening && !at && !p[1] && p[7] == 0x280) {
                // As in graphics chains, a range in 256-byte blocks orders
                // synchronous work and grants no access to the target.
                const auto blocks = p[2] | (uint64_t(p[3]) << 32);
                const auto first = p[4] | (uint64_t(p[5]) << 32);
                require(blocks && p[3] <= 0xff && p[5] <= 0xff && blocks <= (1ull << 40) - first);
            } else {
                require(p[3] == 0xff && !p[5]);
                require((!p[1] && p[2] == UINT32_MAX && !p[4] &&
                         (p[7] == 0x103c0 || (context == AcquireContext::buffer_flush && p[7] == 0x103e0))) ||
                        (p[1] == 0x4000 && p[2] == 0xfffffffe && p[4] == 1 && !p[7]));
            }
            steps.push_back({SyncStep::acquire, at, length, 0, p[7]});
        } else if (p[0] == 0xc0064900) {
            const bool cache_timestamp = p[2] == 0x60010000;
            const bool timestamp = cache_timestamp || p[2] == (3u << 29);
            const bool interrupt = p[2] == ((2u << 29) | (2u << 24));
            const auto address = p[3] | (uint64_t(p[4]) << 32);
            const auto value = p[5] | (uint64_t(p[6]) << 32);
            if (cache_timestamp) require(address && address < (1ull << 48));
            require((p[1] & ~0x06000000u) == 0x528 && !p[7] && address % 8 == 0 &&
                    (timestamp || p[2] == (2u << 29) || (interrupt && address && length == remaining.size())));
            steps.push_back({SyncStep::release, at, length, address, value, UINT64_MAX, timestamp, interrupt});
        } else {
            const auto start = base ? base + at * 4 : 0;
            // The strict decoder checks all scratch fields, including the
            // closing global acquire. Two graphics-only GCR variants share
            // that layout. Adapt only this field for structural validation,
            // leaving the input and returned cache operation unchanged.
            std::array<uint32_t, 47> scratch;
            require(p.size() == scratch.size());
            std::copy(p.begin(), p.end(), scratch.begin());
            if (p.back() == 0x103c0 || p.back() == 0x103e0) scratch.back() = 0x320;
            for (auto step : decode_scoped_sync(scratch, start)) {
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

} // namespace ps5::runtime::live_profile
