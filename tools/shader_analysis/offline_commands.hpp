#pragma once
#include <set>
#include <string_view>

#include "gpu/submission.hpp"
#include "../../experiments/live/scoped_context.hpp"

namespace shader_steps {

// Only a complete indexed packet at a packet boundary identifies this queue
// shape. Never infer it from a draw opcode embedded in a payload.
inline size_t indexed_prefix(std::span<const ps5::gpu::Word> words) {
    const auto start = ps5::runtime::live_profile::empty_context_prefix(words);
    if (!start) return 0;
    for (size_t at = start; at < words.size();) {
        const auto header = words[at];
        const size_t length = 2 + ((header >> 16) & 0x3fff);
        if ((header >> 30) != 3 || length > words.size() - at) break;
        if ((header & ~1u) == 0xc0042700 || (header & ~1u) == 0xc0033500) return start;
        at += length;
    }
    return 0;
}

// The reducer stamps events with body-relative offsets. Keep packets in
// that coordinate system too, and convert only at the reporting boundary.
struct OfflineCommands {
    size_t start;
    ps5::gpu::Submission body;
    ps5::gpu::Address address;

    OfflineCommands(const ps5::gpu::WordBuffer& commands, std::span<const ps5::gpu::Snapshot> memory)
        : start(indexed_prefix(commands.words)),
          body{std::span(commands.words).subspan(start), memory},
          address(commands.address + start * sizeof(ps5::gpu::Word)) {}

    // The body reducer checks scratch ownership against the body range.
    // Include the skipped words too. Decoded resources are already disjoint
    // from the full command buffer, but index reads and releases need not be.
    void check_prefix_aliases(std::span<const ps5::gpu::OrderedEvent> events) const {
        using namespace ps5::gpu;
        const auto base = address - start * sizeof(Word);
        auto overlaps = [&](Address at, size_t bytes) {
            return bytes && at < address && (at >= base || base - at < bytes);
        };
        bool scratch = false;
        for (const auto& item : events)
            if (auto sync = std::get_if<SyncEvent>(&item); sync && sync->kind == SyncOp::nop) {
                if (!base) throw Error{"sync_label", start + sync->offset};
                scratch = true;
                break;
            }
        if (!scratch) return;
        for (const auto& item : events) {
            if (auto sync = std::get_if<SyncEvent>(&item)) {
                if (sync->kind == SyncOp::standalone_release && sync->address && overlaps(sync->address, 8))
                    throw Error{"sync_label", start + sync->offset};
            } else {
                const auto& draw = std::get<CommandEvent>(item);
                if (overlaps(draw.operands().address, draw.operands().bytes))
                    throw Error{"sync_label", start + draw.offset};
            }
        }
    }

    auto reduce(ps5::gpu::FramePolicy policy) const {
        using namespace ps5::gpu;
        CommandReducer reducer;
        const auto first = body.words.front();
        if (!start && (first == 0xc0001200 || first == 0xc004105c))
            return reducer.reduce_frame(body, address, FramePolicy::generic).events;
        try {
            auto events = policy == FramePolicy::generic
                ? reducer.reduce_generic_ordered(body, address)
                : reducer.reduce_ordered(body, address, DrawSupport::mixed);
            if (start && policy == FramePolicy::generic) check_prefix_aliases(events);
            return events;
        } catch (Error& error) {
            if (error.stage && std::string_view(error.stage) == "packet") error.offset += start;
            throw;
        }
    }

    // A structurally valid release can invalidate the immutable evidence used
    // for a later draw. Check the full command range (including CX), captured
    // resources and index reads before emitting any associations.
    auto reduce_pixel_draws() const {
        using namespace ps5::gpu;
        if (!start) return reduce(FramePolicy::profiled);
        auto events = reduce(FramePolicy::generic);
        std::set<Address> writes;
        // A standalone release can write up to eight bytes.
        auto overlaps = [&](Address base, size_t bytes) {
            const auto it = writes.lower_bound(base > 7 ? base - 7 : 0);
            return bytes && it != writes.end() && (*it < base || *it - base < bytes);
        };
        size_t checked = 0;
        for (const auto& item : events) {
            if (const auto* sync = std::get_if<SyncEvent>(&item)) {
                if (sync->kind == SyncOp::standalone_release && sync->address)
                    writes.insert(sync->address);
                continue;
            }
            const auto& draw = std::get<CommandEvent>(item);
            if (!draw.is_reduced_draw() || writes.empty()) continue;
            if (checked != writes.size()) {
                if (overlaps(address - start * sizeof(Word), body.words.size_bytes() + start * sizeof(Word)))
                    throw Error{"sync_label", start + draw.offset};
                for (const auto& resource : body.snapshots)
                    if (overlaps(resource.address, resource.data.size()))
                        throw Error{"sync_label", start + draw.offset};
                checked = writes.size();
            }
            if (overlaps(draw.operands().address, draw.operands().bytes))
                throw Error{"sync_label", start + draw.offset};
        }
        return events;
    }
};
}
