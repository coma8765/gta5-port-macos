#pragma once

#include "gpu/indexed_queue.hpp"
#include "gpu/submission.hpp"
#include "scoped_submit.hpp"
#include <algorithm>
#include <array>
#include <initializer_list>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// Effects are in issue order, with the dispatch at grid.offset. The caller
// owns shader/resource validation, label visibility and retirement. A wait
// is a real prerequisite even when every packet is structurally valid.
struct ScopedVolumePlan {
    gpu::GridStep grid;
    std::vector<gpu::SyncStep> effects;
};

namespace volume_detail {
using Effects = std::array<gpu::SyncStep, 9>;
inline constexpr size_t launch = 40, dispatch = 74, flush = 79;

inline bool packets(const gpu::SubmissionCapture& capture, Effects& effects) noexcept {
    using gpu::Address;
    using gpu::Word;
    using Step = gpu::SyncStep;
    const std::span<const Word> commands = capture.commands.words;
    const auto base = capture.commands.address;
    if (capture.origin != gpu::Origin::live || capture.queue_id <= compute_begin ||
        capture.queue_id > compute_end || !capture.sequence || commands.size() < 113 ||
        !base || base % 4 || base > (Address{1} << 48) - commands.size_bytes())
        return false;

    // Early SET_SH_REGs can only touch compute users which the full
    // launch overwrites before dispatch. No user data is read by the
    // intervening timestamps or memory wait.
    const size_t prefix = commands.size() - 113;
    if (prefix) {
        if (prefix < 3 || prefix > 12 || commands[0] != (0xc0007600u | Word(prefix-2) << 16) ||
            commands[1] < 0x240 || commands[1] > 0x24a - (prefix-2)) return false;
    }
    const auto w = commands.subspan(prefix);

    auto at = [&](size_t offset, std::initializer_list<Word> values) {
        return std::equal(values.begin(), values.end(), w.subspan(offset).begin());
    };
    auto pair = [&](size_t offset) { return w[offset] | (Address(w[offset + 1]) << 32); };
    auto release = [&](size_t index, size_t offset, bool timestamp) {
        if (!at(offset, {0xc0064900, 0x06000528, timestamp ? 0x60000000u : 0x40000000u}) ||
            w[offset + 7] || (timestamp && pair(offset + 5)))
            return false;
        effects[index] = {Step::release, offset, 8, pair(offset + 3), pair(offset + 5),
                          UINT64_MAX, timestamp};
        return true;
    };

    // AnyPS5 7251c7a8, Execution/src/Pm4.cpp DecodeWait / WaitCompares.
    // Only the tagged memory equality wait, full 64-bit mask and no op bits.
    if (!release(0, 0, true) || !release(1, 8, true) ||
        !at(16, {0xc0027900, 0x342, 0xc8020000u | w[23], w[22], 0xc0079300, 0x13}) ||
        !at(26, {UINT32_MAX, UINT32_MAX, 0x19, 0xc0017900, 0x342, 0xc8000000}) ||
        !release(3, 32, true))
        return false;
    effects[2] = {Step::wait, 16, 16, pair(22), pair(24), pair(26)};

    // Full SET_SH_REG launch. Both checksum writes and all ten user
    // words belong to this submission. No inherited state or scratch.
    if (!at(launch, {0xc0027600, 0x20c}) || !pair(42) || w[43] > 0xff ||
        !at(44, {0xc0017600, 0x22a}) || !at(47, {0xc0017600, 0x22a}) ||
        !at(50, {0xc0027600, 0x212, 0x402c0101, 0x1394, 0xc0017600, 0x228, 0,
                 0xc0037600, 0x207, 4, 4, 4, 0xc00a7600, 0x240}) ||
        !at(dispatch, {0xc0031500, 16, 16, 16, 0x41}))
        return false;

    // CS_PARTIAL_FLUSH and a zero-range ACQUIRE_MEM precede all results.
    if (!at(flush, {0xc0004600, 0x407, 0xc0065800, 0, 0, 0, 0, 0, 0x19, 0x103e0}) ||
        !release(6, 89, false) || !release(7, 97, true) || !release(8, 105, false))
        return false;
    effects[4] = {Step::event, flush, 2, 0, w[80]};
    effects[5] = {Step::acquire, 81, 8, 0, w[88]};

    // Each external qword must be independent, including the wait source.
    for (size_t i = 0; i < effects.size(); ++i) {
        auto& step = effects[i];
        step.offset += prefix;
        if (step.kind != Step::release && step.kind != Step::wait) continue;
        const auto address = step.address;
        if (!address || address >> 48 || address % 8 ||
            (address < base + commands.size_bytes() && base < address + 8))
            return false;
        for (size_t j = 0; j < i; ++j)
            if (effects[j].address == address) return false;
    }
    return true;
}
}

inline bool matches_scoped_volume(const gpu::SubmissionCapture& capture) noexcept {
    volume_detail::Effects effects{};
    return volume_detail::packets(capture, effects);
}

inline ScopedVolumePlan plan_scoped_volume(const gpu::SubmissionCapture& capture) {
    constexpr auto begin = volume_detail::launch;
    volume_detail::Effects effects{};
    if (!volume_detail::packets(capture, effects)) throw std::runtime_error("invalid_scoped_volume_plan");
    const std::span<const gpu::Word> words = capture.commands.words;
    try {
        auto queue = gpu::CommandReducer{}.reduce_indexed(
            {words.subspan(effects.front().offset + begin, volume_detail::flush - begin), {}},
            capture.commands.address + (effects.front().offset + begin) * sizeof(gpu::Word));
        if (queue.steps.size() == 1) {
            auto* grid = std::get_if<gpu::GridStep>(&queue.steps.front());
            if (grid && grid->offset == volume_detail::dispatch - begin && grid->registers) {
                grid->offset += begin + effects.front().offset;
                return {*grid, {effects.begin(), effects.end()}};
            }
        }
    } catch (const gpu::Error&) {
        throw std::runtime_error("invalid_scoped_volume_plan");
    }
    throw std::runtime_error("invalid_scoped_volume_plan");
}
}
