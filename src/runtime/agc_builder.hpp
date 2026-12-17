#pragma once
#include "gpu/commands.hpp"
#include "runtime/native_startup.hpp"
#include <algorithm>
#include <stdexcept>

namespace ps5::runtime {
// Preserve the dispatch guard's check order. Report a category only.
inline const char* event_caller_rejection(bool initialized, uint64_t command_buffer,
                                         const PlatformCall& call, const cpu::Registers& args, auto&& word) {
    if (!initialized) return "agc_not_initialized";
    if (args.rdi != command_buffer) return "active_descriptor_mismatch";
    if (args.rdi != call.output) return "registered_descriptor_mismatch";
    if (args.rsi != call.source) return "registered_event_mismatch";
    if (!call.callers) return "missing_caller_profile";
    if (!call.callers->matches(args, word)) return "caller_frame_mismatch";
    return nullptr;
}

inline auto select_update_callback(const MainCall& main, uint64_t ret, uint64_t rsp, auto word) {
    const auto selected = std::ranges::find_if(main.update_calls, [&](const auto& site) {
        if (site.return_pc != ret || (site.service != Service::copy && site.rsp != rsp))
            return false;
        // The two state wrappers use the same stack depth and import.
        return (site.service != Service::cx_copy && site.service != Service::cx_add) ||
               word(site.rsp + 64) == site.length;
    });
    // UC copy and publication have no wrapper discriminator. A shared
    // key needs an explicit phase owner before dispatch, never list order.
    const auto end = main.update_calls.end();
    if (selected != end && (selected->service == Service::uc_copy || selected->service == Service::uc_add) &&
        std::any_of(selected + 1, end, [&](const auto& site) {
            return site.return_pc == ret && site.rsp == rsp && site.service == selected->service;
        })) throw std::runtime_error("ambiguous_uc_callback");
    return selected;
}

// Keep the frame above the sync builder live across its nested callbacks.
// The same inner event helper is also used before the first draw.
inline bool final_tile(uint32_t tile) {
    return tile == gpu::outer_stream_limit - 1;
}

// Only the event and global acquire return through the update frame.
// All inner scratch and range callbacks retain the original callers.
inline bool finish_sync_site(PlatformCall& call, uint64_t bias) {
    if (!bias || bias > UINT64_MAX - 0x262965) return false;
    if (call.service == Service::scratch || call.service == Service::scratch_copy ||
        call.service == Service::scratch_patch || (call.service == Service::acquire && call.source == 1))
        return true;
    if (call.service == Service::event_write) {
        if (call.source != 16 && call.source != 46 && call.source != 44) return false;
    } else if (call.service != Service::acquire || call.source) return false;
    if (!call.callers || call.callers->resume != bias + 0x1cffe ||
        call.callers->parent_resume != bias + 0x2628fb) return false;
    call.callers->parent_resume = bias + 0x262965;
    return true;
}

inline bool outer_sync_frame(uint64_t sp, uint64_t bias, uint64_t dcb, uint64_t owner, auto word,
                             bool after_draw = false, uint32_t tile = 0) {
    const bool last = after_draw && final_tile(tile);
    const uint64_t resume = last ? 0x262965 : 0x2628fb;
    return tile < gpu::outer_stream_limit && sp && sp <= UINT64_MAX - 0x1ef && dcb && owner && bias && bias <= UINT64_MAX - 0x263b32 &&
           word(sp + 0x78) == sp + 0xf8 && word(sp + 0x80) == bias + 0x1cffe &&
           word(sp + 0xc0) == dcb &&
           (after_draw ? word(sp + 0xd8) == dcb && word(sp + 0xe0) == (144ull << 32) &&
                         word(sp + 0xe8) == gpu::outer_first(tile) : word(sp + 0xe8) == dcb) &&
           word(sp + 0xf8) == sp + 0x168 && word(sp + 0x100) == bias + resume &&
           (!last || (uint32_t(word(sp + 0x118)) == gpu::outer_stream_limit &&
                      word(sp + 0x120) == (144ull << 32) &&
                      word(sp + 0x128) == ((uint64_t(gpu::outer_stream_limit) << 32) | gpu::outer_first(tile)))) &&
           word(sp + 0x148) == owner && word(sp + 0x150) == owner &&
           word(sp + 0x168) == sp + 0x1e8 && word(sp + 0x170) == bias + 0x263b32;
}

// The normal flush emits three events. The sampler omits the last one.
// SyncBuilder independently checks the copy, patch and acquire frames.
class PixelSyncOrder {
    unsigned events{};
public:
    bool accepts_target(const PlatformCall& call, uint64_t expected, uint64_t live) const {
        return expected && expected == live && accepts_profile(call, 0x2621f6, true);
    }

