#pragma once
#include "runtime/native_startup.hpp"

namespace ps5::runtime {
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
