#include "runtime/service_index.hpp"
#ifdef PS5_ARM_NATIVE_SERVICES
#include "runtime/native_scalar_calls.hpp"
#endif
#include "runtime/callback_stack.hpp"
#ifdef PS5_ARM_OUTER_CLOCK
#include "runtime/outer_clock.hpp"
#endif
#include "runtime/session.hpp"
#include "cpu/native_session.hpp"
#include "services/guest_clock.hpp"
#include <thread>
#include "runtime/generated_startup.hpp"
#include "services/init_env.hpp"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <bit>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace ps5::runtime {
using Clock = std::chrono::steady_clock;

Session::Session(cpu::Engine& engine, std::span<const unsigned> threads, uint64_t quantum,
                 unsigned max_ticks, Clock::time_point deadline, bool requires_parallel, bool dynamic_agc)
    : engine(engine), runnable(threads.begin(), threads.end()), quantum(quantum),
      max_ticks(max_ticks), deadline(deadline), dynamic_agc(dynamic_agc) {
    if (requires_parallel) throw std::runtime_error("parallel_unsupported");
    if (threads.empty() || !quantum) throw std::invalid_argument("invalid_schedule");
    if (std::unordered_set<unsigned>(threads.begin(), threads.end()).size() != threads.size())
        throw std::invalid_argument("duplicate_thread");
}

void Session::renew_frame_budget(Clock::time_point completed, gpu::Word sequence) {
    const auto next = frame_cpu_slice({frame_dispatches, frame_timeout}, extended_cpu_after_submission, sequence);
    if (!frame_dispatches || elapsed > UINT_MAX - next.dispatches)
        throw std::runtime_error("live_frame_dispatch_overflow");
    max_ticks = elapsed + next.dispatches;
    // Consecutive clockless frames share a sentinel. Keep the join
    // credit scoped to the frame that issued the upload slice.
    if (clockless_frames && slices.preserve_join_time && slices.issued_deadline == Clock::time_point::max())
        slices.issued_deadline = {};
    deadline = clockless_frames ? Clock::time_point::max() : completed + next.timeout;
    ++frame_budget_renewals;
}

void Session::register_read(Trap trap) {
    if (std::any_of(read_traps.begin(), read_traps.end(),
                    [&](Trap existing) { return existing.pc == trap.pc; }))
        throw std::invalid_argument("duplicate_trap");
    read_traps.push_back(trap);
}

void Session::register_init_env(const PreparedStartup& startup) {
    const auto [pc, ret] = startup.init_env.value();
    const auto it = startup.targets.find(pc);
    if (init_env || runnable.size() != 1 || !pc || pc >= (1ull << 47) - 1 ||
        !ret || ret >= (1ull << 47) || ret == pc + 1 || startup.targets.contains(ret) ||
        startup.targets.contains(pc + 1) || it == startup.targets.end() || !it->second ||
        !services::init_env_binding(*it->second, pc))
        throw std::invalid_argument("invalid_init_env_binding");
    init_env = {pc, it->second->target, ret};
}

Event Session::run_init_env(std::span<const Trap> allowed) {
    auto event = dispatch(allowed);
    if (!init_env || returned || event.exit.reason != cpu::Reason::service ||
        event.exit.trap_pc != init_env->pc) return event;

    auto reject = [&] {
        engine.cancel();
        event.exit.reason = cpu::Reason::fault;
        event.exit.detail = "invalid_init_env_return";
        return event;
    };
    auto before = event.exit.state;
    if (!services::init_env(engine.memory(), before, init_env->slot, init_env->return_pc))
        return reject();

    // Stop at the caller before any further instruction. Keep the same
    // context, deadline and dispatch budget for both RET and continuation.
    event = dispatch({}, init_env->return_pc);
    if (event.exit.reason != cpu::Reason::stopped) return event;
    const auto& after = event.exit.state;
    if (after.rip != init_env->return_pc || after.rsp != before.rsp + 8 ||
        after.fs != before.fs || after.rax != before.rax || after.rdi != before.rdi ||
        after.rsi != before.rsi || after.r11 != before.r11) return reject();
    returned = true;
    return event;
}

