#include "cpu/arm_capture_refresh.hpp"
#include "ps5/cpu.hpp"
#include "services/direct_memory.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace ps5;

namespace {
void require(bool value) {
    if (!value) throw std::runtime_error("capture refresh accounting");
}

struct Clock {
    using time_point = std::chrono::nanoseconds;
    static inline time_point time{};
    static time_point now() { return time; }
};

void intervals() {
    using Probe = cpu::CaptureRefreshProbe<Clock>;
    using namespace std::chrono_literals;
    Probe p("1");
    { Probe::Leaf ignored(Probe::read, 3); }
    {
        Probe::Phase phase(Probe::descriptors);
        // No host-thread observer inheritance, even while a phase is active.
        std::thread([] { Probe::Leaf ignored(Probe::read, 100); }).join();
        Clock::time += 11ns;
        {
            Probe::Leaf read(Probe::read, 10);
            Clock::time += 9ns;
            Probe::Leaf nested(Probe::visibility);
            Clock::time += 4ns;
        }
        try {
            Probe::allocate([] { Clock::time += 5ns; throw 1; });
        } catch (int) {}
        { Probe::Leaf check(Probe::ownership); Clock::time += 2ns; }
    }
    Clock::time += 800ns;
    {
        Probe::Phase phase(Probe::draws);
        { Probe off("true"); Probe::Leaf ignored(Probe::read, 60); }
        { Probe::Leaf check(Probe::visibility); Clock::time += 7ns; }
    }
    require(p.mask == 20 && p.scope_ns == 38 && p.requested == 10);
    require(p.costs[Probe::read].ns == 13 && p.costs[Probe::storage].ns == 5);
    require(p.costs[Probe::visibility].calls == 1 && p.costs[Probe::visibility].ns == 7);
    require(p.costs[Probe::ownership].ns == 2);
}

void engine_hooks() {
    using Probe = cpu::CaptureRefresh;
    auto engine = cpu::unicorn();
    services::DirectMemory direct;
    constexpr uint64_t page = 16384, base = page * 16;
    engine->map(base, page, 6);
    engine->protect_gpu_readonly(base, page);
    const std::array<uint8_t, 4> value{4, 9, 2, 7};
    engine->write(base, value);
    for (const char* mode : std::array<const char*, 5>{nullptr, "0", "01", "counts", "1"}) {
        Probe probe(mode);
        const bool timed = mode && std::string_view(mode) == "1";
        const bool on = timed || (mode && std::string_view(mode) == "counts");
        {
            Probe::Phase phase(Probe::geometry);
            require(engine->gpu_readable(base, 4) && !engine->gpu_writable(base, 4));
            require(!direct.gpu_contains(base, 4));
            auto data = PS5_CAPTURE_STORAGE(std::vector<uint8_t>(2));
            PS5_CAPTURE_STORAGE(data.resize(4));
            require(engine->memory().read(base, data) == cpu::CopyResult::ok);
            require(std::equal(data.begin(), data.end(), value.begin(), value.end()));
            require(engine->memory().read(base + page, data) != cpu::CopyResult::ok);
        }
        require(probe.enabled == on && probe.timed == timed && probe.mask == unsigned(on));
        require(probe.costs[Probe::read].calls == 2u * on && probe.requested == 8u * on);
        require(probe.costs[Probe::visibility].calls == 2u * on);
        require(probe.costs[Probe::ownership].calls == unsigned(on));
        require(probe.costs[Probe::storage].calls == 2u * on);
        uint64_t measured{};
        for (const auto& cost : probe.costs) measured += cost.ns;
        require(measured <= probe.scope_ns && (timed || !probe.scope_ns));
    }
}
}

int main() {
    intervals();
    engine_hooks();
}