    bool accepts_profile(const PlatformCall& call, uint64_t profile, bool sampler) const {
        return profile && call.sync_profile == profile && accepts(call, sampler);
    }

    bool accepts(const PlatformCall& call, bool sampler) const {
        if (call.surface_sync != sampler) return false;
        constexpr uint64_t kinds[]{16, 46, 44};
        if (events < (sampler ? 2u : 3u))
            return call.service == Service::event_write && call.source == kinds[events];
        return call.service == Service::scratch || call.service == Service::scratch_copy ||
               call.service == Service::scratch_patch || call.service == Service::acquire;
    }

    void returned(const PlatformCall& call) {
        if (call.service == Service::event_write) ++events;
        if (call.service == Service::acquire && !call.source) events = 0;
    }
};

// Both sampler wrappers and the two flushes share an outer update frame.
// Keep that frame and the selected surface live through global acquire.
enum class StreamStep { inactive, first, second, flush, compute, target, viewport, sample, surface, acquire, writer, config, primitive };

// The first restore starts at two. A completed context sequence instead
// supplies its retained UC count. Neither operation restarts the list.
inline bool stream_config_call(const PlatformCall& call, uint64_t restore_sp,
                               const RegisterList& active, const RegisterList& published,
                               uint64_t expected_count = 2) {
    return restore_sp >= 0x140 && call.rsp == restore_sp - 0x140 &&
           call.output == 1 && call.source == call.rsp + 0x170 &&
           active.packet && active.packet == published.packet && active.table == published.table &&
           active.capacity == published.capacity && active.count == expected_count && published.count == active.count &&
           !active.drawn && !published.drawn && active.count < active.capacity &&
           active.pending == published.pending && active.pending <= 1 &&
           call.service == (active.pending ? Service::uc_add : Service::uc_copy);
}

struct StreamSync {
    uint64_t profile{};
    bool surface{};
    StreamStep next{};
    explicit operator bool() const { return profile != 0; }
};

// Advance only after the global acquire. Scratch and range callbacks
// remain owned by the current phase, even at a shared return address.
inline constexpr StreamSync stream_sequence(StreamStep step) {
    using enum StreamStep;
    switch (step) {
    case first: return {0x1a371, true, second};
    case second: return {0x1a371, true, flush};
    case flush: return {0x1c8c4, false, compute};
    case target: return {0x2616d2, false, viewport};
    case sample: return {0x2616ed, true, surface};
    case acquire: return {0x26170e, true, inactive};
    default: return {};
    }
}

inline bool stream_sampler_source(uint64_t frame, uint64_t bias, uint64_t dcb, uint64_t owner, auto& word) {
    const auto source = bias + 0x2d7663c;
    return frame >= 0x40 && word(owner + 0x6e8) == source && word(frame + 0x50) == dcb &&
           word(frame + 0x58) == source && word(frame + 0x68) == source &&
           word(frame + 0x98) == source && word(frame + 0xc0) == source &&
           word(frame + 0x70) >> 32 == 6 && word(frame + 0xa0) == (dcb | (6ull << 32));
}

inline bool stream_sampler_link(uint64_t frame, uint64_t bias, auto& word) {
    return word(frame + 0xa8) == frame + 0xd8 && word(frame + 0xb0) == bias + 0x35ca &&
           word(frame + 0xd8) == frame + 0x128 && word(frame + 0xe0) == bias + 0x2616ed;
}

inline bool stream_sync_frame(StreamStep step, uint64_t frame, uint64_t bias,
                              uint64_t dcb, uint64_t owner, auto word) {
    if (frame < 0x30 || frame > UINT64_MAX - 0x218 || !bias || bias > UINT64_MAX - 0x2d76b44 ||
        !dcb || !owner || owner > UINT64_MAX - 0x6ef ||
        word(frame + 0x178) != owner || word(frame + 0x180) != owner ||
        word(frame + 0x198) != frame + 0x218 || word(frame + 0x1a0) != bias + 0x263b32) return false;
    if (step == StreamStep::first || step == StreamStep::second) {
        const bool first = step == StreamStep::first;
        const auto target = bias + (first ? 0x2d75d9c : 0x2d76134);
        return word(owner + (first ? 0x6a0 : 0x6d8)) == target &&
               word(frame + 0xa0) == dcb && word(frame + 0xa8) == target &&
               word(frame + 0xb8) == target && word(frame + 0x110) == target &&
               word(frame + 0x118) == (uint64_t(first ? 1 : 2) << 32) &&
               word(frame + 0x128) == frame + 0x198 &&
               word(frame + 0x130) == bias + (first ? 0x262cad : 0x262cc8);
    }
    if (step != StreamStep::flush && step != StreamStep::target &&
        step != StreamStep::viewport && step != StreamStep::sample && step != StreamStep::surface &&
        step != StreamStep::acquire) return false;
    const auto target = bias + 0x2d766f4;
    if (word(owner + 0x6e0) != target || word(frame + 0x128) != frame + 0x198) return false;
    if (step == StreamStep::flush)
        return word(frame + 0x88) == dcb && word(frame + 0x90) == target + 0xa8 &&
               word(frame + 0x120) == target && word(frame + 0x130) == bias + 0x262cdd;
    if (step == StreamStep::sample)
        return stream_sampler_source(frame, bias, dcb, owner, word) && stream_sampler_link(frame, bias, word) &&
               word(frame + 0x118) == target && word(frame + 0x120) == owner && word(frame + 0x130) == bias + 0x262d09;
    if (step == StreamStep::surface || step == StreamStep::acquire) {
        return word(frame + 0xb8) == frame + 0xd8 && word(frame + 0xc8) == dcb &&
               word(frame + 0xd0) == bias + 0x2d76b44 && word(frame + 0xd8) == frame + 0x128 &&
               word(frame + 0xe0) == bias + 0x26170e && word(frame + 0x118) == target &&
               word(frame + 0x120) == owner && word(frame + 0x130) == bias + 0x262d09;
    }
    if (word(frame + 0xa0) != dcb || word(frame + 0x118) != target ||
        word(frame + 0x120) != owner || word(frame + 0x130) != bias + 0x262d09) return false;
    // The viewport reuses the completed event builder's scratch area.
    if (step == StreamStep::viewport)
        return frame >= 0x60 && word(frame + 0x68) == 320 && word(frame + 0x70) == 180 &&
               word(frame + 0x88) == 320 && !uint32_t(word(frame + 0x90)) &&
               word(frame + 0xd8) == frame + 0x128 && word(frame + 0xe0) == bias + 0x2616d2;
    return word(frame + 0x70) == dcb && word(frame + 0x78) == target + 0x28 &&
           word(frame + 0x90) == target + 0xa8 && word(frame + 0x98) == target + 0x28;
}

// The copy wrapper's parent is the patch and range-acquire frame. The
// global acquire runs in its caller, 0x80 bytes above that builder.
class SyncBuilder {
    uint64_t frame{};
    bool surface{};
public:
    bool accepts(const PlatformCall& call) const {
        if (call.service == Service::scratch_copy)
            return !frame && call.callers && call.callers->parent && call.callers->parent <= UINT64_MAX - 0x80;
        if (call.service != Service::scratch_patch && call.service != Service::acquire)
            return !frame;
        const bool outer = call.service == Service::acquire && !call.source;
        return frame && call.surface_sync == surface && call.callers &&
               call.callers->rbp == frame + (outer ? 0x80 : 0);
    }

    void returned(const PlatformCall& call) {
        if (call.service == Service::scratch_copy) {
            frame = call.callers->parent;
            surface = call.surface_sync;
        }
        if (call.service == Service::acquire && !call.source) frame = 0;
    }
};
}
