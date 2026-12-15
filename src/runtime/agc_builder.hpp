#pragma once
#include "gpu/commands.hpp"
#include "runtime/native_startup.hpp"

namespace ps5::runtime {
// Keep the frame above the sync builder live across its nested callbacks.
// The same inner event helper is also used before the first draw.
inline bool outer_sync_frame(uint64_t sp, uint64_t bias, uint64_t dcb, uint64_t owner, auto word, bool after_draw = false, uint32_t tile = 0) {
    return tile < gpu::outer_stream_limit && sp && sp <= UINT64_MAX - 0x1ef && dcb && owner && bias && bias <= UINT64_MAX - 0x263b32 &&
           word(sp + 0x78) == sp + 0xf8 && word(sp + 0x80) == bias + 0x1cffe &&
           word(sp + 0xc0) == dcb &&
           (after_draw ? word(sp + 0xd8) == dcb && word(sp + 0xe0) == (144ull << 32) &&
                         word(sp + 0xe8) == gpu::outer_first(tile) : word(sp + 0xe8) == dcb) &&
           word(sp + 0xf8) == sp + 0x168 && word(sp + 0x100) == bias + 0x2628fb &&
           word(sp + 0x148) == owner && word(sp + 0x150) == owner &&
           word(sp + 0x168) == sp + 0x1e8 && word(sp + 0x170) == bias + 0x263b32;
}

// The normal flush emits three events. The sampler omits the last one.
// SyncBuilder independently checks the copy, patch and acquire frames.
class PixelSyncOrder {
    unsigned events{};
public:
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
