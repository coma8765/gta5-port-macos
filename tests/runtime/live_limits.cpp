#include "live.hpp"
#include "scoped_live.hpp"
#include "scoped_frame_timing.hpp"
#include "window.hpp"
#include "gpu_launch.hpp"
#include "fex_defaults.hpp"
#include "profile.hpp"
#include "progression.hpp"
#include "macos/pad_channel.hpp"
#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>

using namespace ps5::runtime;

void scoped_failure_report() {
    // Observe only bytes explicitly flushed before normal process cleanup.
    struct Capture : std::stringbuf {
        std::string published;
        const std::ios::fmtflags flags = std::cout.flags();
        std::streambuf* previous = std::cout.rdbuf(this);
        ~Capture() override {
            std::cout.rdbuf(previous);
            std::cout.flags(flags);
        }
        int sync() override {
            published = str();
            return 0;
        }
    } output;
    live_profile::Checkpoints options;
    options.seconds = 0; // Rejected before opening content or creating an engine.
    const std::atomic_bool interrupted{false};
    const int status = live_profile::run_live_session("missing-source", interrupted, options, Backend::unicorn, nullptr);
    if (status != 1 || !output.published.ends_with("}\n") ||
        output.published.find(R"("executed":false,"reason":"invalid_scoped_seconds")") == std::string::npos)
        throw std::logic_error("scoped failure report was not flushed intact");
}

void clockless_launch_limits() {
    using namespace std::chrono_literals;
    std::stop_source source;
    Limits ready;
    ready.timeout = 8s;
    ready.max_dispatches = 1;
    ready.cancel = source.get_token();
    ready.dynamic_agc = ready.upload_slices = ready.preserve_join_time = true;
    ready.continue_submission = [](const Result&, ps5::cpu::Engine&, std::stop_token) {
        return SubmissionDisposition::resume;
    };
    for (auto mode : live_profile::ordered_modes)
        if (clockless_live_launch("all", mode, ready, true) != (mode == LiveMode::launch))
            throw std::logic_error("wrong clockless launch mode");
    for (auto option : {"", "0", "1", "ALL", "all ", "true"})
        if (clockless_live_launch(option, LiveMode::launch, ready, true))
            throw std::logic_error("removed startup deadline without explicit all");
    if (clockless_live_launch("all", LiveMode::launch, ready, false))
        throw std::logic_error("removed startup deadline without active ARM execution");

    auto reject = [](const Limits& limits) {
        if (clockless_live_launch("all", LiveMode::launch, limits, true))
            throw std::logic_error("accepted incomplete clockless launch limits");
    };
    for (auto flag : {&Limits::dynamic_agc, &Limits::upload_slices, &Limits::preserve_join_time}) {
        auto off = ready;
        off.*flag = false;
        reject(off);
    }
    for (auto timeout : {7999ms, 8001ms}) {
        auto off = ready;
        off.timeout = timeout;
        reject(off);
    }
    auto off = ready;
    off.max_dispatches = 0;
    reject(off);
    off = ready;
    off.continue_submission = {};
    reject(off);
    off = ready;
    off.cancel = {};
    reject(off);
    source.request_stop();
    reject(ready);
}

void stepped_frame_limits() {
    using namespace std::chrono_literals;
    constexpr FrameCpuSlice regular{65536, 8s};
    constexpr ps5::gpu::Word transition = 1803;
    for (auto sequence : {transition - 1, transition, transition + 1}) {
        const auto ordinary = frame_cpu_slice(regular, {}, sequence);
        const auto configured = frame_cpu_slice(regular, transition, sequence);
        if (ordinary.dispatches != regular.dispatches || ordinary.timeout != regular.timeout ||
            configured.dispatches != (sequence == transition ? 2'000'000u : regular.dispatches) ||
            configured.timeout != (sequence == transition ? 120s : regular.timeout))
            throw std::logic_error("extended slice applied outside the selected submission");
    }
}

void upload_slices() {
    using namespace std::chrono_literals;
    using Clock = UploadSlices::Clock;
    const auto start = Clock::now();
    auto deadline = start + 5s;
    unsigned end = 10;
    UploadSlices slices{10, 5s};
    std::stop_source stop;
    stop.request_stop();
    slices.released(1, 8, stop.get_token(), end, deadline, start + 1s);
    slices.released(1, 8, {}, end, deadline, start + 5s);
    slices.released(2, 8, {}, end, deadline, start + 1s);
    slices.released(1, 11, {}, end, deadline, start + 1s);
    if (slices.count != 1 || end != 10 || deadline != start + 5s)
        throw std::logic_error("renewed cancelled, expired or skipped release");

    // The second release is one dispatch short of half a slice. Only a
    // finite slice may renew early on elapsed time, and only before expiry.
    for (auto lag : {1s, 4s, 5s, 8s, 20s}) {
        UploadSlices unlimited{100, 8s};
        unlimited.live_progression = unlimited.preserve_join_time = true;
        auto timed = unlimited;
        auto until = Clock::time_point::max(), finite = start + 8s;
        unsigned limit = 100, bound = 100;
        unlimited.released(1, 1, {}, limit, until, start);
        timed.released(1, 1, {}, bound, finite, start);
        unlimited.released(2, 50, {}, limit, until, start + lag);
        timed.released(2, 50, {}, bound, finite, start + lag);
        const bool renew = lag >= 4s && lag < 8s;
        if (timed.count != (renew ? 3u : 2u) || timed.releases != (lag < 8s ? 2u : 1u) ||
            bound != (renew ? 150u : 101u) || finite != (renew ? start + lag + 8s : start + 8s))
            throw std::logic_error("wrong finite upload renewal threshold");
        if (unlimited.count != 2 || unlimited.releases != 2 || limit != 101 || until != Clock::time_point::max())
            throw std::logic_error("wall time affected clockless release");
        unlimited.joined(1, 51, {}, limit, until, start + lag);
        if (unlimited.count != 3 || limit != 151 || until != Clock::time_point::max())
            throw std::logic_error("clockless join missed dispatch threshold");
    }

    {
        auto until = Clock::time_point::max();
        unsigned limit = 100;
        UploadSlices progression{100, 5s};
        progression.live_progression = true;
        progression.preserve_join_time = true;
        for (unsigned i = 1; i <= 3; ++i) progression.released(i, i, {}, limit, until);
        for (unsigned i = 1; i < 16; ++i) progression.joined(i, i + 3, {}, limit, until);
        progression.joined(16, 51, stop.get_token(), limit, until);
        if (progression.count != 2 || limit != 101 || until != Clock::time_point::max())
            throw std::logic_error("clockless upload changed deadline or accepted cancelled join");
        progression.joined(16, 51, {}, limit, until);
        if (progression.count != 3 || limit != 151 || until != Clock::time_point::max())
            throw std::logic_error("clockless join lost dispatch renewal or restored a deadline");
        auto tighter = start + 3s;
        progression.state_cleared(52, {}, limit, tighter, start + 2s);
        if (progression.count != 3 || limit != 151 || tighter != start + 3s)
            throw std::logic_error("clockless clear bypassed a tighter deadline");
        progression.state_cleared(52, {}, limit, until);
        if (progression.count != 4 || limit != 152 || until != Clock::time_point::max())
            throw std::logic_error("clockless clear lost dispatch renewal or overflowed the deadline");
    }

    {
        auto until = start + 8s;
        unsigned limit = 100;
        UploadSlices progression{100, 8s};
        progression.released(1, 3, {}, limit, until, start + 1s);
        if (progression.count != 1 || limit != 100 || until != start + 8s)
            throw std::logic_error("accepted the live upload allowance without progression");
        progression.live_progression = true;
        progression.released(1, 3, {}, limit, until, start + 1s);
        if (progression.count != 2 || limit != 103 || until != start + 9s)
            throw std::logic_error("shortened the verified live progression upload slice");
        progression.timeout = 8001ms;
        progression.released(2, 103, {}, limit, until, start + 7s);
        if (progression.count != 2 || limit != 103 || until != start + 9s)
            throw std::logic_error("accepted an oversized progression slice");
    }

    for (unsigned i = 1; i < UploadSlices::cap; ++i) {
        const auto now = start + i * 1s;
        slices.released(i, 8 * i, {}, end, deadline, now);
        slices.released(i, 8 * i + 1, {}, end, deadline, now + 1ms);
        slices.released(i + 1, 8 * i, {}, end, deadline, now + 1ms);
        if (slices.count != i + 1 || end != 8 * i + 10 || deadline != now + 5s)
            throw std::logic_error("incorrect or duplicate slice");
    }
    {
        UploadSlices staged{10, 5s};
        auto until = start + 5s;
        unsigned limit = 10;
        staged.joined(1, 2, {}, limit, until, start + 1s);
        staged.released(1, 3, {}, limit, until, start + 1s);
        staged.released(2, 4, {}, limit, until, start + 2s);
        staged.released(2, 9, {}, limit, until, start + 4s);
        staged.joined(1, 9, stop.get_token(), limit, until, start + 4s);
        staged.joined(1, 9, {}, limit, until, start + 6s);
        if (staged.count != 2 || limit != 13 || until != start + 6s)
            throw std::logic_error("spent a deferred renewal too early");
        staged.joined(1, 6, {}, limit, until, start + 4s);
        staged.joined(2, 15, {}, limit, until, start + 8s);
        if (staged.count != 3 || limit != 16 || until != start + 9s)
            throw std::logic_error("join exceeded verified upload allowance");
    }
    {
        UploadSlices state{100, 5s};
        auto until = start + 5s;
        unsigned limit = 100;
        for (unsigned i = 1; i <= 3; ++i)
            state.released(i, i, {}, limit, until, start + 1s);
        for (unsigned i = 1; i < 16; ++i)
            state.joined(i, i + 3, {}, limit, until, start + 2s);
        state.state_cleared(19, {}, limit, until, start + 2s);
        state.joined(16, 20, {}, limit, until, start + 2s);
        state.state_cleared(20, {}, limit, until, start + 2s);
        state.state_cleared(21, stop.get_token(), limit, until, start + 2s);
        state.state_cleared(21, {}, limit, until, start + 6s);
        state.state_cleared(102, {}, limit, until, start + 2s);
        if (state.count != 2 || limit != 101 || until != start + 6s)
            throw std::logic_error("early or interrupted state renewal");
        state.state_cleared(21, {}, limit, until, start + 2s);
        state.state_cleared(80, {}, limit, until, start + 5s);
        if (state.count != 3 || limit != 121 || until != start + 7s)
            throw std::logic_error("missing or repeated state renewal");
    }
    for (unsigned credits : {1u, UploadSlices::cap}) {
        UploadSlices state{100, 5s};
        auto until = start + 5s;
        unsigned limit = 100;
        for (unsigned i = 1; i <= credits; ++i)
            state.released(i, i, {}, limit, until, start + 1s);
        for (unsigned i = 1; i <= 16; ++i) {
            const auto tick = credits > 1 && i > 10 ? 1 + (i - 10) * 50 : i + credits;
            state.joined(i, tick, {}, limit, until, start + 2s);
        }
        const auto previous = state;
        state.state_cleared(state.last_tick + 1, {}, limit, until, start + 3s);
        if (previous.joins != 16 || previous.count != (credits == 1 ? 2 : UploadSlices::cap) ||
            state.count != previous.count || limit != previous.start_tick + 100 ||
            until != start + (credits == 1 ? 6s : 7s))
            throw std::logic_error("state clear exceeded upload allowance or slice cap");
    }
    const auto last = deadline;
    const auto ticks = end;
    slices.released(UploadSlices::cap, ticks, {}, end, deadline, last - 1s);
    if (slices.count != UploadSlices::cap || end != ticks || deadline != last)
        throw std::logic_error("slice cap exceeded");
}

