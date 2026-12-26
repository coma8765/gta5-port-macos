#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

// Adapted from scoped_sync_decode.hpp, including verified blank flips.
namespace ps5::gpu::offline {
struct SyncStep {
    enum Kind { nop, dma, release, wait, acquire, event, blank_flip } kind;
    // Whole packet in dwords, including both tags for a wait. Only the
    // payload [offset + 1, offset + length) of a NOP can hold scratch data.
    size_t offset, length;
    uint64_t address{}, value{}, mask{};
    bool timestamp{};
    bool interrupt{};
};

struct SyncDecodeError : std::runtime_error {
    size_t offset;
    explicit SyncDecodeError(size_t at) : std::runtime_error("unsupported_scoped_submission"), offset(at) {}
};

// AnyPS5 7251c7a8 libSceAgcDriver/Execution/src/Pm4.cpp (dmaSource,
// dmaDestination, DecodeLabelWrite) and the DCB wrappers in scoped_dma.hpp.
// Memory ownership, scratch placement and timestamp sampling belong to the
// executor. Decode the complete stream before allowing any side effects.
inline std::vector<SyncStep> decode_scoped_sync(std::span<const uint32_t> words, uint64_t base = 0) {
    size_t packet_offset{};
    auto require = [&](bool ok) {
        if (!ok) throw SyncDecodeError(packet_offset);
    };
    auto combine = [](uint32_t lo, uint32_t hi) { return lo | (uint64_t(hi) << 32); };
    std::vector<SyncStep> steps;
    size_t at = 0;
    auto take = [&](SyncStep::Kind kind, uint32_t header, size_t length) {
        packet_offset = at;
        require(words.size() - at >= length && words[at] == header);
        const auto packet = words.subspan(at, length);
        steps.push_back({kind, at, length});
        at += length;
        return packet;
    };
    constexpr uint32_t cache = 3u << 25;
    bool scratch = false, blank = false;
    while (at < words.size()) {
        packet_offset = at;
        if (words[at] == 0xc0064900) {
            const auto p = take(SyncStep::release, 0xc0064900, 8);
            const bool timestamp = p[2] == (3u << 29);
            const bool interrupt = p[2] == ((2u << 29) | (2u << 24));
            require((p[1] & ~cache) == 0x528 && (timestamp || interrupt || p[2] == (2u << 29)) && !p[7]);
            auto& step = steps.back();
            step.address = combine(p[3], p[4]);
            require(step.address % 8 == 0);
            if (interrupt) require(at == words.size() && step.address);
            step.value = combine(p[5], p[6]);
            step.mask = UINT64_MAX;
            step.timestamp = timestamp;
            step.interrupt = interrupt;
            if (blank) require(scratch && (at == words.size() ? interrupt : timestamp));
            continue;
        }

        // DcbState/src/Display.cpp stores the signed index as a dword.
        // libSceVideoOut/include/VideoOutDriver.hpp defines -1 as BLANK,
        // distinct from BLACK and from any registered display surface.
        if (words[at] == 0xc004105c) {
            require(steps.size() == 1 && steps.front().timestamp);
            const auto flip = take(SyncStep::blank_flip, 0xc004105c, 6);
            require(flip[1] && flip[2] == UINT32_MAX && flip[3] == 1 && !flip[4] && !flip[5]);
            steps.back().value = flip[1];
            blank = true;
        }
        if (blank) require(!scratch && at < words.size());

        // Unaddressed EVENT_WRITE barriers in the idle preamble only.
        if (words[at] == 0xc0004600) {
            for (uint32_t event : {0x407u, 0x410u, 0x2eu, 0x2cu}) {
                const auto p = take(SyncStep::event, 0xc0004600, 2);
                require(p[1] == event);
                steps.back().value = event;
            }
        }
        const auto nop_offset = at;
        const auto nop = take(SyncStep::nop, 0xc0081000, 10);
        const auto dma = take(SyncStep::dma, 0xc0055000, 7);
        // Immediate dword to memory, no register or GDS selectors.
        constexpr uint32_t dma_options = (1u << 31) | cache | (3u << 13);
        require((dma[1] & ~dma_options) == 0x40000000 && !dma[2] && !dma[3] && dma[6] == 4);
        const auto label = combine(dma[4], dma[5]);
        require(label && !(label >> 48) && label % 4 == 0);
        // A fresh snapshot of a previously submitted buffer can retain the
        // last release's 1 only at the exact dword this DMA will clear.
        for (size_t i = 1; i < nop.size(); ++i)
            require(!nop[i] || (nop[i] == 1 && base && label >= base &&
                                label - base == (nop_offset + i) * sizeof(uint32_t)));
        steps.back().address = label;
        steps.back().mask = UINT32_MAX;

        const auto release = take(SyncStep::release, 0xc0064900, 8);
        const auto action = release[1] & ~cache;
        require((action == 0x514 || action == 0x52d) &&
                (release[2] == 0x20000000 || release[2] == 0x20010000) &&
                combine(release[3], release[4]) == label && release[5] == 1 && !release[6] && !release[7]);
        steps.back().address = label;
        steps.back().value = release[5];
        steps.back().mask = UINT32_MAX;

        const auto wait = take(SyncStep::wait, 0xc0027904, 14);
        require(wait[1] == 0x342 && wait[2] == (0xc8010000u | dma[5]) && wait[3] == dma[4] &&
                wait[4] == 0xc0053c00 && (wait[5] & ~cache) == 0x13 && combine(wait[6], wait[7]) == label &&
                wait[9] && wait[10] == 0x19 &&
                wait[11] == 0xc0017904 && wait[12] == 0x342 && wait[13] == 0xc8000000);
        steps.back().address = label;
        steps.back().value = wait[8];
        steps.back().mask = wait[9];

        const auto acquire = take(SyncStep::acquire, 0xc0065800, 8);
        require(acquire[1] == 0x7fc0 && acquire[2] == 0xfffffffe && acquire[3] == 0xff &&
                acquire[4] == 1 && !acquire[5] && acquire[6] == 0x19 &&
                (acquire[7] == 0x103c0 || acquire[7] == 0x103e0 || acquire[7] == 0x183c0 ||
                 acquire[7] == 0x320 || acquire[7] == 0xc3a1 || acquire[7] == 0x1c3e1));
        steps.back().value = acquire[7];
        scratch = true;
        // A blank submission ends with a timestamp and an interrupt release.
        if (blank) require(words.size() - at == 16);
    }
    require(!steps.empty());
    return steps;
}
}
