#pragma once
#include "scoped_context.hpp"
#include "scoped_delayed_grid.hpp"

#include "gpu/buffer_view.hpp"
#include "gpu/draw_packet.hpp"
#include "gpu/video_slots.hpp"
#include "scoped_graphics_user.hpp"
#include "scoped_feedback_layout.hpp"
#include "scoped_graphics_sync.hpp"
#include "scoped_indirect.hpp"
#include "scoped_resources.hpp"
#include "scoped_sync.hpp"
#include "scoped_write_set.hpp"

#include <array>
#include <cstring>
#include <functional>
#include <optional>
#include <set>
#include <string_view>

namespace ps5::runtime::live_profile {
struct ScopedIndexedPlan {
    uint32_t handle{}, index{};
    uint64_t argument{};
    size_t offscreen_draw{}, offscreen_dispatch{};
    std::vector<size_t> dispatches; // DISPATCH_DIRECT offsets before the rendering wait
    std::vector<size_t> draws; // Ordinary draws in packet order, excluding paired feedback.
    size_t pre_wait_count{}; // Prefix of draws targeting independent attachments.
    size_t render_wait{SIZE_MAX}; // Packet offset, absent for independent-only submissions.
    std::vector<SyncStep> effects;
    ScopedSyncResult sync;
    std::vector<size_t> buffer_continuations; // Grids sharing a final partial flush and acquire.

