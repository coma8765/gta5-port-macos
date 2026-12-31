#include "service_timer.hpp"
#include "callback_profile.hpp"
#include <thread>

namespace {
thread_local uint64_t cpu_ns = 0, clock_reads = 0;
using Timer = ps5::runtime::live_profile::BasicServiceTimer<[] { ++clock_reads; return cpu_ns; }>;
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
    using namespace ps5::runtime::live_profile;
    using Step = CallbackProfile::Step<Timer>;
    uint64_t retired{};
    auto profile = CallbackProfile::open(retired, false);
    auto* p = profile.get();
    {
        Timer service(id, "test", completed, flip);
        Step entry(p, 1, Family::qsort);
        cpu_ns += 37;
        entry.finish(false, CallbackProfile::Route::unverified_key);
    }
    if (p) {
        p->observe_handoffs(10);
        p->dispatch(0, std::chrono::nanoseconds(3), 11); // unrelated quantum
        p->dispatch(1, std::chrono::nanoseconds(17), 12);
    }
    Step continuation(p, 1, Family::qsort, true);
    cpu_ns += 41; // host callback continuation outside dispatch
    continuation.finish(true);
    ++completed;
    boundary();
    attempt(43);
    cpu_ns += 47; // parked graphics resume has a separate diagnostic
    std::fprintf(stderr, "REWIND_NS %llu 47\n", flip);
    boundary();
    attempt(101); // unfinished tail

    if (!p) return !Timer::active() && clock_reads != 0;
    using namespace std::chrono_literals;
    // A retry does not create another once request. Two independent slots
    // then run the same family, one nested inside a notification.
    p->observe_handoffs(0);
    Step(p, 0, Family::once).park();
    Step(p, 0, Family::once).finish(true);
    Step(p, 0, Family::notification).finish(false);
    p->dispatch(0, 5ns);
    Step(p, 0, Family::bsearch).finish(false);
    Step(p, 1, Family::bsearch).finish(false);
    p->dispatch(0, 7ns);
    p->dispatch(1, 11ns);
    p->dispatch(0, 13ns); // budget slice, same invocation
    Step(p, 1, Family::bsearch, true).finish(true);
    Step(p, 0, Family::bsearch, true).finish(false);
    ++retired;
    p->dispatch(0, 19ns);
    Step(p, 0, Family::bsearch, true).finish(true);
    p->dispatch(0, 23ns);
    Step(p, 0, Family::notification, true).finish(true);
    Step(p, 0, Family::notification, true).finish(true); // duplicate
    Step(p, 0, Family::growth).finish(false);
    p->dispatch(0, 29ns);
    Step(p, 1, Family::json).finish(false); // never dispatched
    p->cancel();
    Step(p, 0, Family::finalize).finish(false);
    p->dispatch(0, 31ns); // dropped return at end of pass
}
