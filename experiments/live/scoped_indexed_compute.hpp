#pragma once

#include "gpu/scalar_views.hpp"
#include "scoped_capture.hpp"
#include "scoped_copy_extent.hpp"
#include "scoped_delayed_grid.hpp"
#include "scoped_resources.hpp"

namespace ps5::runtime::live_profile {
namespace scoped_detail {
// A graphics compiler can check the final copy binding without reading
// the constants. Live execution also proves the program and memory owners.
inline std::array<gpu::BufferRange,2> indexed_copy_operands(const ScopedDispatchState& state) {
    if (state.resource2 != copy_resource2 || state.threads != copy_local_threads ||
        !state.present[12] || !state.present[13])
        throw gpu::Error{"invalid_scoped_copy_state",state.offset};
    const uint64_t destination = state.user[12] | (uint64_t(state.user[13]) << 32);
    if (!destination || destination % 4)
        throw gpu::Error{"invalid_scoped_copy_state",state.offset};
    gpu::check_resource_range(destination,32);
    const gpu::Float4Buffer constants(std::span(state.user).subspan<8,4>(),3);
    return {{{constants.address(), constants.size_bytes()}, {destination, 32}}};
}

// Called after plan_scoped_indexed has proved the dispatch boundaries,
// synchronization and absence of conditional control flow before the draws.
// The caller authenticates each final program pair against live registration.
inline std::vector<ScopedDispatchState> fold_indexed_compute(
        const gpu::SubmissionCapture& capture, std::span<const size_t> offsets,
        auto&& verified_prefix, bool compute_tables_only, auto&& table_at) {
    using Word = uint32_t;
    using Pair = services::Shader::ProgramPair;
    auto require = [](bool valid) {
        if (!valid) throw std::runtime_error("invalid_indexed_compute_state");
    };
    require(offsets.size() <= gpu::max_submission_resources);
    std::vector<ScopedDispatchState> states;
    ScopedDispatchState state{};
    std::optional<Pair> program;
    // The block move uses four descriptors. Require one complete direct
    // bank after the last program selection, including on repeated grids.
    bool direct_bank = false;
    auto write = [&](Word reg, Word value) {
        require(reg < 0x400);
        // Full-image stores require a zero group origin on all axes.
        if (reg >= 0x204 && reg <= 0x206) require(!value);
        if (reg == 0x212) state.resource1 = value;
        if (reg == 0x213) state.resource2 = value;
        if (reg >= 0x207 && reg <= 0x209) state.threads[reg - 0x207] = value;
        if (reg >= 0x240 && reg < 0x240 + state.user.size()) {
            direct_bank = false;
            state.user[reg - 0x240] = value;
            state.present[reg - 0x240] = true;
        }
    };
    // A program LO/HI pair must be consecutive in the same packet.
    auto apply = [&](size_t count, auto pair) {
        for (size_t i = 0; i < count; ++i) {
            const auto [reg, value] = pair(i);
            require(reg != 0x20d);
            if (reg != 0x20c) {
                write(reg, value);
                continue;
            }
            require(++i < count);
            const auto [hi, high] = pair(i);
            require(hi == 0x20d);
            direct_bank = false;
            program = Pair{reg, value, hi, high};
        }
    };

    const std::span<const Word> words = capture.commands.words;
    size_t remaining = gpu::max_submission_bytes / 8;
    size_t leading = SIZE_MAX;
    IndexedRestores restores;
    for (size_t at = 0; at < words.size();) {
        const auto p = words.subspan(at);
        const size_t n = 2 + ((p[0] >> 16) & 0x3fff);
        require(p[0] >> 30 == 3 && n <= p.size());
        const bool restoring = restores.contains(at,p);
        if (p[0] == 0xc0031500) {
            require(states.size() < offsets.size() && offsets[states.size()] == at &&
                    program && p[1] && p[2] && p[3] && p[4] == 0x41 &&
                    state.resource2 && std::ranges::all_of(state.threads, [](Word v) { return v != 0; }) &&
                    std::ranges::all_of(std::span(state.present).first(state.resource2 == 0x90 ? 8 : 12), [](bool v) { return v; }));
            if (state.resource2 == block_move_resource2 && !direct_bank)
                throw gpu::Error{"incomplete_block_move_bank",at,0,0,"packet",p[0]};
            direct_bank = false;
            state.offset = at;
            state.leading_grid = at == leading;
            state.code = verified_prefix(*program);
            states.push_back(state);
        } else if (states.size() < offsets.size()) {
            require(at < offsets[states.size()]);
            if ((p[0] & 0xffff) == 0x7600) {
                require(n >= 3 && p[1] < 0x400 && n - 2 <= 0x400 - p[1]);
                apply(n - 2, [&](size_t i) { return std::pair{p[1] + Word(i), p[2 + i]}; });
                if (p[0] == 0xc0107600 && p[1] == 0x240) direct_bank = true;
            } else if (p[0] == 0xc0036300 && !restoring) {
                const auto base = p[1] | (uint64_t(p[2]) << 32);
                require(base && !(base % 4) && p[3] == 0x80000000 &&
                        p[4] && p[4] <= 0x3fff && p[4] <= remaining);
                remaining -= p[4];
                auto table = table_at(base,p[4]);
                // A delayed launch must carry its own compute program,
                // resource controls and workgroup shape. A graphics restore
                // cannot reuse stale compute state across an acquire.
                const auto first = leading_grid(p);
                if (first) leading = at + first;
                const auto delayed = first ? first : delayed_grid(p);
                constexpr std::array<Word,6> required{0x207,0x208,0x209,0x20c,0x212,0x213};
                std::array<bool,required.size()> found{};
                std::optional<Word> resource3;
                apply(p[4], [&](size_t i) {
                    std::array<Word, 2> record;
                    std::memcpy(record.data(), table.data() + i * 8, 8);
                    // Copy submissions publish the direct user bank only.
                    // Their tables cannot silently mutate another user bank.
                    if (compute_tables_only) require(record[0] >= 0x200 && record[0] < 0x240);
                    if (first && record[0]==0x228) resource3=record[1];
                    if (delayed)
                        for (size_t j = 0; j < required.size(); ++j)
                            if (record[0] == required[j]) found[j] = true;
                    return record;
                });
                if (delayed) {
                    const auto count = (p[5] >> 16) & 0x3fff;
                    if (first && state.resource2==0xba0 && resource3!=0)
                        throw gpu::Error{"invalid_r16_upload_resources",at+first,0,0,"packet",p[first]};
                    if (std::ranges::find(found,false) != found.end() || ((state.resource2 >> 1) & 31) != count)
                        throw gpu::Error{"invalid_delayed_compute_state",at+delayed,0,0,"packet",p[delayed]};
                }
            }
        }
        at += n;
    }
    require(states.size() == offsets.size());
    return states;
}
}

inline std::vector<ScopedDispatchState> capture_indexed_compute(
        const gpu::SubmissionCapture& capture, std::span<const size_t> offsets,
        auto&& verified_prefix, bool compute_tables_only = false) {
    gpu::validate_submission(capture);
    std::vector<gpu::Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
    return scoped_detail::fold_indexed_compute(capture,offsets,verified_prefix,compute_tables_only,
        [&](uint64_t address, size_t pairs) { return gpu::resource_range(address,8*pairs,memory); });
}

inline std::vector<ScopedDispatchState> capture_indexed_compute(
        const IndexedLiveInventory& inventory, std::span<const size_t> offsets,
        auto&& verified_prefix, bool compute_tables_only = false) {
    return scoped_detail::fold_indexed_compute(inventory.diagnostic(),offsets,verified_prefix,compute_tables_only,
        [&](uint64_t address, size_t pairs) { return inventory.table(address,pairs); });
}
}