    // Without a display wait all independent draws count toward the prefix.
    // A larger resource inventory does not imply a display suffix.
    bool mixed_display() const { return handle && pre_wait_count; }
};

// Structural planning only. The caller must prove the register bindings,
// attachment, resource ownership and successful draws before publication.
namespace scoped_detail {
// Additional independent compute runs, beginning at the bank after a fresh
// SH list. Match packet boundaries only. The planner still visits every
// table, grid and sync unit, and the executor still checks producer ordering.
struct DirectRun {
    enum Flush { full, partial, buffer, marked };
    size_t end{};
    Flush flush{};
};

inline bool dcb_marker(std::span<const uint32_t> p) {
    return !p.empty() && (p.front() & 0xc000ffff) == 0xc000102c;
}

inline DirectRun independent_direct_run(std::span<const uint32_t> p) {
    if (p.empty()) return {};
    size_t pos = 0;
    auto take = [&](uint32_t header, std::optional<uint32_t> control = {}) {
        const size_t length = 2 + ((header >> 16) & 0x3fff);
        if (length > p.size() - pos || p[pos] != header) return false;
        if (control && p[pos+1] != *control) return false;
        pos += length;
        return true;
    };
    auto launch = [&](uint32_t bank) {
        return take(bank,0x240) && take(0xc0031500);
    };
    // Two image launches can share the structural flush envelope. This
    // does not grant the buffer-store exception to the acquire requirement.
    if (p.front() == 0xc00c7600) {
        if (!launch(0xc00c7600)) return {};
        if (take(0xc0036300))
            return launch(0xc00c7600) ? DirectRun{pos,DirectRun::partial} : DirectRun{};
        // A second complete user bank can reuse the same SH table.
        // Require both events and the acquire before any further work.
        if (launch(0xc00c7600) && dcb_marker(p.subspan(pos)))
            return {pos,DirectRun::marked};
        return {};
    }
    // A direct launch may precede a full barrier. The opposite order
    // remains a delayed grid with its own binding proof.
    if ((p.front() != 0xc0087600 && p.front() != 0xc00e7600) || !launch(p.front())) return {};
    if (p.front() == 0xc00e7600 && dcb_marker(p.subspan(pos)))
        return {pos,DirectRun::marked};
    if (p.size()-pos >= 4 && p[pos] == 0xc0004600 && p[pos+2] == 0xc0004600)
        return {pos,DirectRun::full};

    // An eight-slot launch followed by shorter updates. The final SH list
    // precedes a cache event and acquire, then a full buffer and image pair.
    if (p.front() != 0xc0087600 || !take(0xc0036300) || !launch(0xc0047600)) return {};
    while (take(0xc0036300)) {
        if (pos < p.size() && p[pos] == 0xc0004600) {
            if (take(0xc0004600,0x2c) && take(0xc0065800,0x4000) &&
                launch(0xc0087600) && take(0xc0036300) && launch(0xc00c7600))
                return {pos,DirectRun::buffer};
            return {};
        }
        if (!launch(0xc0047600)) break;
    }
    return {};
}

// Rejection diagnostics only. Never synthesize a wait, partition the draws
// into display work or hand an executable plan to the observer.
struct IndexedFlipProbe {
    uint32_t handle, slot;
    size_t flip;
    std::span<const size_t> draws, dispatches;
    std::span<const SyncStep> suffix; // Timestamp before the flip through the closing interrupt.
};
using InspectIndexedFlip = std::function<void(const IndexedFlipProbe&)>;

inline ScopedIndexedPlan scan_indexed_packets(const gpu::SubmissionCapture& capture, bool preliminary,
                                               const IndexedLiveInventory* inventory, const IndexedCommandChain* chain,
                                               const InspectIndexedFlip& inspect) {
    size_t at = 0;
    auto require = [&](bool ok, size_t relative = 0) {
        if (!ok) throw gpu::Error{"unsupported_scoped_indexed_submission", at + relative};
    };
    // These decoders validate a complete unit relative to its first packet.
    // Keep their static reason strings alive after the exception unwinds.
    auto decode = [&](const char* reason, auto&& parse) {
        try { return parse(); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != reason) throw;
            throw gpu::Error{reason, at};
        }
    };
    const auto base = capture.commands.address;
    const std::span<const uint32_t> words(capture.commands.words);
    require(capture.origin == gpu::Origin::live && capture.queue_id == 1 && base && !(base % 4) &&
            words.size() <= (UINT64_MAX - base) / 4);
    ScopedIndexedPlan plan;
    gpu::DrawState index{.instances = 0}; // Unknown until NUM_INSTANCES.
    std::vector<gpu::Snapshot> snapshots;
    if (!preliminary && !inventory)
        for (const auto& r : capture.resources) snapshots.push_back({r.address, r.bytes});
    const auto memory = inventory ? inventory->memory() : std::span<const gpu::Snapshot>(snapshots);
    size_t indices_left = gpu::generic_vertex_budget, pairs_left = gpu::max_submission_bytes / 8;
    std::set<uint64_t> predicates;
    bool independent_only = false;
    DirectRun run;
    size_t buffer_acquire = SIZE_MAX;
    bool flipped = false, fresh_sh = false, pending_type = false;
    auto table = [&](size_t relative, uint32_t header) {
        const auto t = words.subspan(at + relative);
        require(t.size() >= 5 && t[0] == header, relative);
        const auto address = t[1] | (uint64_t(t[2]) << 32);
        require(address && !(address % 4) && t[3] == 0x80000000 && t[4] && t[4] <= 0x3fff &&
                address <= (uint64_t{1} << 48) - 8ull * t[4], relative);
    };
    // Check adjacency here. The main scan still decodes and journals both
    // packets, including the launch-specific acquire cache policy.
    auto partial_flush = [&](size_t relative) {
        const auto rest = words.subspan(at + relative);
        require(rest.size() >= 2 && rest[0] == 0xc0004600 && rest[1] == 0x407, relative);
        require(rest.size() >= 10 && rest[2] == 0xc0065800 && !rest[3], relative + 2);
    };
    // Only a buffer flush can use the stronger global acquire. Leave
    // the optional CX restore and both sync packets for normal validation.
    auto buffer_flush = [&](size_t relative) {
        const auto tail = words.subspan(at + relative);
        const size_t cx = !tail.empty() && tail[0] == 0xc0039f00 ? 5 : 0;
        require(tail.size() >= cx, relative);
        partial_flush(relative + cx);
        buffer_acquire = at + relative + cx + 2;
    };
    // scoped_copy emits the DCB push as a NUL-terminated NOP and
    // the pop as a register tag. Only the enclosed packets order work.
    auto marked_flush = [&](size_t relative, bool partial) {
        const auto tail = words.subspan(at + relative);
        const size_t push = 2 + ((tail.front() >> 16) & 0x3fff);
        require(push <= tail.size() && !(tail[push-1] >> 24), relative);
        size_t event = relative + push;
        auto body = tail.subspan(push);
        if (partial) {
            require(body.size() >= 2 && body[0] == 0xc0004600 && body[1] == 0x407, event);
            plan.effects.push_back({SyncStep::event, at + event, 2, 0, 0x407});
            event += 2;
            body = body.subspan(2);
        }
        constexpr std::array<uint32_t, 13> flush{
            0xc0004600, 0x410,
            0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x380,
            0xc0017904, 0x342, 0xc2000000};
        require(body.size() >= flush.size() && std::ranges::equal(body.first(flush.size()), flush), event);
        plan.effects.push_back({SyncStep::event, at + event, 2, 0, flush[1]});
        plan.effects.push_back({SyncStep::acquire, at + event + 2, 8, 0, flush[9]});
        ++plan.sync.acquires;
        return event + flush.size();
    };
    // Verify the complete graphics barrier envelope. The sync decoder still
    // checks and journals every event, scratch operation and acquire in order.
    auto barrier = [&](size_t relative) {
        size_t fault = 0;
        const auto b = indexed_barrier(words.subspan(at + relative), &fault);
        require(b.end != 0, relative + fault);
        return b;
    };
    IndexedRestores restores;
    bool terminal_pair = false;
    size_t rebind = SIZE_MAX;
    bool awaiting_flush = false, awaiting_draw = false;
    size_t expected_wait = SIZE_MAX;
    size_t post_draw_flush = SIZE_MAX, unwaited_flip = SIZE_MAX, suffix = 0;
    // Match the live indexed renderer. Resource and compiler limits are
    // separate from the number of packets that can reuse the same inputs.
    constexpr size_t max_draws = 4096;
    // A lone feedback pair keeps its existing attachment proof. With more
    // independent work both packets must participate in ordinary ordered
    // execution, including program and resource verification at each launch.
    size_t delayed = SIZE_MAX;
    auto order_pair = [&] {
        if (!plan.offscreen_draw) return;
        require(!plan.handle && at > plan.offscreen_dispatch &&
                plan.draws.size() < max_draws && plan.dispatches.size() < gpu::max_submission_resources);
        plan.draws.insert(plan.draws.begin(), plan.offscreen_draw);
        plan.dispatches.insert(plan.dispatches.begin(), plan.offscreen_dispatch);
        ++plan.pre_wait_count;
        plan.offscreen_draw = plan.offscreen_dispatch = 0;
    };
    const auto start = empty_context_prefix(words);
    for (at = start; at < words.size();) {
        const auto p = words.subspan(at);
        if (at == rebind) { awaiting_draw = true; rebind = SIZE_MAX; }
        const bool restoring = restores.contains(at,p);
        const bool after_sh = fresh_sh;
        fresh_sh = !restoring && p[0] == 0xc0036300;
        // A direct grid can overlap graphics state setup only. Fall through
        // to the ordinary validators so UC updates and budgets stay ordered.
        const size_t n = 2 + ((p[0] >> 16) & 0x3fff);
        const bool graphics_user = n <= p.size() && scoped_graphics_user_write(p.first(n));
        // A new graphics bank may begin the next draw in the same pass.
        // A compute user restore may interrupt graphics setup. The draw
        // remains mandatory and this write cannot authorize a dispatch.
        const bool restore_compute = p[0] == 0xc00c7600 && n < p.size() &&
                                     p[1] == 0x240 && p[n] != 0xc0031500;
        if (awaiting_draw && !graphics_user && !restore_compute)
            require(p[0] == 0xc0036400 || p[0] == 0xc0002f00 || p[0] == 0xc0012600 ||
                    p[0] == 0xc0001300 || p[0] == 0xc0017a00 ||
                    p[0] == 0xc0033500 || p[0] == 0xc0042700);
        if (awaiting_flush && !graphics_user &&
            p[0] != 0xc0039f00 && p[0] != 0xc0036300 && p[0] != 0xc0036400) {
            partial_flush(0);
            awaiting_flush = false;
        }
        if (unwaited_flip != SIZE_MAX) {
            // One or more release/acquire pairs, closed by a final interrupt.
            const auto count = plan.effects.size() - suffix;
            require(p[0] == (count % 2 ? 0xc0065800 : 0xc0064900));
        }
        if (const auto sync_words = scoped_graphics_sync_words(p)) {
            require(sync_words <= p.size());
            uint32_t label = 0;
            const auto steps = decode("unsupported_scoped_submission", [&] {
                const auto start = chain ? chain->address(at,sync_words) : base + at * 4;
                const auto context = !at ? AcquireContext::opening :
                                     at == buffer_acquire ? AcquireContext::buffer_flush : AcquireContext::ordinary;
                return decode_scoped_graphics_sync(p.first(sync_words), start, context);
            });
            for (auto step : steps) {
                const auto relative = step.offset;
                step.offset += at;
                switch (step.kind) {
                case SyncStep::nop: case SyncStep::event: break;
                case SyncStep::acquire: ++plan.sync.acquires; break;
                case SyncStep::dma: ++plan.sync.dma; break;
                case SyncStep::release:
                    if (unwaited_flip != SIZE_MAX)
                        require(step.address && step.address < (1ull << 48) &&
                                (!step.interrupt || plan.effects.size() > suffix), relative);
                    if (step.mask == UINT32_MAX) label = uint32_t(step.value);
                    if (step.interrupt) {
                        require((flipped || !plan.handle) && sync_words == p.size(), relative);
                        plan.sync.interrupt = true;
                    }
                    ++plan.sync.releases;
                    break;
                case SyncStep::wait:
                    require(label && (label & step.mask) == step.value, relative);
                    ++plan.sync.waits;
                    break;
                default: require(false);
                }
                plan.effects.push_back(step);
            }
            at += sync_words;
            continue;
        }
        if (flipped && n<=p.size() && scoped_queue_user_write(p.first(n))) {
            at+=n;
            continue;
        }
        require(!flipped && (!plan.handle || predicates.empty() || p[0] == 0xc004105c));
        require(n <= p.size());
        if (restoring || (p[0] == 0xc0017a00 && p[1] == 0x10000242) ||
            (p[0] == 0xc0017900 && p[1] == 0x24a) || graphics_user) {
            at += n;
            continue;
        }
        if (p[0] == 0xc0002f00 || p[0] == 0xc0012600 || p[0] == 0xc0001300 || p[0] == 0xc0017a00) {
            require(index.update(p.first(n), at));
            if (p[0] == 0xc0017a00) pending_type = false;
            at += n;
            continue;
        }
        if (after_sh && at >= run.end && !plan.handle && delayed == SIZE_MAX) {
            run = independent_direct_run(p);
            run.end += at;
        }
        if (at < run.end && (p[0] & 0xffff) == 0x7600) {
            // Keep each grid in submission order. These mixed runs never
            // grant the buffer-only exception to the acquire requirement.
            require(p.size() >= n+5 && p[n] == 0xc0031500, n);
            require(p[n+1] && p[n+2] && p[n+3] && p[n+4] == 0x41, n);
            if (p[0] == 0xc0047600 || p[0] == 0xc0087600)
                require(p[n+2] == 1 && p[n+3] == 1, n);
            size_t consumed = n + 5;
            if (at+n+5 == run.end) {
                if (run.flush == DirectRun::full) barrier(n+5);
                else if (run.flush == DirectRun::partial) awaiting_flush = true;
                else if (run.flush == DirectRun::marked) {
                    do {
                        consumed = marked_flush(consumed, true);
                    } while (dcb_marker(p.subspan(consumed)));
                    // Only an immediate full replacement of the same bank
                    // can reuse the SH table across these flushes.
                    const auto next = p.subspan(consumed);
                    if (p.front() == 0xc00e7600 && !next.empty() && next.front() == p.front()) {
                        const auto following = independent_direct_run(next);
                        if (following.flush == DirectRun::marked)
                            run.end = at + consumed + following.end;
                    }
                } else buffer_flush(n+5);
            }
            order_pair();
            require(plan.dispatches.size() < gpu::max_submission_resources, n);
            plan.dispatches.push_back(at+n);
            independent_only = true;
            at += consumed;
            continue;
        }
        switch (p[0]) {
        case 0xc0021018:
            require(!independent_only && !plan.handle && (plan.draws.empty() || at == expected_wait) &&
                    p[1] && p[2] < gpu::video_slot_count && !p[3]);
            plan.render_wait = at;
            plan.handle = p[1];
            plan.index = p[2];
            break;
        case 0xc0039f00: case 0xc0036300: case 0xc0036400: {
            table(0, p[0]);
            const bool direct = p[0] == 0xc0036300 && p.size() >= 7 &&
                                p[5] == 0xc0097600 && p[6] == 0x240;
            if (!direct && p[0] != 0xc0036400) break;
            if (preliminary) {
                if (!direct) pending_type = true;
                break;
            }
            // A nine-value bank must match its own SH control, without
            // borrowing registers left over from a preceding wider grid.
            // Indirect UC writes and direct INDEX_TYPE share one register.
            require(p[4] <= pairs_left);
            pairs_left -= p[4];
            std::span<const uint8_t> bytes;
            try {
                const auto address = p[1] | (uint64_t(p[2]) << 32);
                bytes = inventory ? inventory->table(address, p[4])
                                  : gpu::resource_range(address, 8ull * p[4], memory);
            } catch (gpu::Error& e) {
                e.offset = at; // The resource resolver has no command offset.
                throw;
            }
            uint32_t users = 0;
            for (size_t j = 0; j < bytes.size(); j += 8) {
                uint32_t pair[2];
                std::memcpy(pair, bytes.data() + j, sizeof(pair));
                if (direct && pair[0] == 0x213) users = (pair[1] >> 1) & 31;
                if (!direct && pair[0] == 0x243) index.type = pair[1];
            }
            require(!direct || users == 9);
            break;
        }
        case 0xc0097600: {
            require(after_sh && !plan.handle && !plan.draws.empty() && delayed == SIZE_MAX &&
                    p[1] == 0x240 && plan.dispatches.size() < gpu::max_submission_resources);
            require(p.size() >= n+5 && p[n] == 0xc0031500 && p[n+1] && p[n+2] && p[n+3] &&
                    p[n+4] == 0x41, n);
            constexpr std::array<uint32_t, 12> flush{
                0xc0004600, 0x407, 0xc0004600, 0x410,
                0xc0065800, 0x02007fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x8000};
            const auto tail = p.subspan(n+5);
            require(tail.size() >= flush.size() && std::ranges::equal(tail.first(flush.size()), flush), n+5);
            order_pair();
            plan.dispatches.push_back(at+n);
            const auto event = at+n+5;
            plan.effects.push_back({SyncStep::event, event, 2, 0, flush[1]});
            plan.effects.push_back({SyncStep::event, event+2, 2, 0, flush[3]});
            plan.effects.push_back({SyncStep::acquire, event+4, 8, 0, flush.back()});
            ++plan.sync.acquires;
            independent_only = true;
            at = event + flush.size();
            post_draw_flush = at;
            continue;
        }
        case 0xc0107600:
        case 0xc00e7600: {
            // Only a fresh SH table and a complete barrier can bind a
            // delayed grid. A bank restore alone grants no launch authority.
            require((!plan.handle || p[0] == 0xc0107600) && p[1] == 0x240);
            if (after_sh) {
                const auto binding = words.subspan(at-5);
                if (const auto first = leading_grid(binding)) {
                    require(!plan.handle && delayed == SIZE_MAX);
                    delayed = at - 5 + first;
                } else if (p.size() > n + 2 && p[n] == 0xc0004600 && p[n+2] == 0xc0004600) {
                    const auto b = barrier(n);
                    if (b.grid) {
                        require(delayed == SIZE_MAX && b.matches(n), n + b.end);
                        delayed = at + n + b.grid;
                    }
                }
            }
            break;
        }
        case 0xc0087600: {
            // A previous buffer launch leaves an eight-word restore at
            // the head of the next stream. It cannot authorize a launch.
            if (at == start && p[1] == 0x240 && p.size() > n && p[n] != 0xc0031500) break;
            // Independent one-dimensional stores share a final partial
            // flush and global acquire. Each launch has fresh SH state.
            require(after_sh && !plan.handle && p[1] == 0x240);
            require(p.size() >= 15 && p[10] == 0xc0031500 && p[11] && p[12] == 1 && p[13] == 1 &&
                    p[14] == 0x41, 10);
            const auto tail = p.subspan(15);
            require(!tail.empty(), 15);
            size_t consumed = 15;
            if (dcb_marker(tail)) {
                consumed = marked_flush(15, false);
            } else if (tail[0] == 0xc0036300) {
                require(tail.size() >= 5, 15);
                require(tail.size() >= 10 && tail[5] == 0xc0087600 && tail[6] == 0x240, 20);
                plan.buffer_continuations.push_back(at + 15 + 5 + 10);
            } else buffer_flush(15);
            order_pair();
            require(plan.dispatches.size() < gpu::max_submission_resources, 10);
            plan.dispatches.push_back(at + 10);
            at += consumed;
            continue;
        }
        case 0xc0033500: case 0xc0042700: {
            awaiting_draw = false;
            require(plan.draws.size() < max_draws);
            // The offset-only pass precedes capture of indirect index state.
            // The executable plan always validates the resolved interval.
            if (!pending_type) {
                const auto draw = index.decode(p.first(n), at);
                require(!draw.predicated && !draw.initiator && !(index.type & 0xc0));
            }
            // Both indexed forms place the count immediately before the
            // initiator. Its expanded cost is known even with unresolved UC.
            const auto count = p[n-2];
            require(count && index.instances && count <= indices_left / index.instances);
            indices_left -= size_t(count) * index.instances;
            if (plan.handle) {
                plan.draws.push_back(at);
                break;
            }
            order_pair();
            require(at && plan.draws.size() < max_draws);
            const auto q = p.subspan(n);
            if (dcb_marker(q)) {
                const size_t push = 2 + ((q.front() >> 16) & 0x3fff);
                constexpr std::array<uint32_t, 6> events{
                    0xc0004600, 0x407, 0xc0004600, 0x410, 0xc0004600, 0x2e};
                constexpr std::array<uint32_t, 3> pop{0xc0017904, 0x342, 0xc2000000};
                const auto scratch = push + events.size();
                const auto end = scratch + write_barrier_words;
                require(q.size() >= end + pop.size() && !(q[push-1] >> 24) &&
                        std::ranges::equal(q.subspan(push, events.size()), events) &&
                        std::ranges::equal(q.subspan(end, pop.size()), pop), n);
                const auto pos = at + n + scratch;
                const auto address = chain ? chain->address(pos, write_barrier_words) : base + pos * 4;
                const auto label = indexed_write_label(q.subspan(scratch), address);
                require(label, n + scratch);
                plan.draws.push_back(at);
                ++plan.pre_wait_count;
                for (size_t i = 0; i < events.size(); i += 2)
                    plan.effects.push_back({SyncStep::event, at+n+push+i, 2, 0, events[i+1]});
                plan.effects.insert(plan.effects.end(), {
                    {SyncStep::nop, pos, 10},
                    {SyncStep::write_data, pos+10, 5, label, 0, UINT32_MAX},
                    {SyncStep::release, pos+15, 8, label, 1, UINT32_MAX},
                    {SyncStep::wait, pos+23, 14, label, 1, UINT32_MAX},
                    {SyncStep::acquire, pos+37, 8, 0, 0x9000},
                    {SyncStep::acquire, pos+45, 8, 0, q[end-1]}});
                ++plan.sync.releases;
                ++plan.sync.waits;
                plan.sync.acquires += 2;
                at += n + end + pop.size();
                continue;
            }
            if (!q.empty() && (q.front() & 0xc000ffffu) == 0xc0007600) {
                const size_t length = 2 + ((q.front() >> 16) & 0x3fff);
                require(length <= q.size() && scoped_graphics_user_write(q.first(length)), n);
                awaiting_draw = true;
            } else if (!q.empty() && (q.front() == 0xc0039f00 || q.front() == 0xc0004600)) {
                const bool restore = q.front() == 0xc0039f00;
                if (restore) table(n, 0xc0039f00);
                const size_t end = n + (restore ? 5 : 0);
                // A complete indirect graphics rebind can begin a new run.
                // Consume the tables normally, including UC index-type checks.
                if (restore && p.size() > end + 10 && p[end] == 0xc0036300 &&
                    p[end+5] == 0xc0036400) {
                    table(end, 0xc0036300);
                    table(end+5, 0xc0036400);
                    size_t user = end + 10;
                    // Direct index state can override the UC table before
                    // the user bank. The main scan applies and validates
                    // both updates in order, including the draw budget.
                    if (p[user] == 0xc0017a00) {
                        require(p.size() - user > 5 && p[user+1] == 0x20000243 &&
                                p[user+3] == 0xc0002f00, user);
                        user += 5;
                    }
                    const auto bank = p.subspan(user);
                    const size_t len = 2 + ((bank.front() >> 16) & 0x3fff);
                    require(len <= bank.size() && scoped_graphics_user_write(bank.first(len)), user);
                    rebind = at + user + len;
                    if (bank.size() > len && bank[len] == 0xc0039f00) {
                        table(user + len, 0xc0039f00);
                        rebind += 5;
                    }
                }
                // A restored pass may hand off to display between two
                // timestamp releases. Preserve both for the sync decoder.
                else if (restore && p.size() > end && p[end] == 0xc0064900) {
                    for (auto pos : {end, end + 12})
                        require(p.size() >= pos + 8 && p[pos] == 0xc0064900 &&
                                p[pos+2] == 0x60000000 && (p[pos+3] || p[pos+4]), pos);
                    require(p[end+8] == 0xc0021018, end+8);
                    expected_wait = at + end + 8;
                    barrier(end + 20);
                } else {
                    barrier(end);
                }
            } else {
                // Only an uninterrupted narrow pair uses the dedicated
                // feedback proof. A restored or rebound pair must fold all
                // user writes and verify the effective binding at launch.
                table(n, 0xc0036300);
                const auto bank = bound_compute_bank(q);
                require(bank != 0, n + 5);
                const auto events = n + 5 + bank;
                const auto b = barrier(events);
                require(b.matches(bank), events + b.end);
                const auto launch = at + events + b.grid;
                const bool first = plan.draws.empty() && plan.dispatches.empty();
                const bool resumed = b.restore != b.scratch || b.end != b.grid;
                if (first && !resumed && q[5] == 0xc00e7600) {
                    plan.offscreen_draw = at;
                    plan.offscreen_dispatch = launch;
                } else {
                    require(delayed == SIZE_MAX);
                    plan.draws.push_back(at);
                    ++plan.pre_wait_count;
                    delayed = launch;
                    // Like the feedback pair, a lone resumed pair can end
                    // at the grid. Longer runs still need a final release.
                    terminal_pair = first && resumed && launch + 5 == words.size();
                }
                at += events; // Leave all sync effects to the shared decoder.
                continue;
            }
            plan.draws.push_back(at);
            ++plan.pre_wait_count;
            break;
        }
        case 0xc0031500:
            if (at == delayed) {
                order_pair();
                require(!plan.handle && p[1] && p[2] && p[3] && p[4] == 0x41 &&
                        plan.dispatches.size() < gpu::max_submission_resources);
                plan.dispatches.push_back(at);
                delayed = SIZE_MAX;
                break;
            }
            require(at == plan.offscreen_dispatch && plan.offscreen_draw && !plan.handle &&
                    feedback_grid(p[1], p[2], p[3]) && p[4] == 0x41);
            break;
        case 0xc00c7600: {
            // A fresh compute user bank, direct grid, partial flush and
            // global acquire. Leave both sync packets for the usual decoder.
            require(!plan.handle && p[1] == 0x240);
            // A queue can restore its user bank without launching work.
            if (p.size() == n || p[n] != 0xc0031500) break;
            require(p.size() >= 19 && p[15] && p[16] && p[17] && p[18] == 0x41, 14);
            order_pair();
            require(plan.dispatches.size() < gpu::max_submission_resources, 14);
            awaiting_flush = true;
            plan.dispatches.push_back(at + 14);
            at += 19;
            continue;
        }
        case 0xc0022000: {
            require(p.size() >= 12);
            if (plan.handle) {
                require(plan.draws.size() > plan.pre_wait_count);
            } else {
                // Independent calls can follow work in groups. A complete
                // barrier must close the group before any further work.
                require(!plan.dispatches.empty() || !plan.draws.empty());
                independent_only = true;
                if (p.size() == 12 || p[12] != 0xc0022000) barrier(12);
            }
            const auto jump = decode("invalid_scoped_jump", [&] { return scoped_predicated_jump(p.first(12)); });
            const auto predicate = jump.predicate;
            predicates.insert(predicate);
            if (!preliminary) {
                // The journal treats these eight predicate bytes as immutable.
                if (inventory)
                    require(inventory->operands().contains({predicate,8,IndexedOperand::Source::mapping}));
                const auto it = std::ranges::find(memory, predicate, &gpu::Snapshot::address);
                require(it != memory.end() && it->data.size() == 8 &&
                        std::ranges::all_of(it->data, [](auto b) { return b == 0; }));
            }
            at += 12;
            continue;
        }
        case 0xc004105c:
            if (!plan.handle && !chain && post_draw_flush != SIZE_MAX && at == post_draw_flush + 8) {
                const auto& stamp = plan.effects.back();
                require(stamp.kind == SyncStep::release && stamp.offset == post_draw_flush &&
                        stamp.timestamp && stamp.address && stamp.address < (1ull << 48) &&
                        predicates.empty() && p[1] && p[2] < gpu::video_slot_count && p[3] == 1);
                unwaited_flip = at;
                suffix = plan.effects.size();
                flipped = true;
                break;
            }
            require(plan.handle && plan.draws.size() > plan.pre_wait_count && p[1] == plan.handle && p[2] == plan.index && p[3] == 1);
            plan.argument = p[4] | (uint64_t(p[5]) << 32);
            flipped = true;
            break;
        default: require(false);
        }
        at += n;
    }
    require(!awaiting_flush && !awaiting_draw && rebind == SIZE_MAX && delayed == SIZE_MAX);
    if (plan.offscreen_draw && !plan.dispatches.empty())
        throw gpu::Error{"unsupported_scoped_indexed_submission",
                         std::max(plan.offscreen_draw, plan.dispatches.front())};
    if (independent_only) require(!plan.draws.empty());
    if (unwaited_flip != SIZE_MAX) {
        require(plan.sync.interrupt);
        if (inspect) inspect({words[unwaited_flip+1],words[unwaited_flip+2],unwaited_flip,
                              plan.draws,plan.dispatches,std::span(plan.effects).subspan(suffix-1)});
        throw gpu::Error{"unverified_indexed_display_dispatch",plan.dispatches.back()};
    }
    if (plan.handle) require(flipped && plan.sync.interrupt);
    else if (!plan.draws.empty() && !terminal_pair) {
        require(!plan.effects.empty());
        const auto& last = plan.effects.back();
        require(last.kind == SyncStep::release && last.address && !last.timestamp &&
                last.mask == UINT64_MAX && last.offset + last.length == words.size());
    } else require(plan.offscreen_draw || !plan.dispatches.empty());
    // Both 64-bit releases and 32-bit scratch stores can alias a predicate.
    for (const auto& step : plan.effects)
        if (step.kind == SyncStep::release && predicates.contains(step.address & ~uint64_t{7}))
            throw gpu::Error{"unsupported_scoped_indexed_submission", step.offset};
    return plan;
}

inline ScopedIndexedPlan scan_indexed(const gpu::SubmissionCapture& capture, bool preliminary,
                                      const IndexedLiveInventory* inventory = nullptr,
                                      const IndexedCommandChain* chain = nullptr,
                                      const InspectIndexedFlip& inspect = {}) {
    if (inventory) chain = inventory->chain();
    if (chain) chain->validate_inputs(capture);
    if (inventory && (preliminary || &inventory->diagnostic() != &capture))
        throw gpu::Error{"invalid_indexed_inventory",0};
    // Submission validation reports resource or sequence offsets, not packets.
    gpu::validate_submission(capture);
    try {
        return scan_indexed_packets(capture, preliminary, inventory, chain, inspect);
    } catch (gpu::Error& e) {
        const auto& words = capture.commands.words;
        if (!e.stage) e.at_word("packet", words);
        else if (!e.operation && e.offset < words.size()) e.operation = words[e.offset];
        throw;
    }
}

} // namespace scoped_detail