static void parent_clear_credit() {
    using namespace std::chrono_literals;
    using Clock = UploadSlices::Clock;
    const Clock::time_point start{};
    std::stop_source stopped;
    stopped.request_stop();
    for (auto budget : {5000ms, 20ms}) {
        UploadSlices state{100, budget};
        state.preserve_join_time = true;
        auto until = start + budget;
        unsigned limit = 100;
        for (unsigned i = 1; i <= 3; ++i)
            state.released(i, i, {}, limit, until, start);
        for (unsigned i = 1; i < 16; ++i)
            state.joined(i, i + 3, {}, limit, until, start);
        const auto join = start + budget / 4;
        state.joined(16, 51, {}, limit, until, join);
        if (state.count != 3 || until != join + budget || limit != 151)
            throw std::logic_error("missing final join renewal");
        const auto clear = join + (budget == 5000ms ? 87ms : 1ms);
        const auto original = until;
        auto tighter = clear + 1ms;
        state.state_cleared(52, {}, limit, tighter, clear);
        state.state_cleared(52, stopped.get_token(), limit, until, clear);
        state.state_cleared(52, {}, limit, until, until);
        state.state_cleared(152, {}, limit, until, clear);
        if (tighter != clear + 1ms || until != original || limit != 151 || state.count != 3 || state.state_clears)
            throw std::logic_error("invalid carry changed limits");
        state.state_cleared(52, {}, limit, until, clear);
        state.state_cleared(53, {}, limit, until, clear + 1ms);
        if (state.count != 4 || state.state_clears != 1 || until != original + budget ||
            until > start + state.count * budget || limit != 152)
            throw std::logic_error("incorrect parent time or dispatch credit");
    }
    // A later renewal replaces the slice witnessed at the join. Even
    // with another earned credit, its unused time cannot be carried.
    {
        UploadSlices state{100, 5s};
        state.preserve_join_time = true;
        auto until = start + 5s;
        unsigned limit = 100;
        for (unsigned i = 1; i <= 3; ++i) state.released(i, i, {}, limit, until, start);
        for (unsigned i = 1; i <= 16; ++i) state.joined(i, i + 3, {}, limit, until, start + 1s);
        state.released(4, 51, {}, limit, until, start + 2s);
        state.state_cleared(52, {}, limit, until, start + 3s);
        if (state.count != 3 || until != start + 7s || limit != 151)
            throw std::logic_error("carried an unrelated slice");
    }
    // The last join can leave an earlier slice active without renewing it.
    for (unsigned uploads : {1u, 2u}) {
        UploadSlices state{100, 5s};
        state.preserve_join_time = true;
        auto until = start + 5s;
        unsigned limit = 100;
        for (unsigned i = 1; i <= uploads; ++i) state.released(i, i, {}, limit, until, start);
        for (unsigned i = 1; i <= 16; ++i) state.joined(i, i + uploads, {}, limit, until, start + 1s);
        state.state_cleared(21, {}, limit, until, start + 2s);
        if (state.count != 1 + uploads || limit != (uploads == 1 ? 101u : 121u) ||
            until != start + uploads * 5s)
            throw std::logic_error("unearned or discarded join balance");
    }
}

static void post_join_timing() {
    using namespace std::chrono_literals;
    using Kind = PostJoinTiming::Class;
    const PostJoinTiming::Clock::time_point start{};
    auto report = [&](PostJoinTiming timing) {
        timing.finish(20, 180, 8, start + 300us);
        std::ostringstream out;
        write_post_join(out, timing);
        return out.str();
    };
    PostJoinTiming timing;
    timing.returned(Kind::launch, 1, StatePhase::first_clear, 10, 1, start);
    if (report(timing) != "null") throw std::logic_error("unverified join");
    timing.begin(50, 100, 6, start);
    auto joined = report(timing);
    if (joined.find(R"("last_class":"join","last_index":50)") == joined.npos ||
        joined.find(R"("since_last_us":300)") == joined.npos)
        throw std::logic_error("deadline before first service");
    timing.returned(Kind::launch, 51, StatePhase::first_clear, 110, 7, start + 5us);
    timing.returned(Kind::libc, 52, StatePhase::first_copy, 115, 7, start + 17us);
    timing.returned(Kind::launch, 52, StatePhase::first_copy, 116, 7, start + 18us);
    auto partial = report(timing);
    if (partial.find(R"("first_copy":null,"second_copy":null,"second_clear":null)") == partial.npos ||
        partial.find(R"("last_class":"libc","last_index":52)") == partial.npos)
        throw std::logic_error("unrelated or incomplete state copy");
    timing.returned(Kind::launch, 53, StatePhase::first_copy, 120, 7, start + 20us);
    timing.returned(Kind::launch, 54, StatePhase::second_copy, 130, 7, start + 70us);
    timing.returned(Kind::launch, 55, StatePhase::none, 140, 7, start + 80us);
    timing.returned(Kind::launch, 56, StatePhase::second_clear, 150, 7, start + 90us);
    timing.returned(Kind::platform, 57, StatePhase::none, 160, 8, start + 110us);
    if (report(timing) !=
        R"({"joined":{"us":0,"ticks":120,"slices":6},"first_clear":{"us":5,"ticks":130,"slices":7},)"
        R"("first_copy":{"us":20,"ticks":140,"slices":7},"second_copy":{"us":70,"ticks":150,"slices":7},)"
        R"("second_clear":{"us":90,"ticks":170,"slices":7},"last_class":"platform","last_index":57,)"
        R"("last":{"us":110,"ticks":180,"slices":8},"stop":{"us":300,"ticks":200,"slices":8},"since_last_us":190})")
        throw std::logic_error("post-join timing report");
}

