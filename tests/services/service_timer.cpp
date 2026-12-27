#include "service_timer.hpp"
#include <thread>

namespace {
thread_local uint64_t cpu_ns = 0;
using Timer = ps5::runtime::live_profile::BasicServiceTimer<[] { return cpu_ns; }>;
}

int main() {
    const std::string id = "fixture";
    uint64_t completed = 0, flip = 0, worker_ns = 0;
    // Independent cumulative CPU snapshots at boundaries, regardless of timer depth.
    auto boundary = [&] {
        std::printf("%llu %llu %llu\n", ++flip, cpu_ns, worker_ns);
    };
    auto attempt = [&](uint64_t ns, bool done = true) {
        Timer timer(id, "test", completed, flip);
        cpu_ns += ns;
        if (done) ++completed;
    };

    attempt(100); // startup
    boundary();
    {
        Timer outer(id, "test", completed, flip);
        cpu_ns += 2;
        attempt(7);
        cpu_ns += 3;
        ++completed;
    }
    boundary();
    attempt(11, false);
    attempt(13);
    boundary();
    {
        Timer crossing(id, "test", completed, flip);
        cpu_ns += 17;
        boundary();
        cpu_ns += 19;
        ++completed;
    }
    attempt(23);
    boundary();
    attempt(29);
    std::thread worker([&] {
        cpu_ns += 31;
        worker_ns = cpu_ns;
    });
    worker.join();
    boundary();
    attempt(37, false);
    cpu_ns += 41; // host callback continuation outside dispatch
    ++completed;
    boundary();
    attempt(43);
    cpu_ns += 47; // parked graphics resume has a separate diagnostic
    std::fprintf(stderr, "REWIND_NS %llu 47\n", flip);
    boundary();
    attempt(101); // unfinished tail
}