// Determine which inputs must be evaluated in order. This preliminary
// scan returns no executable plan: predicate bytes are still unavailable.
inline std::pair<size_t,size_t> scoped_feedback_offsets(const gpu::SubmissionCapture& capture,
                                                        bool* independent = nullptr) {
    const auto p = scoped_detail::scan_indexed(capture, true);
    // Zero feedback offsets alone cannot distinguish display draws.
    if (independent) *independent = !p.handle && !p.draws.empty();
    return {p.offscreen_draw, p.offscreen_dispatch};
}

inline ScopedIndexedPlan plan_scoped_indexed(const gpu::SubmissionCapture& capture) {
    return scoped_detail::scan_indexed(capture, false);
}

// Always pair the immutable views with their own command stream. The
// caller still owns freshness checks before execution and publication.
inline ScopedIndexedPlan plan_scoped_indexed(const IndexedLiveInventory& inventory) {
    return scoped_detail::scan_indexed(inventory.diagnostic(), false, &inventory);
}

// Merge work and synchronization by packet offset, including batches
// without a flip. Callbacks stage private results. Only the caller commits.
namespace scoped_detail {
template<bool Mixed>
inline void stage_runs(const ScopedIndexedPlan& plan, ScopedWriteSet& writes,
                       auto& clock_ticks, auto& execute, auto& prefix, auto& render) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("invalid_scoped_operation_order");
    };
    auto draws = std::span(plan.draws);
    const auto wait = plan.render_wait;
    constexpr size_t wait_words = 4;
    if constexpr (Mixed) {
        require(plan.handle && !plan.offscreen_draw && !plan.offscreen_dispatch &&
                plan.pre_wait_count && plan.pre_wait_count < draws.size() &&
                wait <= gpu::max_submission_words - wait_words);
        require(std::ranges::all_of(draws.first(plan.pre_wait_count), [=](auto at) { return at < wait; }) &&
                std::ranges::all_of(draws.subspan(plan.pre_wait_count), [=](auto at) { return at >= wait + wait_words; }) &&
                std::ranges::all_of(plan.dispatches, [=](auto at) { return at < wait; }));
    } else {
        require(!plan.handle || !plan.pre_wait_count);
    }
    size_t next = 0, nop = SIZE_MAX;
    auto effects = std::span(plan.effects);
    auto before = [&](size_t offset) {
        while (!effects.empty() && effects.front().offset < offset) {
            const auto& step = effects.front();
            require(step.offset >= next && step.length && step.length <= offset - step.offset);
            next = step.offset + step.length;
            switch (step.kind) {
            case SyncStep::nop: nop = step.offset; break;
            case SyncStep::event: case SyncStep::wait: case SyncStep::acquire:
                // The decoder proves waits against the preceding scratch
                // release. Each callback completes synchronously.
                break;
            case SyncStep::write_data:
            case SyncStep::dma: // Encoded immediate store to the NOP scratch dword.
                writes.stage_scratch(nop, step.address, uint32_t(step.value));
                break;
            case SyncStep::release:
                if (step.mask == UINT32_MAX) {
                    writes.stage_scratch(nop, step.address, uint32_t(step.value));
                } else {
                    require(step.mask == UINT64_MAX);
                    if (step.address) {
                        const uint64_t value = step.timestamp ? clock_ticks() : step.value;
                        writes.stage(step.address, std::bit_cast<std::array<uint8_t, 8>>(value));
                    }
                }
                break;
            default: throw std::runtime_error("unsupported_scoped_operation");
            }
            effects = effects.subspan(1);
        }
        require(next <= offset && (effects.empty() || effects.front().offset != offset));
    };
    auto work = [&](size_t offset) {
        require(offset < gpu::max_submission_words);
        before(offset);
        execute(offset);
        next = offset + 1;
    };
    require(bool(plan.offscreen_draw) == bool(plan.offscreen_dispatch));
    if (plan.offscreen_draw) {
        work(plan.offscreen_draw);
        work(plan.offscreen_dispatch);
    }
    // Only coalesce consecutive draws with no intervening effect or launch.
    // Finish each run before evaluating the next timestamp or dependency.
    auto render_before = [&](size_t limit, auto& draw_run) {
        while (!draws.empty() && draws.front() < limit) {
            before(draws.front());
            const auto end = effects.empty() ? limit : std::min(limit, effects.front().offset);
            size_t count = 0;
            while (count < draws.size() && draws[count] < end) {
                require(draws[count] >= next);
                next = draws[count++] + 1;
            }
            draw_run(draws.first(count));
            draws = draws.subspan(count);
        }
    };
    for (const auto dispatch : plan.dispatches) {
        require(dispatch < gpu::max_submission_words);
        render_before(dispatch, prefix);
        work(dispatch);
    }
    if constexpr (Mixed) {
        // The rendering wait is a packet, distinct from scratch WAIT_REG_MEM.
        // Drain earlier effects, then reserve its entire span before display.
        render_before(wait, prefix);
        before(wait);
        next = wait + wait_words;
        nop = SIZE_MAX; // Scratch authority never crosses the wait.
    }
    render_before(gpu::max_submission_words, render);
    require(draws.empty());
    before(gpu::max_submission_words);
    require(effects.empty());
}

} // namespace scoped_detail

inline void stage_scoped_runs(const ScopedIndexedPlan& plan, ScopedWriteSet& writes,
                              auto&& clock_ticks, auto&& execute, auto&& render) {
    scoped_detail::stage_runs<false>(plan, writes, clock_ticks, execute, render, render);
}

// Only the mixed caller supplies both attachment owners. Both callbacks
// consume ordered spans of packet offsets and share the caller's journal.
inline void stage_scoped_runs(const ScopedIndexedPlan& plan, ScopedWriteSet& writes,
                              auto&& clock_ticks, auto&& execute, auto&& offscreen, auto&& display) try {
    scoped_detail::stage_runs<true>(plan, writes, clock_ticks, execute, offscreen, display);
} catch (...) {
    writes.discard();
    throw;
}

inline void stage_scoped_ordered(const ScopedIndexedPlan& plan, ScopedWriteSet& writes,
                                 auto&& clock_ticks, auto&& execute) {
    stage_scoped_runs(plan, writes, clock_ticks, execute, [&](auto draws) {
        for (auto offset : draws) execute(offset);
    });
}
}