void arm_runtime_defaults() {
    using namespace live_profile;
    using Env = std::map<std::string, std::string>;
    const CpuCapabilities combined{true, true, true, true, true, ArmRuntime::required};
    auto run = [](const CpuPlan& plan, Env env) {
        auto get = [&](const char* key) -> const char* {
            auto it = env.find(key);
            return it == env.end() ? nullptr : it->second.c_str();
        };
        if (const auto* conflict = arm_runtime_conflict(plan, get))
            throw std::invalid_argument(conflict->name);
        if (!configure_arm_runtime(plan, get, [&](const char* k, const char* v) {
                return env.emplace(k, v).second;
            }) || !configure_primary_fex(plan, get, [&](const char* k) {
                return env.emplace(k, "1").second;
            })) throw std::logic_error("ARM preset overwrote a setting");
        return env;
    };
    const auto automatic = select_cpu(CpuRequest::automatic, combined, {});
    const auto active = run(automatic, {});
    if (active.at("PS5_EXPERIMENT_ARM_HOST_SPANS") != "pages" ||
        active.at("PS5_EXPERIMENT_ARM_CLOCKLESS") != "all")
        throw std::logic_error("ARM runtime plan drift");
    for (auto key : {"PS5_FEX_PRIMARY", "PS5_FEX_CONTINUOUS", "PS5_EXPERIMENT_ARM_NATIVE",
                     "PS5_EXPERIMENT_ARM_RUNTIME", "PS5_EXPERIMENT_ARM_WORKER_FENCES",
                     "PS5_EXPERIMENT_ARM_SERVICE_RESUME", "PS5_FEX_LAZY_STATE",
                     "PS5_EXPERIMENT_ARM_SHARE_INPUTS", "PS5_EXPERIMENT_ARM_SMEM_SCRATCH"})
        if (active.at(key) != "1") throw std::logic_error("incomplete ARM runtime preset");
    const Env requested{{"PS5_EXPERIMENT_ARM_RUNTIME", "1"}, {"PS5_EXPERIMENT_ARM_NATIVE", "1"}};
    auto verify = active;
    verify["PS5_EXPERIMENT_ARM_SERVICE_RESUME"] = "verify";
    auto explicit_native = combined;
    explicit_native.generated_arm = false;
    for (auto plan : {automatic, select_cpu(CpuRequest::fex, combined, {}),
                      select_cpu(CpuRequest::automatic, combined, scoped_requirements(false)),
                      select_cpu(CpuRequest::fex, explicit_native, scoped_requirements(false))}) {
        if (run(plan, {}) != active || run(plan, requested) != active ||
            run(plan, {{"PS5_EXPERIMENT_ARM_SERVICE_RESUME", "verify"}}) != verify)
            throw std::logic_error("ARM runtime diverged across launch modes");
        for (const char* key : {"PS5_EXPERIMENT_ARM_RUNTIME", "PS5_EXPERIMENT_ARM_NATIVE",
                                "PS5_FEX_PRIMARY_DEFAULTS", "PS5_EXPERIMENT_ARM_CLOCKLESS",
                                "PS5_EXPERIMENT_ARM_HOST_SPANS", "PS5_EXPERIMENT_ARM_WORKER_FENCES",
                                "PS5_EXPERIMENT_ARM_SERVICE_RESUME", "PS5_EXPERIMENT_ARM_DATA_OFFSETS",
                                "PS5_FEX_LAZY_STATE", "PS5_EXPERIMENT_ARM_SHARE_INPUTS",
                                "PS5_EXPERIMENT_ARM_SMEM_SCRATCH"}) {
            for (auto value : {"0", "true", ""}) {
                try {
                    run(plan, {{key, value}});
                } catch (const std::invalid_argument& e) {
                    if (std::string_view(e.what()) == key) continue;
                }
                throw std::logic_error("ARM runtime did not diagnose a conflicting setting");
            }
        }
    }

    auto absent = [](const char*) -> const char* { return nullptr; };
    if (generated_runtime(true, false) != ArmRuntime::required ||
        generated_runtime(true, true) != ArmRuntime::required ||
        generated_runtime(false, true) != ArmRuntime::required ||
        generated_runtime(false, false) != ArmRuntime::unavailable)
        throw std::logic_error("ARM build capabilities ignored");
    if (configure_arm_runtime(automatic, absent, [](const char*, const char*) { return false; }))
        throw std::logic_error("ignored ARM preset setter failure");
    auto unsupported = combined;
    unsupported.arm_runtime = ArmRuntime::unavailable;
    for (auto request : {CpuRequest::automatic, CpuRequest::fex}) {
        try {
            select_cpu(request, unsupported, {});
        } catch (const std::invalid_argument& error) {
            if (std::string_view(error.what()) == "arm_runtime_unavailable") continue;
        }
        throw std::logic_error("accepted incomplete generated program");
    }
    const CpuCapabilities no_header{true, true, true};
    for (auto plan : {select_cpu(CpuRequest::fex, no_header, {}),
                      select_cpu(CpuRequest::unicorn, combined, {}),
                      select_cpu(CpuRequest::automatic, unsupported, scoped_requirements(true)),
                      select_cpu(CpuRequest::fex_aot, unsupported, {})})
        if (!run(plan, {}).empty() || run(plan, requested) != requested)
            throw std::logic_error("ARM runtime affected an alternate backend");
}

