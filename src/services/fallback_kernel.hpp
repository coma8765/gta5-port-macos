#pragma once

#include "ps5/cpu.hpp"
#include "services/counter.hpp"

#include <string_view>

namespace ps5::services {
// libkernel.prx / libkernel only. NIDs from claimore22/ps5rs 6122a08e,
// data/stubs/by_library/libkernel.txt. Reuse the existing counter identities.
inline constexpr std::array<std::string_view, 4> fallback_kernel_nids{
    "4J2sUJmuHZQ", counter_nid, counter_frequency_nid, "g0VTBxfJyu0"
};

// AnyPS5 7251c7a8 core/libs/prx/libkernel/Time/Time.cpp:366-379,
// System/src/Process.cpp:1061-1083. The serialized runtime has one guest
// CPU, numbered zero. Never query the host processor, PID or wall clock.
class FallbackKernel {
    using Sample = Counter::Time (*)();
    const Sample sample;
    const Counter::Time origin;

public:
    // Construct once per session. An injected time source must be monotonic.
    explicit FallbackKernel(Sample now = nullptr)
        : sample(now ? now : +[]() -> Counter::Time { return Counter::Clock::now(); }),
          origin(sample()) {}

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory&, const cpu::Registers&) const {
        if (nid == counter_frequency_nid) return Counter::frequency();
        if (nid == counter_nid) return Counter(origin).read(sample());
        if (nid == "4J2sUJmuHZQ") {
            const auto now = sample();
            if (now <= origin) return 0;
            const auto ns = uint64_t(now.time_since_epoch().count()) -
                            uint64_t(origin.time_since_epoch().count());
            return ns / 1000;
        }
        if (nid == "g0VTBxfJyu0") return 0;
        throw std::runtime_error("unsupported_fallback_kernel");
    }
};
}
