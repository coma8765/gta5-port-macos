#pragma once
#include "scoped_callback.hpp"
#include "scoped_workers.hpp"
#include "runtime/session.hpp"
#include "services/fallback_kernel.hpp"
#include "services/scoped_equeue.hpp"
#include <atomic>
#include <chrono>
#include <thread>
#include <deque>
#include <map>
#include <set>

namespace ps5::runtime::live_profile {
// Adjust only waits expressed in the paused clock domain. Reinsert after
// the scan so each deadline is shifted once, preserving equal-time order.
template<class T, class Matches>
void defer_scoped_timers(std::multimap<std::chrono::steady_clock::time_point,T>& timers,
                         std::chrono::steady_clock::time_point begin,
                         std::chrono::steady_clock::time_point end, Matches matches) {
    if (end <= begin) return;
    const auto elapsed = end - begin;
    std::multimap<std::chrono::steady_clock::time_point,T> shifted;
    for (auto it = timers.upper_bound(begin); it != timers.end();) {
        auto current = it++;
        if (!matches(current->second)) continue;
        auto node = timers.extract(current);
        const auto latest = std::chrono::steady_clock::time_point::max();
        node.key() = node.key() > latest - elapsed ? latest : node.key() + elapsed;
        shifted.insert(std::move(node));
    }
    timers.merge(shifted);
}

// A blocked service remains stopped immediately after INT3. Retry its saved
// event only after another thread makes progress, before executing the RET.
class ScopedSchedule {
    struct Pending { Event event; uint64_t caller; };
    struct Context {
        ScopedWorkers::Worker worker;
        ScopedCallbacks bridge;
        std::optional<uint64_t> result;
        std::optional<uint64_t> joining_fs;
        bool joined{};
        uint64_t error_slot{};
    };
    Session& session;
    services::FallbackKernel& kernel;
    std::map<unsigned, Context> contexts;
    std::deque<Pending> waiting, sleeping, queue_waits;
    using Clock = std::chrono::steady_clock;
    std::multimap<Clock::time_point, Pending> timers;
    size_t retries{};
    std::optional<uint64_t> saved_caller;
    bool selected_queue_timer{};
public:
    ScopedSchedule(Session& s, services::FallbackKernel& k, ScopedWorkers::Worker main,
                   const ScopedCallbacks& initial, uint64_t error_slot) : session(s), kernel(k) {
        auto& c = contexts[main.thread];
        c.worker = main;
        c.bridge.inherit_slots(initial);
        c.error_slot = error_slot;
    }
    template<class A> void checkpoint(A& ar) {
        const auto runnable = session.checkpoint_scoped_dispatch(ar);
        const auto main = contexts.begin()->first;
        size_t count = contexts.size();
        ar(count);
        if (!count || count > ScopedWorkers::max_workers + 1)
            throw std::runtime_error("checkpoint_context_count");

        // Contexts own non-copyable callback bridges. Rebind each one to
        // fresh guest memory before restoring its active callback frames.
        std::set<unsigned> active;
        auto context = [&](Context& c) {
            ar(c.worker, c.bridge, c.result, c.joining_fs, c.joined, c.error_slot);
            if (!c.result) active.insert(c.worker.thread);
        };
        if (ar.loading()) {
            ScopedCallbacks initial;
            initial.inherit_slots(contexts.at(main).bridge);
            contexts.clear();
            for (size_t i = 0; i < count; ++i) {
                unsigned id{};
                ar(id);
                auto [it, added] = contexts.try_emplace(id);
                it->second.bridge.inherit_slots(initial);
                context(it->second);
                if (!added || it->second.worker.thread != id)
                    throw std::runtime_error("checkpoint_thread_id");
            }
            if (!contexts.contains(main)) throw std::runtime_error("checkpoint_main_thread");
        } else {
            for (auto& [id, c] : contexts) {
                auto thread = id;
                ar(thread);
                context(c);
            }
        }

        ar(waiting, sleeping, queue_waits, timers, retries, saved_caller);
        if (retries > waiting.size()) throw std::runtime_error("checkpoint_wait_count");

        // Each unfinished worker is runnable or owns one pending import.
        for (auto id : runnable)
            if (!active.erase(id)) throw std::runtime_error("checkpoint_runnable_thread");
        auto validate_pending = [&](const Pending& p) {
            const auto& e = p.event;
            if (!active.erase(e.thread) || contexts.at(e.thread).worker.fs != e.exit.state.fs ||
                e.exit.reason != cpu::Reason::service || e.exit.detail != "int3" ||
                e.exit.state.rip != e.exit.trap_pc + 1)
                throw std::runtime_error("checkpoint_pending_import");
        };
        for (const auto* queue : {&waiting, &sleeping, &queue_waits})
            for (const auto& p : *queue) validate_pending(p);
        for (const auto& [when, p] : timers) validate_pending(p);
        if (!active.empty()) throw std::runtime_error("checkpoint_missing_thread");
    }

