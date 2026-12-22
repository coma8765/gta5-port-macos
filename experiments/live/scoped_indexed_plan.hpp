#pragma once

#include "scoped_graphics_sync.hpp"
#include "scoped_indirect.hpp"
#include "scoped_sync.hpp"
#include "scoped_write_set.hpp"

namespace ps5::runtime::live_profile {
struct ScopedIndexedPlan {
    uint32_t handle{}, index{};
    uint64_t argument{};
    std::vector<size_t> dispatches; // DISPATCH_DIRECT offsets before the rendering wait
    std::vector<size_t> draws; // DRAW_INDEX_OFFSET_2 header offsets in dwords
    std::vector<SyncStep> effects;
    ScopedSyncResult sync;
};

// Structural planning only. The caller must prove the register bindings,
// attachment, resource ownership and successful draws before publication.
inline ScopedIndexedPlan plan_scoped_indexed(const gpu::SubmissionCapture& capture) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_indexed_submission");
    };
    gpu::validate_submission(capture);
    const auto base = capture.commands.address;
    const std::span<const uint32_t> words(capture.commands.words);
    require(capture.origin == gpu::Origin::live && capture.queue_id == 1 && base && !(base % 4) &&
            words.size() <= (UINT64_MAX - base) / 4);
    ScopedIndexedPlan plan;
    uint64_t predicate = 0;
    size_t buffer_acquire = SIZE_MAX;
    bool flipped = false, fresh_sh = false;
    for (size_t at = 0; at < words.size();) {
        const auto p = words.subspan(at);
        const bool after_sh = fresh_sh;
        fresh_sh = p[0] == 0xc0036300;
        if (const auto n = scoped_graphics_sync_words(p)) {
            require(n <= p.size());
            uint32_t label = 0;
            for (auto step : decode_scoped_graphics_sync(p.first(n), base + at * 4, at == buffer_acquire)) {
                step.offset += at;
                switch (step.kind) {
                case SyncStep::nop: case SyncStep::event: break;
                case SyncStep::acquire: ++plan.sync.acquires; break;
                case SyncStep::dma: ++plan.sync.dma; break;
                case SyncStep::release:
                    if (step.mask == UINT32_MAX) label = uint32_t(step.value);
                    if (step.interrupt) {
                        require(flipped && n == p.size());
                        plan.sync.interrupt = true;
                    }
                    ++plan.sync.releases;
                    break;
                case SyncStep::wait:
                    require(label && (label & step.mask) == step.value);
                    ++plan.sync.waits;
                    break;
                default: require(false);
                }
                plan.effects.push_back(step);
            }
            at += n;
            continue;
        }
        require(!flipped && (!predicate || p[0] == 0xc004105c));
        const size_t n = 2 + ((p[0] >> 16) & 0x3fff);
        require(n <= p.size());
        switch (p[0]) {
        case 0xc0021018:
            require(!plan.handle && p[1] && p[2] < 2 && !p[3]);
            plan.handle = p[1];
            plan.index = p[2];
            break;
        case 0xc0039f00: case 0xc0036300: case 0xc0036400:
            require((p[1] || p[2]) && !(p[1] % 4) && p[3] == 0x80000000 && p[4] && p[4] <= 0x3fff);
            break;
        case 0xc00e7600: // Restore the previous compute user bank without launching.
            require(!plan.handle && p[1] == 0x240);
            break;
        case 0xc0087600: {
            if (p[1] == 0x8c) break;
            // A previous buffer launch leaves an eight-word restore at
            // the head of the next stream. It cannot authorize a launch.
            if (!at && p[1] == 0x240 && p.size() > n && p[n] != 0xc0031500) break;
            // Independent one-dimensional stores share a final partial
            // flush and global acquire. Each launch has fresh SH state.
            require(after_sh && !plan.handle && p[1] == 0x240 && p.size() >= 25 &&
                    p[10] == 0xc0031500 && p[11] && p[12] == 1 && p[13] == 1 &&
                    p[14] == 0x41 && plan.dispatches.size() < gpu::max_submission_resources);
            const auto tail = p.subspan(15);
            require((tail[0] == 0xc0036300 && tail[5] == 0xc0087600 && tail[6] == 0x240) ||
                    (tail[0] == 0xc0004600 && tail[1] == 0x407 && tail[2] == 0xc0065800 && !tail[3]));
            if (tail[0] == 0xc0004600) buffer_acquire = at + 17;
            plan.dispatches.push_back(at + 10);
            at += 15;
            continue;
        }
        case 0xc0147600: require(p[1] == 0xc); break;
        case 0xc0107600: require(p[1] == 0xc || p[1] == 0x240); break;
        case 0xc00c7600: {
            // A fresh compute user bank, direct grid, partial flush and
            // global acquire. Leave both sync packets for the usual decoder.
            require(!plan.handle && p[1] == 0x240);
            // A queue can restore its user bank without launching work.
            if (p.size() == n || p[n] != 0xc0031500) break;
            require(p.size() >= 29 && p[15] && p[16] && p[17] && p[18] == 0x41 &&
                    p[19] == 0xc0004600 && p[20] == 0x407 && p[21] == 0xc0065800 &&
                    !p[22] && plan.dispatches.size() < gpu::max_submission_resources);
            plan.dispatches.push_back(at + 14);
            at += 19;
            continue;
        }
        case 0xc0002f00: {
            // One instance, explicit u32 index buffer, capacity, type and
            // offset draw. Each draw supplies fresh index state.
            require(plan.handle && p.size() >= 15 && p[1] == 1 && p[2] == 0xc0012600 &&
                    p[5] == 0xc0001300 && p[7] == 0xc0017a00 && p[8] == 0x20000243 &&
                    p[9] == 0x401 && p[10] == 0xc0033500 && p[11] == p[13] && p[13] && !p[14]);
            const auto address = p[3] | (uint64_t(p[4]) << 32);
            require(address && !(address % 4) && address <= (uint64_t{1} << 48) - uint64_t(p[6]) * 4 &&
                    p[12] <= p[6] && p[13] <= p[6] - p[12]);
            plan.draws.push_back(at + 10);
            at += 15;
            continue;
        }
        case 0xc0022000: {
            require(!plan.draws.empty() && p.size() >= 12);
            const auto jump = scoped_predicated_jump(p.first(12));
            predicate = jump.predicate;
            const auto it = std::ranges::find(capture.resources, predicate, &gpu::Resource::address);
            // Only the proven inactive branch is supported. The journal
            // also treats these eight bytes as an immutable dependency.
            require(it != capture.resources.end() && it->bytes.size() == 8 &&
                    std::ranges::all_of(it->bytes, [](auto b) { return b == 0; }));
            at += 12;
            continue;
        }
        case 0xc004105c:
            require(!plan.draws.empty() && p[1] == plan.handle && p[2] == plan.index && p[3] == 1);
            plan.argument = p[4] | (uint64_t(p[5]) << 32);
            flipped = true;
            break;
        default: require(false);
        }
        at += n;
    }
    require(plan.sync.interrupt);
    if (predicate)
        for (const auto& step : plan.effects)
            if (step.kind == SyncStep::release) require(step.address != predicate);
    return plan;
}

// Use a fresh journal for this submission. Scratch initialization is a
// shared-memory dword store. The caller owns commit and flip retirement.
inline void stage_scoped_indexed_sync(const ScopedIndexedPlan& plan, ScopedWriteSet& writes,
                                      auto&& clock_ticks) {
    size_t nop = 0;
    for (const auto& step : plan.effects) {
        if (step.kind == SyncStep::nop) nop = step.offset;
        else if (step.kind == SyncStep::dma ||
                 (step.kind == SyncStep::release && step.mask == UINT32_MAX))
            writes.stage_scratch(nop, step.address, uint32_t(step.value));
        else if (step.kind == SyncStep::release && step.address) {
            const uint64_t value = step.timestamp ? clock_ticks() : step.value;
            writes.stage(step.address, std::bit_cast<std::array<uint8_t, 8>>(value));
        }
    }
}
}