Event Session::run_entry(std::span<const Trap> allowed, const PreparedStartup& startup,
                         std::stop_token cancel) {
    const auto* site = startup.atexit ? &*startup.atexit : nullptr;
    uint64_t slot{};
    if (site) {
        auto it = startup.targets.find(site->trap_pc);
        if (runnable.size() != 1 || !site->trap_pc || site->trap_pc > (1ull << 47) - services::atexit_stub.size() ||
            !site->stop_pc || site->calls.empty() || (site->normal_exit && !site->landing) ||
            it == startup.targets.end() || !it->second ||
            !services::atexit_binding(*it->second, site->trap_pc))
            throw std::invalid_argument("invalid_atexit_binding");
        auto next_trap = startup.targets.upper_bound(site->trap_pc);
        if (next_trap != startup.targets.end() &&
            next_trap->first < site->trap_pc + services::atexit_stub.size())
            throw std::invalid_argument("atexit_trap_collision");
        slot = it->second->target;
    }
    if (init_env) {
        auto first = run_init_env(allowed);
        if (!returned) return first;
    }
    if (!site) return dispatch(allowed);

    auto event = dispatch(allowed, site->stop_pc);
    auto reject = [&](const char* reason) {
        engine.cancel();
        event.exit.reason = cpu::Reason::fault;
        event.exit.detail = reason;
        return event;
    };
    while (event.exit.reason == cpu::Reason::service && event.exit.trap_pc == site->trap_pc) {
        if (registrations >= site->calls.size()) return reject("unexpected_atexit_call");
        const auto [ret, callback] = site->calls[registrations];
        const auto before = event.exit.state;
        if (!ret || ret >= (1ull << 47) || callback >= (1ull << 47) ||
            startup.targets.contains(ret) || (ret >= site->trap_pc && ret - site->trap_pc < services::atexit_stub.size()) ||
            !services::atexit_call(engine.memory(), before, slot, ret, callback))
            return reject("invalid_atexit_call");

        const auto status = handlers.add(callback, site->allocation_limit);
        engine.set_r11(event.thread, status);
        last_state.r11 = status;
        event = dispatch({}, ret);
        if (event.exit.reason != cpu::Reason::stopped) return event;
        const auto& after = event.exit.state;
        if (after.rip != ret || after.rsp != before.rsp + 8 || after.fs != before.fs ||
            after.rax != status) return reject("invalid_atexit_return");
        ++registrations;
        if (ret == site->stop_pc) break;
        event = dispatch(allowed, site->stop_pc);
    }
    if (event.exit.reason != cpu::Reason::stopped) return event;
    if (event.exit.state.rip != site->stop_pc || registrations != site->calls.size())
        return reject("incomplete_atexit_sequence");
    if (site->normal_exit) return finish_exit(event, *site, cancel);
    if (startup.dt_init) return run_dt_init(event, allowed, startup, cancel);
    event.exit.detail = "before_dt_init";
    return event;
}

