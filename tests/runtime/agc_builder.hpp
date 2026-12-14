#pragma once
#include "runtime/agc_builder.hpp"
#include "runtime/agc_patch.hpp"

inline void test_agc_builder() {
    using namespace ps5::runtime;
    auto copy = [](uint64_t frame) {
        PlatformCall call{Service::scratch_copy, 1, 2, frame - 0x4b8, 0x4000, frame - 0x468};
        call.callers = PlatformCall::Callers{frame - 0x490, frame, 3, 4};
        return call;
    };
    auto step = [](uint64_t frame, Service service, uint64_t source, uint64_t op) {
        const bool outer = service == Service::acquire && !source;
        const auto rbp = frame + (outer ? 0x80 : 0);
        PlatformCall call{service, 1, 2, frame - (outer ? 8 : service == Service::acquire ? 0x498 : 0x488),
                          service == Service::acquire ? 0x4000 : frame - 0x478, source, op};
        call.callers = PlatformCall::Callers{rbp, rbp + 0x80, 3, 4};
        return call;
    };
    SyncBuilder builder;
    auto exercise = [&](uint64_t frame, bool surface) {
        const auto other = frame ^ 0x1000;
        auto start = copy(frame);
        start.surface_sync = surface;
        if (!builder.accepts(start)) throw std::runtime_error("builder did not reset");
        builder.returned(start);
        if (builder.accepts(copy(other))) throw std::runtime_error("pending builder replaced");
        auto check = [&](Service service, uint64_t source, uint64_t op = 0) {
            auto current = step(frame, service, source, op);
            current.surface_sync = surface;
            auto crossed = step(other, service, source, op);
            crossed.surface_sync = surface;
            auto variant = current;
            variant.surface_sync = !surface;
            auto missing = current;
            missing.callers.reset();
            if (builder.accepts(crossed) || builder.accepts(variant) ||
                builder.accepts(missing) || !builder.accepts(current))
                throw std::runtime_error("wrong synchronization builder");
            builder.returned(current);
        };
        for (auto op : {PatchOp::payload, PatchOp::write, PatchOp::wait, PatchOp::release})
            check(Service::scratch_patch, 0x4000, uint64_t(op));
        check(Service::acquire, 1);
        check(Service::acquire, 0);
        auto replay = step(frame, Service::acquire, 0, 0);
        replay.surface_sync = surface;
        if (builder.accepts(replay))
            throw std::runtime_error("completed builder replayed");
    };
    for (bool surface : {false, true}) {
        exercise(0x8000, surface);
        exercise(0x9000, surface);
    }
}
