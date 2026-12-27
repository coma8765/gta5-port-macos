#pragma once
#include "scoped_callback.hpp"
#include "scoped_workers.hpp"
#include "runtime/session.hpp"
#include "services/fallback_kernel.hpp"
#include "services/guest_clock.hpp"
#include "services/scoped_equeue.hpp"
#include <atomic>
#include <chrono>
#include <thread>
#include <deque>
#include <map>
#include <set>

namespace ps5::runtime::live_profile {
// A blocked service remains stopped immediately after INT3. Retry its saved
// event only after another thread makes progress, before executing the RET.
class ScopedSchedule {
    struct Pending { Event event; uint64_t caller; };
    struct Context {
        ScopedWorkers::Worker worker;
        ScopedCallbacks bridge;
        ScopedThreadExit exits;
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
            ar(c.worker, c.bridge, c.exits, c.result, c.joining_fs, c.joined, c.error_slot);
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

    // The live launcher creates the main thread first and one CPU slot per
    // guarded stack. Recheck this relationship before relying on checkpoint
    // metadata to unmap any retired stack or TLS.
    void validate_slots(const ScopedWorkers& workers, unsigned main, uint64_t errno_base,
                        uint64_t started, uint64_t exited) const {
        auto require = [](bool ok) {
            if (!ok) throw std::runtime_error("checkpoint_worker_identity");
        };
        require(started == workers.created && exited <= started &&
                contexts.size() == 1 + std::min(workers.created, ScopedWorkers::max_workers));
        std::set<uint64_t> identities;
        uint64_t alive{};
        for (const auto& [id, c] : contexts) {
            c.exits.validate(workers.image);
            require(!c.result || !c.exits.size());
            const auto& w = c.worker;
            require(id >= main && id - main < contexts.size() &&
                    c.error_slot == errno_base + 4 * (id - main) && identities.insert(w.fs).second);
            if (id == main) {
                require(!c.result && !c.joined && !c.joining_fs);
                continue;
            }
            const auto base = workers.arena + (id - main - 1) * workers.stride;
            const bool original = w.fs == base + workers.stride - 2 * page;
            const auto first = workers.next_fs(workers.max_workers);
            const bool recycled = workers.created > workers.max_workers && w.fs >= first &&
                                  w.fs < workers.next_fs(workers.created) &&
                                  (w.fs - first) % workers.tls_stride == 0;
            require((original || recycled) && w.bottom == base + workers.guard_size &&
                    w.top > w.bottom && w.top - w.bottom <= workers.max_stack &&
                    w.top % workers.guard_size == 0);
            require(!c.joined || (c.result && !w.detached && !c.joining_fs));
            require(!c.result || !c.bridge.active());
            alive += !c.result;
        }
        require(alive == started - exited);
        if (workers.created > workers.max_workers)
            require(identities.contains(workers.next_fs(workers.created - 1)));
    }

    void start(ScopedWorkers::Worker worker, const ScopedCallbacks& initial, uint64_t base, uint64_t selected = 0) {
        kernel.register_thread(worker.fs, worker.policy, worker.priority, selected);
        auto [it, inserted] = contexts.try_emplace(worker.thread);
        if (!inserted) throw std::runtime_error("duplicate_scoped_worker");
        auto& c = it->second;
        c.worker = worker;
        c.bridge.inherit_slots(initial);
        c.error_slot = base + (contexts.size() - 1) * 4;
        session.enqueue(worker.thread);
    }
    // Retirement removes the thread from the runnable queue. Only detached
    // exits and consumed joins are eligible. A pending join owns its result
    // through wakeup, so even an exited joinable worker cannot be stolen.
    uint32_t create(ScopedWorkers& workers, const services::ScopedThreadAttrs& attrs,
                    const cpu::Registers& regs, bool named, bool use_affinity,
                    const ScopedCallbacks& initial, uint64_t errno_base) {
        auto candidate = contexts.end();
        if (workers.created >= ScopedWorkers::max_workers) {
            candidate = std::find_if(contexts.begin(), contexts.end(), [](const auto& item) {
                const auto& c = item.second;
                return c.result && (c.joined || c.worker.detached) && !c.joining_fs && !c.bridge.active();
            });
        }
        ScopedWorkers::Worker child{};
        uint64_t selected{};
        auto error = workers.create_impl(attrs, regs, named, child, use_affinity ? &selected : nullptr,
                                          candidate == contexts.end() ? nullptr : &candidate->second.worker);
        if (error) return error;
        if (candidate == contexts.end()) {
            start(child, initial, errno_base, selected);
        } else {
            const auto slot = candidate->second.error_slot;
            contexts.erase(candidate);
            if (workers.engine.memory().write(slot, std::array<uint8_t, 4>{}) != cpu::CopyResult::ok)
                throw std::runtime_error("worker_errno_reset_failed");
            start(child, initial, errno_base, selected);
            contexts.at(child.thread).error_slot = slot;
        }
        return 0;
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
        timers.emplace(services::GuestClock::steady_now() + std::chrono::microseconds(micros), Pending{event, caller});
        return true;
    }
    Event next(std::span<const Trap> traps, const std::atomic_bool* interrupted = nullptr) {
        saved_caller.reset();
        while (!timers.empty()) {
            if (interrupted && *interrupted) throw std::runtime_error("cancelled");
            const auto now = Clock::now();
            if (now >= session.current_deadline()) throw std::runtime_error("deadline");
            const auto first = timers.begin();
            if (first->first <= services::GuestClock::steady_at(now)) {
                auto pending = std::move(first->second);
                timers.erase(first);
                session.enqueue(pending.event.thread);
                saved_caller = pending.caller;
                return std::move(pending.event);
            }
            if (retries || session.has_runnable()) break;
            // Timers use guest time. Cancellation polling and execution limits
            // stay on the host clock, including when every worker is asleep.
            const auto wake = services::GuestClock::host_deadline(first->first);
            std::this_thread::sleep_until(std::min({wake, session.current_deadline(),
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
    const ScopedWorkers::Worker* live_worker(uint64_t fs) const {
        for (const auto& [id, context] : contexts)
            if (!context.result && context.worker.fs == fs) return &context.worker;
        return nullptr;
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
        if (queues.has_timed_waits())
            notify_sleepers([&](uint64_t fs) { return queues.timed_ready(fs); });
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
        if (c.exits.active() || c.exits.size()) throw std::runtime_error("worker_destructors_pending");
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