void primary_fex_defaults() {
    using Env = std::map<std::string, std::string>;
    const Env primary{{"PS5_FEX_PRIMARY", "1"}, {"PS5_FEX_CONTINUOUS", "1"}};
    const live_profile::CpuPlan jit{.backend = Backend::fex};
    auto run = [](const live_profile::CpuPlan& launch, Env env) {
        auto get = [&](const char* name) -> const char* {
            auto it = env.find(name);
            return it == env.end() ? nullptr : it->second.c_str();
        };
        if (!live_profile::configure_primary_fex(launch, get,
                [&](const char* name) { return env.emplace(name, "1").second; }))
            throw std::logic_error("attempted to overwrite an explicit FEX setting");
        return env;
    };
    if (run({}, primary) != primary || run({.backend = Backend::fex_aot}, primary) != primary ||
        !run(jit, {}).empty())
        throw std::logic_error("changed reference or AOT defaults");
    for (const auto& [name, value] : Env{{"PS5_FEX_PRIMARY", "0"}, {"PS5_FEX_CONTINUOUS", "0"},
                                        {"PS5_FEX_COVERAGE", "1"}, {"PS5_FEX_PRIMARY_DEFAULTS", "0"}}) {
        auto env = primary;
        env[name] = value;
        if (run(jit, env) != env) throw std::logic_error("unexpected primary FEX defaults");
    }
    auto expected = primary;
    for (const char* feature : {"MULTIBLOCK", "PREFIX_POLLS", "FAST_GUARDS", "BUDGETREG",
                                "RANGE_REUSE", "ALIGN_LOADS", "ALIGN_STORES", "LINK_REGIONS",
                                "VECTOR_HINTS", "DIRTY_GPRS", "FP_HELPER", "JUMPMEM"})
        expected[std::string("PS5_FEX_") + feature] = "1";
    if (run(jit, primary) != expected) throw std::logic_error("unexpected primary FEX feature set");
    auto automatic = jit;
    automatic.primary_defaults = true;
    if (run(automatic, {}) != expected || run(automatic, expected) != expected ||
        run(automatic, {{"PS5_FEX_PRIMARY", "1"}}) != expected ||
        run(automatic, {{"PS5_FEX_CONTINUOUS", "1"}}) != expected)
        throw std::logic_error("unexpected automatic FEX feature set");
    for (const Env& user : {Env{{"PS5_FEX_CONTINUOUS", "0"}},
                            Env{{"PS5_FEX_CONTINUOUS", ""}}, Env{{"PS5_FEX_CONTINUOUS", "true"}}})
        if (run(automatic, user) != user) throw std::logic_error("ignored automatic FEX opt-out");
    if (run(automatic, {{"PS5_FEX_COVERAGE", "1"}}) !=
        Env{{"PS5_FEX_COVERAGE", "1"}, {"PS5_FEX_CONTINUOUS", "1"}})
        throw std::logic_error("enabled primary dispatch during coverage");
    if (run(automatic, {{"PS5_FEX_PRIMARY_DEFAULTS", "0"}}) !=
        Env{{"PS5_FEX_PRIMARY_DEFAULTS", "0"}, {"PS5_FEX_CONTINUOUS", "1"}, {"PS5_FEX_PRIMARY", "1"}})
        throw std::logic_error("ignored primary preset opt-out");
    if (run(automatic, {{"PS5_FEX_PRIMARY", "0"}}) !=
        Env{{"PS5_FEX_PRIMARY", "0"}, {"PS5_FEX_CONTINUOUS", "1"}})
        throw std::logic_error("overrode explicit primary opt-out");
    if (live_profile::configure_primary_fex(automatic, [](const char*) -> const char* { return nullptr; },
                                            [](const char*) { return false; }))
        throw std::logic_error("ignored automatic FEX setter failure");
    auto native = automatic;
    native.native_first = true;
    const char* key = "PS5_EXPERIMENT_ARM_NATIVE";
    if (run(native, {}).at(key) != "1" || run(native, {{key, "0"}}).at(key) != "0")
        throw std::logic_error("generated dispatcher selection");
    for (auto name : {"PS5_FEX_PRIMARY", "PS5_FEX_CONTINUOUS", "PS5_FEX_PRIMARY_DEFAULTS"})
        if (run(native, {{name, "0"}}).contains(key))
            throw std::logic_error("native dispatch ignored primary opt-out");
    auto preset = primary;
    preset["PS5_FEX_GOAL30"] = "1";
    auto enabled = expected;
    enabled["PS5_FEX_GOAL30"] = "1";
    constexpr const char* options[]{"GUARDLIT", "ENTRY_FAST", "FASTCUT", "CHECKPAGE", "SINGLE_ENTRY",
                                    "ENTRY_LOCAL", "REGCUT", "CUTMASK", "RAM_INLINE", "RAM_LIVE",
                                    "ADJACENT", "COLD_UNALIGNED", "VECTOR_PROOFS", "INLINE_DIVSS"};
    for (auto option : options) enabled[std::string("PS5_FEX_") + option] = "1";
    if (run(jit, preset) != enabled || run(jit, enabled) != enabled ||
        run({}, preset) != preset || run({.backend = Backend::fex_aot}, preset) != preset)
        throw std::logic_error("unexpected Goal30 preset");
    for (auto value : {"0", "", "true"}) {
        auto off = primary, unchanged = expected;
        off["PS5_FEX_GOAL30"] = unchanged["PS5_FEX_GOAL30"] = value;
        if (run(jit, off) != unchanged) throw std::logic_error("implicit Goal30 opt-in");
        for (auto option : options) {
            auto supplied = preset, result = enabled;
            const auto key = std::string("PS5_FEX_") + option;
            supplied[key] = result[key] = value;
            if (run(jit, supplied) != result) throw std::logic_error("overrode " + key);
        }
    }
    for (const auto& [name, value] : Env{{"PS5_FEX_PRIMARY", "0"}, {"PS5_FEX_CONTINUOUS", "0"},
                                        {"PS5_FEX_COVERAGE", "1"}, {"PS5_FEX_PRIMARY_DEFAULTS", "0"}}) {
        auto excluded = preset;
        excluded[name] = value;
        if (run(jit, excluded) != excluded) throw std::logic_error("unexpected Goal30 defaults");
    }
    auto conflict = preset;
    conflict["PS5_FEX_ADMIT"] = "1";
    auto get = [&](const char* name) -> const char* {
        auto it = conflict.find(name);
        return it == conflict.end() ? nullptr : it->second.c_str();
    };
    if (live_profile::configure_primary_fex(jit, get, [](const char*) -> bool {
            throw std::logic_error("changed defaults before rejecting ADMIT");
        }))
        throw std::logic_error("accepted conflicting Goal30 admission");
    conflict["PS5_FEX_ADMIT"] = "0";
    if (live_profile::configure_primary_fex(jit, get, [](const char*) { return false; }))
        throw std::logic_error("ignored Goal30 setter failure");

    auto env = primary;
    env["PS5_FEX_FAST_GUARDS"] = expected["PS5_FEX_FAST_GUARDS"] = "0";
    env["PS5_FEX_LINK_REGIONS"] = expected["PS5_FEX_LINK_REGIONS"] = "";
    if (run(jit, env) != expected || run(automatic, env) != expected)
        throw std::logic_error("overrode individual FEX opt-out");
}

void backend_requirements() {
    using namespace live_profile;
    const CpuCapabilities full{.fex = true, .checked = true, .automatic = true};
    const CpuCapabilities unchecked{.fex = true};
    const auto scoped = scoped_requirements(false);
    const auto checkpoint = scoped_requirements(true);
    auto expect = [](CpuRequest request, CpuCapabilities caps, CpuRequirements needs,
                     Backend expected, bool primary = false) {
        const auto plan = select_cpu(request, caps, needs);
        if (plan.backend != expected || plan.primary_defaults != primary)
            throw std::logic_error("incorrect CPU selection for session requirements");
    };
    auto reject = [](CpuRequest request, CpuCapabilities caps, CpuRequirements needs) {
        try {
            select_cpu(request, caps, needs);
        } catch (const std::invalid_argument& error) {
            if (*error.what()) return;
        }
        throw std::logic_error("missing incompatible CPU diagnostic");
    };
    expect(CpuRequest::automatic, {}, {}, Backend::batches);
    expect(CpuRequest::automatic, {}, scoped, Backend::unicorn);
    expect(CpuRequest::automatic, full, scoped, Backend::fex, true);
    expect(CpuRequest::unicorn, full, scoped, Backend::unicorn);
    expect(CpuRequest::batches, full, scoped, Backend::batches);
    expect(CpuRequest::native_blocks, full, scoped, Backend::native_blocks);
    expect(CpuRequest::fex, full, scoped, Backend::fex, true);
    expect(CpuRequest::fex, unchecked, {}, Backend::fex);
    expect(CpuRequest::fex_aot, unchecked, {}, Backend::fex_aot);
    reject(CpuRequest::fex, {}, {});
    reject(CpuRequest::fex_aot, {}, {});
    reject(CpuRequest::fex, unchecked, scoped);
    reject(CpuRequest::fex_aot, full, scoped);
    reject(CpuRequest::rosetta, full, scoped);
    auto generated = full;
    generated.generated_arm = true;
    if (!select_cpu(CpuRequest::automatic, generated, {}).native_first ||
        !select_cpu(CpuRequest::automatic, generated, scoped).native_first ||
        !select_cpu(CpuRequest::fex, generated, scoped).native_first ||
        select_cpu(CpuRequest::automatic, generated, checkpoint).native_first ||
        select_cpu(CpuRequest::automatic, full, scoped).native_first)
        throw std::logic_error("generated code requires a checked non-checkpoint plan");
    for (auto request : {CpuRequest::fex, CpuRequest::fex_aot, CpuRequest::native_blocks,
                         CpuRequest::unicorn, CpuRequest::rosetta})
        if (select_cpu(request, generated, {}).native_first)
            throw std::logic_error("automatic generation overrode explicit selector");
    for (const char* key : {"PS5_FEX_N0", "PS5_FEX_TRAIN_EDGES", "PS5_FEX_COVERAGE",
                            "PS5_FEX_EXPERIMENT_INVERT", "PS5_FEX_PRIMARY", "PS5_FEX_CONTINUOUS"}) {
        const auto caps = cpu_capabilities([&](std::string_view name) -> const char* {
            if (name != key) return nullptr;
            return name == "PS5_FEX_PRIMARY" || name == "PS5_FEX_CONTINUOUS" ? "0" : "1";
        });
        if (caps.generated_arm || caps.arm_runtime != ArmRuntime::none)
            throw std::logic_error("automatic native dispatch conflicts with explicit mode");
    }
    const auto baseline = cpu_capabilities([](const char*) -> const char* { return nullptr; });
    for (const char* value : {"1", "0", "true", ""}) {
        const auto caps = cpu_capabilities([&](std::string_view name) -> const char* {
            return name == "PS5_EXPERIMENT_ARM_NATIVE" ? value : nullptr;
        });
        if (caps.generated_arm || caps.arm_runtime != baseline.arm_runtime ||
            (baseline.arm_runtime == ArmRuntime::required && !caps.primary_compatible))
            throw std::logic_error("native override bypassed ARM runtime validation");
    }
    auto conflict = full;
    conflict.primary_compatible = false;
    expect(CpuRequest::automatic, conflict, scoped, Backend::unicorn);
    reject(CpuRequest::fex, conflict, scoped);
    for (auto request : {CpuRequest::automatic, CpuRequest::unicorn, CpuRequest::plain})
        expect(request, full, checkpoint, Backend::unicorn);
    for (auto request : {CpuRequest::batches, CpuRequest::native_blocks, CpuRequest::rosetta,
                         CpuRequest::fex, CpuRequest::fex_aot})
        reject(request, full, checkpoint);
}

