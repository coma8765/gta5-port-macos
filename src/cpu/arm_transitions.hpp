#pragma once

#include <cstdint>
#include <cstdio>
#include <mach/mach_time.h>

namespace ps5::cpu::arm_native {
// One serialized executor. Keep fused bank operations intact and charge
// them once. Only reference uses nanoseconds, all other samples are ticks.
struct Transitions {
    enum Phase { checked, empty, retry_checked, retry_empty, flags, vector,
                 registers, mixed, controls, reference, reentry, miss, count };
    struct Cost { uint64_t calls{}, elapsed{}; };
    Cost costs[2][count]{};
    bool enabled{}, service{}, returning{}, return_service{};

    void resume() {
        returning = true;
        return_service = service;
    }

    void add(Phase phase, uint64_t elapsed) {
        auto& cost = costs[service][phase];
        ++cost.calls;
        cost.elapsed += elapsed;
    }

    template<class Clock = decltype(&mach_absolute_time)>
    uint64_t start(Clock clock = mach_absolute_time) const {
        return enabled ? clock() : 0;
    }
    template<class Clock = decltype(&mach_absolute_time)>
    void finish(Phase phase, uint64_t start, Clock clock = mach_absolute_time) {
        if (enabled) add(phase, clock() - start);
    }

    void report(uint64_t frame, uint64_t (*to_ns)(uint64_t)) {
        constexpr const char* names[]{"checked", "empty", "retry_checked", "retry_empty",
                                      "flags", "vector", "registers", "mixed", "controls",
                                      "reference", "reentry", "miss"};
        static_assert(sizeof(names) / sizeof(*names) == count);
        for (unsigned site = 0; site < 2; ++site) {
            for (unsigned phase = 0; phase < count; ++phase) {
                auto& c = costs[site][phase];
                std::fprintf(stderr, "ARM_TRANSITION %llu %s %s %llu %llu\n", frame,
                             site ? "service" : "other", names[phase], c.calls,
                             phase == reference ? c.elapsed : to_ns(c.elapsed));
                c = {};
            }
        }
    }
};
}