// Generated normal exit only. Keep the original session budget and TLS.
// Each callback gets a fresh context and a checked guest return slot.
Event Session::finish_exit(Event event, const AtexitSite& site, std::stop_token cancel) {
    const auto sp = event.exit.state.rsp, fs = event.exit.state.fs;
    auto landing = std::bit_cast<std::array<uint8_t, 8>>(site.landing);
    CallbackStack callbacks;
    while (handlers.size()) {
        // A stop can arrive after the last CPU run, before the next frame exists.
        if (cancel.stop_requested()) {
            event.exit.reason = cpu::Reason::cancelled;
            event.exit.detail = "cancelled";
            return event;
        }
        if (elapsed == max_ticks || deadline_expired())
            return dispatch({}, site.landing);
        const auto callback = handlers.take_last();
        if (callback == site.guard) {
            event.exit.detail = "guarded_exit_callback";
            return event;
        }
        if (callback == site.landing || sp < 8 || sp % 16 ||
            engine.memory().write(sp - 8, landing) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_exit_frame");
        const auto child = cpu::create_constructor(engine, {callback, sp - 8, fs});
        replace_thread(event.thread, child);
        callbacks.push({callback, sp, fs, site.landing});
        event = dispatch({}, site.landing);
        if (event.exit.reason != cpu::Reason::stopped) return event;
        const auto& after = event.exit.state;
        if (event.thread != child || !callbacks.finish(after, [&](const auto& frame) {
                return after.rip == frame.caller;
            }))
            throw std::runtime_error("invalid_callback_return");
        ++completed_callbacks;
    }
    event.exit.detail = "normal_exit";
    return event;
}

void Session::preopen(uint64_t handle, std::vector<uint8_t> data) {
    files.preopen(handle, std::move(data));
}

Event Session::run_services(uint64_t stop) {
    for (;;) {
        auto event = dispatch(read_traps, stop);
        if (event.exit.reason != cpu::Reason::service) return event;
        // Synthetic read ABI only. The guest stub moves R11 to RAX and executes RET.
        const auto& args = event.exit.state;
        auto result = files.read(engine.memory(), args.rdi, args.r11, args.rax);
        engine.set_r11(event.thread, static_cast<uint64_t>(result));
        last_state.r11 = static_cast<uint64_t>(result);
    }
}

void Session::enqueue(unsigned thread) {
    if (std::find(runnable.begin(), runnable.end(), thread) != runnable.end())
        throw std::invalid_argument("duplicate_thread");
    runnable.push_back(thread);
}

void Session::retire(unsigned thread) {
    suspend(thread);
    cpu::release_guest_host(engine, thread);
}

void Session::replace_thread(unsigned from, unsigned to) {
    retire(from);
    enqueue(to);
}

void Session::suspend(unsigned thread) {
    auto it = std::find(runnable.begin(), runnable.end(), thread);
    if (it == runnable.end()) throw std::invalid_argument("unknown_thread");
    if (it < runnable.begin() + next) --next;
    runnable.erase(it);
    if (next == runnable.size()) next = 0;
}

// The synchronous quantum returned ownership before this service ran.
// A suspended worker sleeps on its semaphore until the real wakeup.
// Release its host on retirement, before the guest slot can be reused.
void ThreadWaits::pause(unsigned thread) {
    if (cpu::arm_session_active(session.engine)) session.suspend(thread);
    else session.retire(thread);
    if (session.worker_evidence) session.worker_evidence->park(thread);
}

std::span<const unsigned> ThreadWaits::runnable_threads() const { return session.runnable; }

void ThreadWaits::start_interrupt(unsigned thread, uint64_t sp) {
    interrupted.emplace(thread, Interrupted{sp});
    session.enqueue(thread);
}

void ThreadWaits::finish_interrupt(unsigned thread) {
    const auto it = std::ranges::find_if(sleeping, [&](const Pending& p) {
        return p.event.thread == thread && original(p);
    });
    if (it == sleeping.end()) throw std::runtime_error("missing_interrupted_wait");
    pause(thread);
    // Only an actual wake permits the saved service to return. Its caller
    // and arguments go through the normal retry and validation path.
    if (interrupted.at(thread).notified) {
        waiting.push_back(std::move(*it));
        sleeping.erase(it);
    }
    interrupted.erase(thread);
}

ThreadWaits::Pending ThreadWaits::resume_front() {
    auto pending = std::move(waiting.front());
    waiting.pop_front();
    session.enqueue(pending.event.thread);
    return pending;
}

// AnyPS5 7251c7a8 libkernel/Time/Time.cpp:534. Resume the saved
// service after the interval so the live binding and return are rechecked.
bool ThreadWaits::delay(const Event& event, uint64_t caller, uint64_t micros) {
    if (!micros || saved_caller) return false;
    const auto now = services::GuestClock::steady_now();
    const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(Clock::time_point::max() - now);
    const auto wake = micros > uint64_t(remaining.count()) ? Clock::time_point::max()
                                                          : now + std::chrono::microseconds(micros);
    sleep_until_ready(event, caller, wake);
    return true;
}
Event ThreadWaits::resume_timer() {
    if (!address_timers.empty() && address_timers.begin()->first == first_timer()) {
        const auto id = address_timers.begin()->second;
        const auto it = std::ranges::find_if(sleeping, [&](const Pending& p) {
            return p.event.thread == id && !original(p);
        });
        if (it == sleeping.end()) throw std::runtime_error("missing_timed_address_wait");
        auto pending = std::move(*it);
        sleeping.erase(it);
        address_timers.erase(address_timers.begin());
        session.enqueue(id);
        saved_caller = pending.caller;
        address_expired = true;
        return std::move(pending.event);
    }
    const auto first = timers.begin();
    auto pending = std::move(first->second);
    timers.erase(first);
    session.enqueue(pending.event.thread);
    saved_caller = pending.caller;
    return std::move(pending.event);
}

Event ThreadWaits::next_impl(std::span<const Trap> traps, ServiceIndex* index,
                             cpu::NativeScalarService* scoped) {
    address_expired = false;
    for (;;) {
        if (session.cancelled()) throw std::runtime_error("cancelled");
        if (!has_timer()) break;
        const auto now = Clock::now();
        if (now >= session.current_deadline()) throw std::runtime_error("deadline");
        const auto first = first_timer();
        if (first <= services::GuestClock::steady_at(now)) return resume_timer();
        if (retries || session.has_runnable()) break;
        // Timers use guest time. Cancellation polling and execution limits
        // stay on the host clock, including when every worker is asleep.
        const auto wake = services::GuestClock::host_deadline(first);
        std::this_thread::sleep_until(std::min({wake, session.current_deadline(),
                                                now + std::chrono::milliseconds(10)}));
    }
    saved_caller.reset();
    if (!retries) {
        if (!session.has_runnable()) throw std::runtime_error("scoped_workers_blocked");
        // An ordinary completion can wake or retry a pending import.
        if (handoff_child || !waiting.empty() || !sleeping.empty() || !queue_waits.empty() || has_timer())
            scoped = nullptr;
        return session.dispatch_impl(traps, 0, nullptr, index, nullptr, has_timer() ? this : nullptr, scoped);
    }
    --retries;
    auto pending = resume_front();
    saved_caller = pending.caller;
    return std::move(pending.event);
}
void ThreadWaits::park(const Event& e, uint64_t caller) {
    pause(e.thread);
    waiting.push_back({e, caller});
}
// An unsignalled wait cannot progress on an unrelated service.
// After notification, normal retries still revalidate the saved return,
// guest tokens and mutex ownership before resuming the thread.
void ThreadWaits::sleep_until_ready(const Event& e, uint64_t caller,
                                    std::optional<Clock::time_point> deadline) {
    pause(e.thread);
    if (deadline) timers.emplace(*deadline, Pending{e, caller});
    else sleeping.push_back({e, caller});
}
void ThreadWaits::sleep_on_queue(const Event& e, uint64_t caller) {
    pause(e.thread);
    queue_waits.push_back({e, caller});
}

Event Session::dispatch(std::span<const Trap> allowed, uint64_t stop, const Event* checked_return,
                        ServiceIndex* index, NativeScalarCalls* scalar) {
    return dispatch_impl(allowed, stop, checked_return, index, scalar, nullptr);
}

Event Session::dispatch_impl(std::span<const Trap> allowed, uint64_t stop, const Event* checked_return,
                             ServiceIndex* index, [[maybe_unused]] NativeScalarCalls* scalar, ThreadWaits* timed,
                             [[maybe_unused]] cpu::NativeScalarService* scoped) {
#ifdef PS5_ARM_OUTER_CLOCK
    OuterClock::Scope dispatch_scope(OuterClock::dispatch, checked_return
        ? OuterClock::Kind::checked : OuterClock::Kind::regular);
#endif
    if (index && !allowed.empty()) throw std::invalid_argument("multiple_service_allowlists");
    using cpu::Reason;
    if (runnable.empty()) throw std::logic_error("no_runnable_threads");
#ifdef PS5_ARM_NATIVE_SERVICES
    if (scalar && (checked_return || !fast_service_ret || runnable.size() != 1 ||
                   !trace_counts.empty() || scalar_trace || scoped_slice_sequence))
        scalar = nullptr;
    if (scoped && (!scoped->scoped || runnable.size() != 1 || !trace_counts.empty() ||
                   scalar_trace || scoped_slice_sequence || worker_evidence))
        scoped = nullptr;
#endif
    for (;;) {
        auto thread = runnable[next];
        const bool stopped = cancelled();
        if (stopped || elapsed == max_ticks || deadline_expired()) {
            engine.cancel();
            // Before the first run only the proposed thread is known. After a
            // yield, attribute exhaustion to the context that actually ran.
            return {previous.value_or(thread), {Reason::cancelled, last_state,
                    stopped ? "cancelled" : elapsed == max_ticks ? "dispatch_limit" : "deadline"}};
        }
        // Only cooperative dispatch can deliver a pending import. Recheck
        // after budget exits before charging or rotating another quantum.
        if (timed && timed->first_timer() <= services::GuestClock::steady_now())
            return timed->resume_timer();
        ++elapsed;
        if (previous && *previous != thread) ++changes;
        previous = thread;
        next = (next + 1) % runnable.size();
        const auto started = measured_engine_time ? Clock::now() : Clock::time_point{};
#ifdef PS5_ARM_OUTER_CLOCK
        OuterClock::Scope engine_scope(OuterClock::engine, OuterClock::ns(started));
#endif
        std::optional<cpu::Exit> fast;
        if (checked_return && fast_service_ret && runnable.size() == 1 &&
            checked_return->thread == thread)
            fast = engine.try_checked_service_ret(thread, quantum, deadline, stop, checked_return->exit);
        checked_return = nullptr;
        auto exit = [&] {
            if (fast) return std::move(*fast);
#ifdef PS5_ARM_NATIVE_SERVICES
            if (scoped) {
                // The scoped C3 and caller share one quantum. Reserve that
                // quantum before allowing any irreversible provider effect.
                scoped->max_calls = std::min<uint64_t>(scoped->max_calls, max_ticks - elapsed);
                if (scoped->max_calls)
                    if (auto* native = cpu::native_service_text(engine))
                        return native->run_with_scalar(thread, quantum, deadline, stop, *scoped);
            }
            if (scalar) {
                auto& request = scalar->request;
                // Each trap ends its quantum. Reserve both the checked RET and
                // a fresh caller quantum before allowing any helper effect.
                request.max_calls = (max_ticks - elapsed) / 2;
                request.completed = request.pending_ret = 0;
                if (request.max_calls)
                    return scalar->native.run_with_scalar(thread, quantum, deadline, stop, request);
            }
#endif
            return engine.run(thread, quantum, deadline, stop);
        }();
        if (measured_engine_time) {
            const auto finished = Clock::now();
            *measured_engine_time += finished - started;
            if (engine_interval) engine_interval(thread, finished - started);
#ifdef PS5_ARM_OUTER_CLOCK
            engine_scope.finish(OuterClock::ns(finished), fast.has_value());
#endif
        }
        if (worker_evidence) worker_evidence->dispatch(thread, elapsed, exit.reason == Reason::budget);
        last_state = exit.state;
        if (fast) ++fast_service_returns;
#ifdef PS5_ARM_NATIVE_SERVICES
        if (scoped) {
            if (scoped->completed + bool(scoped->pending_ret) > scoped->max_calls)
                throw std::logic_error("invalid_scalar_budget");
            elapsed += scoped->completed;
            // The provider committed before the return check failed. Let
            // the owner finish validation at C3 even on deadline expiry.
            if (scoped->pending_ret) return {thread, std::move(exit)};
            scoped = nullptr; // never replay a receipt on a budget retry
        }
        if (scalar && (scalar->request.completed || scalar->request.pending_ret)) {
            const auto& request = scalar->request;
            if (request.completed > request.max_calls ||
                (request.pending_ret && request.completed == request.max_calls))
                throw std::logic_error("invalid_scalar_budget");
            const auto calls = unsigned(request.completed);
            elapsed += 2 * calls;
            fast_service_returns += calls;
            main_services += calls;
            continued_calls += calls;
            if (measured_engine_time) {
                scalar->completed += calls;
                scalar->pending += bool(request.pending_ret);
            }
#ifdef PS5_ARM_OUTER_CLOCK
            OuterClock::compiled_returns(calls);
#endif
        }
#endif
        if (exit.reason == Reason::budget) {
            if (scoped_slice_sequence) {
                // The engine exposes a budget, not an instruction retirement
                // count. Sample across rotating workers without a clock read.
                const auto seq = scoped_slice_sequence++;
                if (seq <= 32 || seq % 7 == 0)
                    std::fprintf(stderr, "SCOPED_SLICE seq=%llu thread=%u pc=%llu quantum=%llu\n",
                                 static_cast<unsigned long long>(seq), thread,
                                 static_cast<unsigned long long>(exit.state.rip),
                                 static_cast<unsigned long long>(quantum));
            }
#ifdef PS5_ARM_OUTER_CLOCK
            OuterClock::retry();
#endif
            continue;
        }
        if (exit.reason == Reason::service) {
            const Trap* trap = nullptr;
            if (index) {
                trap = index->find(exit.trap_pc);
            } else {
                const auto found = std::find_if(allowed.begin(), allowed.end(),
                                                [&](Trap t) { return t.pc == exit.trap_pc; });
                if (found != allowed.end()) trap = &*found;
            }
            if (exit.detail != "int3" || !trap) {
                exit.reason = Reason::fault;
                exit.detail = "unknown_service";
            } else if (trap->pc == UINT64_MAX || trap->resume_pc != trap->pc + 1 ||
                       exit.state.rip != trap->resume_pc) {
                exit.reason = Reason::fault;
                exit.detail = "invalid_resume_pc";
            }
        }
        // The adapter polls periodically and can reach a boundary between polls.
        if ((exit.reason == Reason::service || exit.reason == Reason::stopped) &&
            deadline_expired()) {
            exit.reason = Reason::cancelled;
            exit.detail = "deadline";
        }
        if (!trace_counts.empty() && exit.reason == Reason::service) {
            auto hit = trace_counts.find(exit.trap_pc);
            if (hit != trace_counts.end() && ++hit->second == 1)
                std::fprintf(stderr, "SERVICE_FIRST %llx\n", static_cast<unsigned long long>(exit.trap_pc));
        }
        // A failed trap must never resume at the instruction after it.
        if (exit.reason == Reason::fault || exit.reason == Reason::cancelled) engine.cancel();
        return {thread, std::move(exit)};
    }
}
}