    void start(ScopedWorkers::Worker worker, const ScopedCallbacks& initial, uint64_t base, uint64_t selected = 0) {
        kernel.register_thread(worker.fs, worker.policy, worker.priority, selected);
        auto& c = contexts.try_emplace(worker.thread).first->second;
        c.worker = worker;
        c.bridge.inherit_slots(initial);
        c.error_slot = base + (contexts.size() - 1) * 4;
        session.enqueue(worker.thread);
    }
    auto& select(const Event& event) {
        auto& c = contexts.at(event.thread);
        if (event.exit.state.fs != c.worker.fs) throw std::runtime_error("invalid_scoped_fs");
        kernel.select_thread(c.worker.fs);
        return c;
    }
    // AnyPS5 7251c7a8 libkernel/Time/Time.cpp:534. Resume the saved
    // service after the interval so the live binding and return are rechecked.
    bool delay(const Event& event, uint64_t caller, uint32_t micros) {
        if (!micros || saved_caller) return false;
        session.retire(event.thread);
        timers.emplace(Clock::now() + std::chrono::microseconds(micros), Pending{event, caller});
        return true;
    }
    void defer_counter_waits(Clock::time_point begin, Clock::time_point end, auto matches) {
        defer_scoped_timers(timers, begin, end, [&](const Pending& p) {
            return matches(p.event.exit.trap_pc);
        });
    }
    bool resuming_queue_timer() const { return selected_queue_timer; }

    // Older saves parked finite waits on generic retries without recording a
    // deadline. A selected generic retry also had a saved caller. Neither
    // case proves expiry, so require an earlier checkpoint in those cases.
    void restore_queue_waits(const std::optional<Event>& pending, uint64_t pc) {
        selected_queue_timer = false;
        auto finite = [pc](const Event& e) {
            return e.exit.trap_pc == pc && e.exit.state.r8;
        };
        for (const auto* queue : {&waiting, &sleeping, &queue_waits})
            for (const auto& p : *queue)
                if (finite(p.event)) throw std::runtime_error("checkpoint_missing_equeue_deadline");
        if (pending && finite(*pending) && saved_caller)
            throw std::runtime_error("checkpoint_missing_equeue_deadline");
    }

    // A before-import save can intervene between selection and dispatch.
    // Put a selected wait first among due timers, preserving its provenance
    // without changing the archive format or the guest's register state.
    void save_queue_wait(std::optional<Event>& pending) {
        if (!pending || !selected_queue_timer) return;
        session.retire(pending->thread);
        timers.emplace_hint(timers.begin(), Clock::time_point{}, Pending{std::move(*pending), *saved_caller});
        pending.reset();
        saved_caller.reset();
        selected_queue_timer = false;
    }