void cpu_gpu_selection() {
    const live_profile::CpuCapabilities full{.fex = true, .checked = true, .automatic = true};
    char bin[] = "ps5_live", image[] = "image", mode[] = "--execute-launch";
    char rosetta[] = "--experimental-rosetta", native[] = "--experimental-arm64-batching";
    char off[] = "--unset-experimental-arm64-batching", blocks[] = "--experimental-native-blocks";
    char prepare[] = "--prepare-launch", fex[] = "--experimental-fexcore", aot[] = "--experimental-fexcore-aot";
    for (char* action : {mode, prepare}) {
        char* plain[]{bin, image, action, nullptr};
        int argc = 3;
        const auto launch = live_profile::select_launch(argc, plain, "/local/build");
        if (launch.cpu.backend != (action == mode ? Backend::native_blocks : Backend::unicorn) ||
            launch.cpu.primary_defaults || argc != 3)
            throw std::logic_error("incorrect CPU default");
    }
    auto absent = [](const char*) -> const char* { return nullptr; };
    auto disabled = [](const char* key) -> const char* {
        return std::string_view(key) == "PS5_FEX_AUTO" ? "0" : nullptr;
    };
    if (live_profile::automatic_fex_enabled(false, absent) ||
        live_profile::automatic_fex_enabled(true, disabled) ||
        !live_profile::automatic_fex_enabled(true, absent))
        throw std::logic_error("automatic FEX capability or opt-out ignored");
    char runtime[] = "--runtime-stdin", unicorn[] = "--unicorn";
    // The macOS Automatic launch appends the runtime channel to the CLI.
    for (char* protocol : std::array<char*, 2>{nullptr, runtime}) {
        for (char* action : {mode, prepare}) {
            if (action == prepare && protocol) continue;
            char* args[]{bin, image, action, protocol, nullptr};
            int argc = protocol ? 4 : 3;
            const auto launch = live_profile::select_launch(argc, args, "/local/build", full);
            if (launch.cpu.backend != (action == mode ? Backend::fex : Backend::unicorn) ||
                launch.cpu.primary_defaults != (action == mode) ||
                launch.realtime != (action == mode && !protocol) ||
                argc != (protocol ? 4 : 3) || args[3] != protocol || args[argc])
                throw std::logic_error("automatic FEX changed the launch protocol");
        }
    }
    using live_profile::shader_preparation;
    if (!shader_preparation(true, true, false, {}) ||
        !shader_preparation(true, false, true, {}) ||
        shader_preparation(true, false, false, {}) ||
        shader_preparation(false, true, false, {}) ||
        shader_preparation(true, true, false, false) ||
        !shader_preparation(true, true, false, true))
        throw std::logic_error("incorrect shader preparation policy");
    try {
        shader_preparation(false, true, false, true);
        throw std::logic_error("shader preparation requires worker optimizations");
    } catch (const std::invalid_argument&) {}
    char legacy[] = "--legacy-gpu-support";
    char agc[] = "--dynamic-agc", library[] = "--shader-library", dir[] = "cache";
    auto check = [&](int count, char* first, char* second, bool realtime, bool old, bool automatic) {
        auto caps = full;
        caps.automatic = automatic;
        const std::pair<char*, Backend> selectors[]{
            {rosetta, Backend::rosetta}, {native, Backend::batches}, {off, Backend::unicorn},
            {blocks, Backend::native_blocks}, {fex, Backend::fex}, {aot, Backend::fex_aot},
            {unicorn, realtime ? Backend::native_blocks : Backend::batches},
        };
        for (auto [cpu, expected] : selectors) {
            char* args[]{bin, image, mode, cpu, first, second, nullptr};
            auto argc = count;
            const auto launch = live_profile::select_launch(argc, args, "/local/build", caps);
            if (launch.cpu.backend != expected || launch.cpu.primary_defaults ||
                launch.realtime != realtime || launch.legacy != old ||
                argc != count - 1 || args[argc] || args[3] != first ||
                (first == library && (launch.first_option != 5 || launch.library != dir)))
                throw std::logic_error("CPU selector changed the GPU protocol");
        }
    };
    for (bool automatic : {false, true}) {
        check(4, nullptr, nullptr, true, false, automatic);
        check(5, legacy, nullptr, false, true, automatic);
        check(5, agc, nullptr, false, false, automatic);
        check(5, runtime, nullptr, false, false, automatic);
        check(6, library, dir, true, false, automatic);
    }
    auto reject = [&](char* action, char* first, char* second, std::string_view reason) {
        char* args[]{bin, image, action, first, second, nullptr};
        int argc = second ? 5 : 4;
        try {
            live_profile::select_launch(argc, args, "/local/build");
        } catch (const std::invalid_argument& error) {
            if (reason == error.what()) return;
            throw;
        }
        throw std::logic_error("accepted invalid FEXCore selector");
    };
    reject(prepare, unicorn, nullptr, "unicorn_requires_execute_launch");
    reject(mode, unicorn, unicorn, "multiple_cpu_selectors");
    for (char* backend : {fex, aot}) {
        reject(prepare, backend, nullptr, "fexcore_requires_execute_launch");
        for (char* cpu : {rosetta, native, off, blocks, fex, aot, unicorn}) {
            reject(mode, backend, cpu, "multiple_cpu_selectors");
            reject(mode, cpu, backend, "multiple_cpu_selectors");
        }
    }
}

void gpu_selection() {
    using live_profile::gpu_launch;
    const char* args[]{"ps5_live", "image", "--execute-launch", "--realtime-frames", "2"};
    const auto plain = gpu_launch(3, args, "/local/build");
    const auto limited = gpu_launch(5, args, "/local/build");
    if (!plain.realtime || plain.library != "/local/optimized" || !limited.realtime ||
        limited.first_option != 3 || limited.library != plain.library)
        throw std::logic_error("default realtime selection");
    for (auto name : {"--experimental-realtime", "--shader-library"}) {
        args[3] = name;
        args[4] = "custom";
        const auto custom = gpu_launch(5, args, "/local/build");
        if (!custom.realtime || custom.first_option != 5 || custom.library != "custom")
            throw std::logic_error("explicit shader library");
    }
    for (auto name : {"--legacy-gpu-support", "--dynamic-agc", "--capture-submission", "--runtime-stdin"}) {
        args[3] = name;
        const auto mode = gpu_launch(4, args, "/local/build");
        if (mode.realtime || mode.legacy != (std::string_view(name) == "--legacy-gpu-support"))
            throw std::logic_error("original submission protocol changed");
    }
    args[2] = "--prepare-launch";
    if (gpu_launch(3, args, "/local/build").realtime)
        throw std::logic_error("preparation enabled GPU");
}

