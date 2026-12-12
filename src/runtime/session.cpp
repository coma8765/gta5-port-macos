#include "runtime/session.hpp"

#include <algorithm>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace ps5::runtime {
using Clock = std::chrono::steady_clock;

Session::Session(cpu::Engine& engine, std::span<const unsigned> threads, uint64_t quantum,
                 unsigned max_ticks, Clock::time_point deadline, bool requires_parallel)
    : engine(engine), runnable(threads.begin(), threads.end()), quantum(quantum),
      max_ticks(max_ticks), deadline(deadline) {
    if (requires_parallel) throw std::runtime_error("parallel_unsupported");
    if (threads.empty() || !quantum) throw std::invalid_argument("invalid_schedule");
    if (std::unordered_set<unsigned>(threads.begin(), threads.end()).size() != threads.size())
        throw std::invalid_argument("duplicate_thread");
}

void Session::retire(unsigned thread) {
    auto it = std::find(runnable.begin(), runnable.end(), thread);
    if (it == runnable.end()) throw std::invalid_argument("unknown_thread");
    if (it < runnable.begin() + next) --next;
    runnable.erase(it);
    if (next == runnable.size()) next = 0;
}

Event Session::dispatch(std::span<const Trap> allowed, uint64_t stop) {
    using cpu::Reason;
    if (runnable.empty()) throw std::logic_error("no_runnable_threads");
    for (;;) {
        auto thread = runnable[next];
        if (elapsed == max_ticks || Clock::now() >= deadline) {
            engine.cancel();
            // Before the first run only the proposed thread is known. After a
            // yield, attribute exhaustion to the context that actually ran.
            return {previous.value_or(thread), {Reason::cancelled, last_state,
                    elapsed == max_ticks ? "dispatch_limit" : "deadline"}};
        }
        ++elapsed;
        if (previous && *previous != thread) ++changes;
        previous = thread;
        next = (next + 1) % runnable.size();
        auto exit = engine.run(thread, quantum, deadline, stop);
        last_state = exit.state;
        if (exit.reason == Reason::budget) continue;
        if (exit.reason == Reason::service) {
            auto trap = std::find_if(allowed.begin(), allowed.end(),
                                     [&](Trap t) { return t.pc == exit.trap_pc; });
            if (exit.detail != "int3" || trap == allowed.end()) {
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
            Clock::now() >= deadline) {
            exit.reason = Reason::cancelled;
            exit.detail = "deadline";
        }
        // A failed trap must never resume at the instruction after it.
        if (exit.reason == Reason::fault || exit.reason == Reason::cancelled) engine.cancel();
        return {thread, std::move(exit)};
    }
}
}