    Event next(std::span<const Trap> traps, const std::atomic_bool* interrupted = nullptr,
               const services::ScopedEqueue* queues = nullptr, uint64_t wait_pc = 0) {
        saved_caller.reset();
        selected_queue_timer = false;
        while (!timers.empty()) {
            if (interrupted && *interrupted) throw std::runtime_error("cancelled");
            const auto now = Clock::now();
            if (now >= session.current_deadline()) throw std::runtime_error("deadline");
            // Select only one ready waiter. Other waiters on the same queue
            // keep their original deadlines if this one consumes the event.
            const auto first = std::find_if(timers.begin(), timers.end(), [&](const auto& item) {
                const auto& exit = item.second.event.exit;
                return item.first <= now || (queues && exit.trap_pc == wait_pc &&
                    queues->can_resume(exit.state.rdi));
            });
            if (first != timers.end()) {
                auto pending = std::move(first->second);
                timers.erase(first);
                session.enqueue(pending.event.thread);
                saved_caller = pending.caller;
                selected_queue_timer = queues && pending.event.exit.trap_pc == wait_pc &&
                    pending.event.exit.state.r8;
                return std::move(pending.event);
            }
            if (retries || session.has_runnable()) break;
            std::this_thread::sleep_until(std::min({timers.begin()->first, session.current_deadline(),
                                                    now + std::chrono::milliseconds(10)}));
        }
        if (!retries) {
            if (!session.has_runnable()) throw std::runtime_error("scoped_workers_blocked");
            return session.dispatch(traps);
        }
        --retries;
        auto pending = std::move(waiting.front());
        waiting.pop_front();
        session.enqueue(pending.event.thread);
        saved_caller = pending.caller;
        return std::move(pending.event);
    }
    void validate(uint64_t caller) const {
        if (saved_caller && caller != *saved_caller) throw std::runtime_error("changed_scoped_return");
    }
    void park(const Event& e, uint64_t caller) {
        session.retire(e.thread);
        waiting.push_back({e, caller});
    }
    // An unsignalled wait cannot progress on an unrelated service.
    // After notification, normal retries still revalidate the saved return,
    // guest tokens and mutex ownership before resuming the thread.
    void sleep_until_ready(const Event& e, uint64_t caller,
                            std::optional<Clock::time_point> deadline = {}) {
        session.retire(e.thread);
        if (deadline) timers.emplace(*deadline, Pending{e, caller});
        else sleeping.push_back({e, caller});
    }
    template<class Ready> void notify_sleepers(Ready ready) {
        for (auto it = timers.begin(); it != timers.end();) {
            if (!ready(it->second.event.exit.state.fs)) {
                ++it;
                continue;
            }
            waiting.push_back(std::move(it->second));
            it = timers.erase(it);
        }
        for (auto it = sleeping.begin(); it != sleeping.end();) {
            if (!ready(it->event.exit.state.fs)) {
                ++it;
                continue;
            }
            waiting.push_back(std::move(*it));
            it = sleeping.erase(it);
        }
    }
    void sleep_on_queue(const Event& e, uint64_t caller) {
        session.retire(e.thread);
        queue_waits.push_back({e, caller});
    }
    void notify_queues(const services::ScopedEqueue& queues) {
        for (auto it = queue_waits.begin(); it != queue_waits.end();) {
            if (!queues.can_resume(it->event.exit.state.rdi)) {
                ++it;
                continue;
            }
            waiting.push_back(std::move(*it));
            it = queue_waits.erase(it);
        }
    }
    void wake() { retries = waiting.size(); }
    void finish(unsigned thread, uint64_t value) {
        auto& c = contexts.at(thread);
        if (c.bridge.active()) throw std::runtime_error("worker_callback_active");
        kernel.retire_thread(c.worker.fs);
        session.retire(thread);
        c.result = value;
        wake();
    }
    uint32_t join(cpu::GuestMemory& memory, uint64_t self, uint64_t fs, uint64_t output) {
        // AnyPS5 7251c7a8 Pthread/src/Thread.cpp:1558-1622. A parked
        // joiner retains its claim through wakeup and result publication.
        if (!fs) return 22;
        if (fs == self) return 11;
        for (auto& [id, c] : contexts) {
            if (c.worker.fs != fs) continue;
            if (c.worker.detached) return 22;
            if (c.joined) return 3;
            if (c.joining_fs && *c.joining_fs != self) return 45;
            if (!c.result) {
                c.joining_fs = self;
                throw std::runtime_error("scoped_join_wait");
            }
            // The thread has already been joined even when copyout fails.
            c.joining_fs.reset();
            c.joined = true;
            if (output && memory.write(output, std::bit_cast<std::array<uint8_t, 8>>(*c.result)) !=
                          cpu::CopyResult::ok) return 14;
            return 0;
        }
        return 3;
    }
};
}