void gameplay_policies() {
    using namespace ps5::runtime::live_profile;
    using Input = ps5::services::Pad::Input;
    const auto neutral = [](Input i) {
        return !i.buttons && i.left_x == 128 && i.left_y == 128 && i.right_x == 128 &&
               i.right_y == 128 && !i.l2 && !i.r2;
    };
    RealtimeGameplay session;
    RealtimeFrameTiming frame{};
    const std::array<uint8_t, 4> logo{255, 0, 42, 255}, black{0, 0, 0, 255};
    for (auto seq : {1, 6, 8, 9, 5000}) {
        frame.sequence = seq;
        const auto& pixels = seq == 1 || seq == 5000 ? logo : black;
        if (session.observe(frame, pixels, []() -> std::string { throw std::logic_error("unexpected hash"); }) ||
            session.digest_enabled(seq) || session.nonblack_pixels != size_t(pixels[0] != 0) || !neutral(session.sample_pad()) || session.finish)
            throw std::logic_error("normal play reacted to a logo, black intro or late menu");
    }

    auto channel = std::make_shared<ps5::macos::PadChannel>();
    std::stop_source stop;
    RealtimeGameplay controlled(ps5::macos::pad_source(channel), stop.get_token());
    if (!neutral(controlled.sample_pad())) throw std::logic_error("initial input");
    channel->publish(window_pad_input(0x4020), false);
    for (int poll = 0; poll < 24; ++poll) {
        const auto key = controlled.sample_pad();
        if (key.buttons != 0x4020 || key.left_x != 255 || key.left_y != 128)
            throw std::logic_error("keyboard jump-right");
    }
    channel->publish(window_pad_input(0x90), false);
    auto diagonal = controlled.sample_pad();
    if (diagonal.buttons != 0x90 || diagonal.left_x || diagonal.left_y)
        throw std::logic_error("keyboard up-left");
    channel->publish(window_pad_input(0xf0), false);
    if (!neutral(controlled.sample_pad())) throw std::logic_error("opposing keys");
    channel->publish(window_pad_input(0x40), false);
    if (controlled.sample_pad().left_y != 255) throw std::logic_error("keyboard down");
    channel->publish(window_pad_input(0), false);
    if (!neutral(controlled.sample_pad())) throw std::logic_error("keyboard release");
    const Input state{.buttons = 0x4020, .left_x = 240, .r2 = 71};
    channel->publish(state, false);
    for (int poll = 0; poll < 30; ++poll) {
        auto sample = controlled.sample_pad();
        if (sample.buttons != state.buttons || sample.left_x != 240 || sample.r2 != 71)
            throw std::logic_error("lost held input");
    }
    channel->publish({}, false);
    if (!neutral(controlled.sample_pad())) throw std::logic_error("stuck input");
    channel->publish(state, false);
    channel->publish({}, true); // Focus loss discards pending events.
    if (!neutral(controlled.sample_pad())) throw std::logic_error("stale input after focus loss");
    channel->publish(state, false);
    stop.request_stop();
    if (!neutral(controlled.sample_pad()) || !neutral(RealtimeGameplay{}.sample_pad()))
        throw std::logic_error("input survived cancellation or restart");

    const std::string header = "gameplay-v1 6 8 3 2 11 16 left\n";
    const std::string one = "pair 8 " + std::string(64, 'a') + " " + std::string(64, 'b') + "\n";
    const std::string two = "pair 9 " + std::string(64, 'c') + " " + std::string(64, 'd') + "\n";
    const auto profile = GameplayProfile::parse(header + one + two);
    const auto reject = [](auto parse, std::string_view text) {
        try { parse(text); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "invalid_validation_profile") return;
            throw;
        }
        throw std::logic_error("invalid validation profile accepted");
    };
    for (auto text : {header, header + one + one, header + one + "junk", header + one.substr(1),
            header + "pair 2 x y\n", "gameplay-v1 8 7 1 1 2 16 left\n" + one,
            "gameplay-v1 6 8 -1 1 2 16 left\n" + one, "gameplay-v1 6 8 1 0 2 16 bad\n" + one,
            "gameplay-v1 6 4294967296 1 0 2 16 cross\n" + one, std::string(8193, 'x')})
        reject(GameplayProfile::parse, text);
    const std::string sampling = "sampling-v1\n1 9 4 32\nsample 3 4\ndetail 2 3\npixels 4 7\n";
    const auto parsed = SamplingProfile::parse(sampling);
    if (SamplingProfile::includes(parsed.samples, 2) || !SamplingProfile::includes(parsed.samples, 3) ||
        !SamplingProfile::includes(parsed.samples, 4) || SamplingProfile::includes(parsed.samples, 5))
        throw std::logic_error("sample bounds");
    for (const char* suffix : {"sample 4 5\n", "detail 4 999\n", "pixels 11 8\n", "other 9 10\n"})
        reject(SamplingProfile::parse, sampling + suffix);
    frame.queue = 3;
    frame.slot = 2;
    frame.display_ticket = 11;
    for (auto [device, advance, record] : {std::tuple{0, false, false}, {1, true, false}, {0, true, true}}) {
        GameplayBenchmark script(profile, advance, record);
        if (script.digest_enabled(15) || !script.digest_enabled(16) ||
            !script.can_defer(7, false) || script.can_defer(8, false))
            throw std::logic_error("wrong digest or deferral range");
        frame.sequence = 6;
        auto intro = [&] { return profile.pairs[device].intro; };
        if (script.observe(frame, 1, intro)) throw std::logic_error("captured intro");
        if (!script.intro(frame) || script.observe(frame, 1, intro, true) != !advance)
            throw std::logic_error("wrong compact intro policy");
        frame.sequence = 8;
        if (script.intro(frame)) throw std::logic_error("menu classified as intro");
        try {
            script.observe(frame, 0, intro);
            throw std::logic_error("accepted black menu");
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "realtime_expected_menu_black") throw;
        }
        try {
            script.captured(frame, profile.pairs[device].pixels, profile.pairs[1 - device].checkpoint);
            throw std::logic_error("mixed device references");
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "realtime_menu_did_not_match") throw;
        }
        try {
            script.captured(frame, profile.pairs[1 - device].pixels, profile.pairs[device].checkpoint);
            throw std::logic_error("wrong menu pixel count accepted");
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "realtime_menu_did_not_match") throw;
        }
        if (!script.observe(frame, profile.pairs[device].pixels, intro) || script.allow_compact() ||
            script.captured(frame, profile.pairs[device].pixels, profile.pairs[device].checkpoint) != StepControl::left || !script.allow_compact())
            throw std::logic_error("verified checkpoint did not trigger configured input");
        frame.sequence++;
        if (script.observe(frame, 1, intro) != (!advance || record) ||
            script.captured(frame, 1, {}) != (advance ? std::optional{StepControl::advance} : std::nullopt))
            throw std::logic_error("incorrect post-menu action");
    }
}

static void unified_frame_timing() {
    using namespace std::chrono_literals;
    using ps5::runtime::live_profile::ScopedFrameTiming;
    const std::chrono::steady_clock::time_point start{};
    ScopedFrameTiming frames(start);
    // Two submissions, including an eleven-second shader wait between them.
    frames.pause(start + 5ms);
    frames.resume(start + 11s + 5ms);
    frames.pause(start + 11s + 10ms);
    auto first = frames.flip(7500us);
    if (first.guest_us != 7500 || first.runtime_us != 2500)
        throw std::logic_error("graphics wait included in runtime");
    frames.resume(start + 12s);
    frames.pause(start + 12s + 4ms);
    auto second = frames.flip(10500us);
    if (second.guest_us != 3000 || second.runtime_us != 1000)
        throw std::logic_error("cumulative engine time leaked across flips");
    auto empty = frames.flip(10500us);
    if (empty.guest_us || empty.runtime_us)
        throw std::logic_error("empty flip reused previous timing");
}

int main(int argc, char** argv) {
    using namespace ps5::runtime::live_profile;
    unified_frame_timing();
    if (argc == 3) {
        const auto read = [](const char* path) {
            std::ifstream file(path, std::ios::binary);
            if (!file) throw std::runtime_error("missing staged fixture");
            return std::string(std::istreambuf_iterator<char>(file), {});
        };
        const auto profile = GameplayProfile::parse(read(argv[1]));
        const auto sampling = SamplingProfile::parse(read(argv[2]));
        if (!SamplingProfile::includes(sampling.samples, profile.intro) ||
            !SamplingProfile::includes(sampling.samples, profile.checkpoint))
            throw std::logic_error("missing checkpoint sample");
        for (const auto& pair : profile.pairs) {
            RealtimeFrameTiming frame{};
            frame.sequence = profile.intro;
            GameplayBenchmark benchmark(profile, false, false);
            benchmark.observe(frame, 1, [&] { return pair.intro; });
            frame.sequence = profile.checkpoint;
            frame.queue = profile.queue;
            frame.slot = profile.slot;
            frame.display_ticket = profile.ticket;
            if (benchmark.captured(frame, pair.pixels, pair.checkpoint) != profile.action)
                throw std::logic_error("fixture action mismatch");
        }
        return 0;
    }
    gameplay_policies();
    gpu_selection();
    backend_requirements();
    cpu_gpu_selection();
    arm_runtime_defaults();
    primary_fex_defaults();
    scoped_failure_report();
    clockless_launch_limits();
    stepped_frame_limits();
    using namespace ps5::runtime::live_profile;
    PadHold hold;
    if (hold.active() || hold.retire()) return 1;
    if (step_control("wiggle\nreceipt\n", "receipt") != StepControl::wiggle) return 1;
    hold.start(StepControl::wiggle);
    for (char direction : std::string_view("LLLLRRRRLLLLRRRRLLLLRRRR")) {
        if (!hold.active() || hold.left() != (direction == 'L')) return 1;
        hold.retire();
    }
    if (hold.active()) return 1;
    hold.start(StepControl::right);
    for (int i = 0; i < 24; ++i)
        if (!hold.active() || hold.retire() != (i == 23)) return 1;
    if (hold.active() || hold.retire()) return 1;
    if (step_control("right\nreceipt\n", "receipt") != StepControl::right ||
        step_control("hold-cross\nreceipt\n", "receipt") != StepControl::hold_cross ||
        step_control("left\nreceipt\n", "receipt") != StepControl::left ||
        step_control("jump-right\nreceipt\n", "receipt") != StepControl::jump_right ||
        step_control("right\nstale\n", "receipt") != StepControl::invalid) return 1;
    if (step_control("cross\nreceipt\n", "receipt") != StepControl::cross ||
        step_control("advance\nreceipt\n", "receipt") != StepControl::advance ||
        step_control("stop\nreceipt\n", "receipt") != StepControl::stop ||
        step_control("cross\nstale\n", "receipt") != StepControl::invalid ||
        step_control("cross\n", "receipt") != StepControl::invalid ||
        step_control("cross\nreceipt\nextra\n", "receipt") != StepControl::invalid) return 1;
    auto pulse = CrossPulse::press;
    if (next_cross_sample(pulse) != CrossPulse::press || next_cross_sample(pulse) != CrossPulse::release ||
        next_cross_sample(pulse) != CrossPulse::idle || next_cross_sample(pulse) != CrossPulse::idle) return 1;
    LiveReport event_report;
    event_report.result.reason = "invalid_event_caller";
    std::ostringstream event_json;
    write_event_caller_rejection(event_json, event_report.result);
    if (!event_json.str().empty()) throw std::logic_error("absent event check was serialized");
    event_report.result.event_caller_rejection = "caller_frame_mismatch";
    write_event_caller_rejection(event_json, event_report.result);
    if (event_json.str() != R"(,"event_caller_rejection":"caller_frame_mismatch")" ||
        event_report.result.reason != "invalid_event_caller")
        throw std::logic_error("event check did not propagate through the live report");
    std::ostringstream sampler_json;
    write_sampler_handoff(sampler_json, event_report.result);
    if (!sampler_json.str().empty()) throw std::logic_error("absent sampler check was serialized");
    event_report.result.sampler_handoff = SamplerHandoffChecks{"match", "match", "match", "mismatch", "unreadable"};
    event_report.result.sampler_handoff->fields.source_copies = "match";
    event_report.result.sampler_handoff->fields.owner_source_relation = "mismatch";
    write_sampler_handoff(sampler_json, event_report.result);
    if (sampler_json.str() != R"(,"sampler_handoff":{"completion":"match","key":"match","frame":"match",)"
                             R"("owner_relation":"mismatch","outer_update_link":"unreadable","comparisons":{)"
                             R"("owner_identity":"not_checked","target_identity":"not_checked","source_copies":"match",)"
                             R"("legacy_source_identity":"not_checked","owner_source_relation":"mismatch","dcb_copy":"not_checked",)"
                             R"("legacy_selector":"not_checked","packed_dcb_selector":"not_checked","selector_zero_candidate":"not_checked",)"
                             R"("bind_frame_link":"not_checked","bind_return":"not_checked","sampler_frame_link":"not_checked",)"
                             R"("sampler_return":"not_checked","update_frame_link":"not_checked","update_return":"not_checked",)"
                             R"("enclosing_frame_link":"not_checked","enclosing_return":"not_checked","sampler_helper_candidate":"not_checked",)"
                             R"("indexed_edge":"not_checked","indexed_selector":"not_checked","indexed_source":"not_checked"}})")
        throw std::logic_error("sampler check did not propagate through the live report");
    std::ostringstream copy_json;
    write_post_sampler_copy(copy_json, event_report.result);
    if (!copy_json.str().empty()) throw std::logic_error("absent post-sampler copy check was serialized");
    event_report.result.post_sampler_copy = PostSamplerCopyChecks{"match", "match", "match", "none", "one_pair",
        "available", "match", "match", "state_or_topology_candidate", "match", "mismatch"};
    write_post_sampler_copy(copy_json, event_report.result);
    if (copy_json.str() != R"(,"post_sampler_copy":{"completion":"match","binding":"match","helper":"match",)"
                           R"("caller_depth":"none","size":"one_pair","list_state":"available","list":"match",)"
                           R"("destination":"match","source_frame":"state_or_topology_candidate","source":"match",)"
                           R"("dcb_template":"mismatch","producer_frame":"not_checked","producer_slot":"not_checked",)"
                           R"("update_link":"not_checked","outer_edge":"not_checked","caller_object":"not_checked",)"
                           R"("member_target":"not_checked","intermediate_call":"not_checked"})")
        throw std::logic_error("post-sampler copy check serialized incorrectly");
    parent_clear_credit();
    post_join_timing();
    upload_slices();
    auto launch = [](bool executed, bool verified, unsigned count, unsigned ticks, bool released,
                     unsigned uploads, const char* reason, bool valid, unsigned returned = 0,
                     unsigned renewals = 0, unsigned budget = 10) {
        LiveReport report;
        try {
            checkpoints(report, std::array{LiveMode::launch}, budget, [&](auto, auto& next, unsigned) {
                next.result.executed = executed;
                next.verified = verified;
                next.texture_source_released = released;
                next.result.continued_texture_uploads = uploads;
                next.result.execution_slices = count;
                next.result.dispatches = ticks;
                next.result.reason = reason;
                next.result.submissions_returned = returned;
                next.result.frame_budget_renewals = renewals;
            });
            return valid && report.verified == verified && report.result.reason == reason;
        } catch (const std::runtime_error& error) {
            return !valid && !report.verified && std::string_view(error.what()) == "dispatch_limit";
        }
    };
    for (bool verified : {false, true}) {
        if (!launch(true, verified, 0, 1, false, 0, "service_boundary", false) ||
            !launch(true, verified, UploadSlices::cap + 1, 12, true, UploadSlices::cap, "service_boundary", false) ||
            !launch(true, verified, 2, 21, true, 0, "service_boundary", false) ||
            !launch(true, verified, 2, 12, false, 0, "service_boundary", false) ||
            !launch(true, verified, 3, 12, true, 0, "service_boundary", false) ||
            !launch(true, verified, 2, 20, true, 0, "service_boundary", true)) return 1;
    }
    for (auto reason : {"cancelled", "deadline", "texture_upload_mismatch"}) {
        if (!launch(true, false, 3, 22, true, 1, reason, true) ||
            !launch(false, false, 0, 0, false, 0, reason, true)) return 1;
    }
    // The finite startup allowance must not overwrite a later guest boundary.
    if (!launch(true, false, 5, 18'032'479, true, 20, "unexpected_boundary", true, 961, 961, 65'536) ||
        !launch(true, false, 1, 31, false, 0, "unexpected_boundary", false, 2, 2) ||
        !launch(true, false, 1, 20, false, 0, "invalid_live_submit_return", true, 0, 1) ||
        !launch(true, false, 1, 20, false, 0, "unexpected_boundary", false, 2, 1) ||
        !launch(true, false, 1, 20, false, 0, "unexpected_boundary", false, 0, 2)) return 1;
    using ps5::services::MathOp;
    if (guest_math(MathOp::sin, 0) != 0 || guest_math(MathOp::cos, 0) != 1) return 1;
    if (guest_math(MathOp::log, 1) != 0 || guest_math(MathOp::exp, 0) != 1 ||
        guest_math(MathOp::pow, 3, 8) != 6561) return 1;
    try { guest_math(MathOp::log, 0); return 1; } catch (const std::runtime_error&) {}
    using ps5::services::guest_ldexp;
    if (guest_ldexp(1048576.5, 0xffffffec) != 1.0 + 0x1p-21 ||
        guest_ldexp(0x1.0000000000001p0, 0x100000002ull) != 0x1.0000000000001p2 ||
        !std::signbit(guest_ldexp(-0.0, 4))) return 1;
    try { guest_ldexp(1.0, 1024); return 1; } catch (const std::runtime_error&) {}
    using ps5::services::guest_powf;
    if (guest_powf(2, -3) != 0.125f) return 1;
    for (float base : {-1.0f, 0.0f, NAN, INFINITY}) {
        try { guest_powf(base, 1); return 1; } catch (const std::runtime_error&) {}
    }
    try { guest_powf(2, 256); return 1; } catch (const std::runtime_error&) {}
    using ps5::services::guest_sinf;
    if (!std::signbit(guest_sinf(-0.f)) || std::abs(guest_sinf(0.5f) - 0.47942555f) > 1e-7f) return 1;
    try { guest_sinf(std::numeric_limits<float>::infinity()); return 1; } catch (const std::runtime_error&) {}
    using ps5::services::guest_cosf;
    if (guest_cosf(-0.f) != 1.f || std::abs(guest_cosf(0.5f) - 0.87758256f) > 1e-7f) return 1;
    try { guest_cosf(std::numeric_limits<float>::infinity()); return 1; } catch (const std::runtime_error&) {}
    using ps5::services::guest_fmodf;
    if (guest_fmodf(-5.5f, 2) != -1.5f || guest_fmodf(5.5f, -2) != 1.5f ||
        !std::signbit(guest_fmodf(-4, 2))) return 1;
    for (float bad : {0.0f, -0.0f, INFINITY, NAN}) {
        try { guest_fmodf(1, bad); return 1; } catch (const std::runtime_error&) {}
    }
    using ps5::services::guest_remainderf;
    if (guest_remainderf(5, 2) != 1 || guest_remainderf(7, 2) != -1 ||
        guest_remainderf(-7, -2) != 1 || !std::signbit(guest_remainderf(-4, 2))) return 1;
    for (float bad : {0.0f, -0.0f, INFINITY, NAN}) {
        try { guest_remainderf(1, bad); return 1; } catch (const std::runtime_error&) {}
    }
    using ps5::services::FloatMathOp;
    using ps5::services::guest_float_math;
    if (guest_float_math(FloatMathOp::log2, 8, NAN, 0) != 3 ||
        guest_float_math(FloatMathOp::exp2, -3, NAN, 0) != 0.125f ||
        guest_float_math(FloatMathOp::ldexp, 2, NAN, 0xa5a5a5a5fffffffeull) != 0.5f ||
        std::abs(guest_float_math(FloatMathOp::atan2, 1, -1, 0) - 2.35619449f) > 1e-7f ||
        !std::signbit(guest_float_math(FloatMathOp::asin, -0.f, NAN, 0)) ||
        std::abs(guest_float_math(FloatMathOp::atan, 1, NAN, 0) - 0.78539816f) > 1e-7f) return 1;
    for (const auto& [op, value, second] : {
             std::tuple{FloatMathOp::log2, 0.f, 0.f}, std::tuple{FloatMathOp::asin, 2.f, 0.f},
             std::tuple{FloatMathOp::atan2, 1.f, INFINITY}, std::tuple{FloatMathOp::exp2, 256.f, 0.f}}) {
        try { guest_float_math(op, value, second, 0); return 1; } catch (const std::runtime_error&) {}
    }
    using namespace live_profile;
    // Launch shares one mode across imports. The activation key is
    // (mode, NID), so distinct modules cannot make it ambiguous.
    const auto splash = std::ranges::find(adapters, std::string_view{"Vo5V8KAwCmk"}, &Adapter::nid);
    if (splash == adapters.end() || splash->since != Through::launch ||
        splash->module != "libSceSystemService" || splash->matches != ps5::services::hide_splash_binding)
        return 1;
    auto bad = adapters;
    bad.back().module = "other";
    bad.back().nid = bad[bad.size() - 2].nid;
    if (valid_registry(bad)) return 1;
    bad = adapters;
    bad[1].trap = bad[0].trap + 1;
    if (valid_registry(bad)) return 1;
    bad = adapters;
    bad[1].trap = bad[0].trap;
    if (valid_registry(bad)) return 1;
    bad = adapters;
    bad[1].module = bad[0].module;
    bad[1].nid = bad[0].nid;
    if (valid_registry(bad)) return 1;
    constexpr std::array stages{LiveMode::sampler_query, LiveMode::sampler_allocate, LiveMode::sampler_create};
    for (auto budget : {2u, 3u}) {
        LiveReport report;
        unsigned calls = 0;
        checkpoints(report, stages, budget, [&](auto mode, LiveReport& next, unsigned remaining) {
            if (remaining != budget - calls || mode != stages[calls]) throw std::logic_error("checkpoint order");
            ++calls;
            next.result.executed = next.verified = true;
            next.result.dispatches = 1;
        });
        if (calls != budget || report.verified != (budget == 3) || !report.result.executed ||
            report.prefix_dispatches + report.result.dispatches != budget ||
            (budget == 2 && report.result.reason != "dispatch_limit")) return 1;
    }
    LiveReport failed;
    checkpoints(failed, stages, 3, [](auto mode, LiveReport& next, unsigned) {
        if (mode == LiveMode::sampler_create) throw std::logic_error("continued after mismatch");
        next.result.executed = true;
        next.verified = mode == LiveMode::sampler_query;
        next.result.dispatches = 1;
    });
    if (failed.verified || failed.verified_prefixes != 1 || failed.prefix_dispatches != 1) return 1;
    LiveReport interrupted;
    try {
        checkpoints(interrupted, stages, 3, [](auto mode, LiveReport& next, unsigned) {
            if (mode != LiveMode::sampler_query) throw std::runtime_error("cancelled");
            next.result.executed = next.verified = true;
            next.result.dispatches = 1;
        });
        return 1;
    } catch (const std::runtime_error&) {
        if (interrupted.verified || !interrupted.result.executed || interrupted.result.dispatches != 1) return 1;
    }
    std::stop_source cancelled;
    cancelled.request_stop();
    for (auto mode : ps5::runtime::live_profile::ordered_modes) {
        for (bool expired : {false, true}) {
            Limits limits;
            if (expired) limits.timeout = std::chrono::milliseconds::zero();
            else limits.cancel = cancelled.get_token();
            // A limit already reached must win over even the first open.
            auto report = live("missing-source", mode, limits);
            const auto& r = report.result;
            if (r.reason != (expired ? "deadline" : "cancelled") || r.executed ||
                r.dispatches || report.verified || report.unchanged.has_value()) {
                std::cerr << r.reason << '\n';
                return 1;
            }
        }
    }
}
