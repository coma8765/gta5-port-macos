#pragma once
#include "ps5/cpu.hpp"
#include "services/guest_clock.hpp"
#include <algorithm>
#include <span>
#include <chrono>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

namespace ps5::cpu { struct NativeScalarService; }
namespace ps5::runtime {
struct Trap {
    uint64_t pc, resume_pc;
};

struct Event {
    unsigned thread;
    cpu::Exit exit;
};

class Session;
class ServiceIndex;
// A stopped import belongs to exactly one session. Serialized handoffs
// resume it directly, cooperative waits retry it after notification.
class ThreadWaits {
    friend class Session;
    struct Pending { Event event; uint64_t caller; };
    Session& session;
    std::deque<Pending> waiting, sleeping, queue_waits;
    // A temporarily runnable handler still owns its original position in
    // the address wait queue. Nested waits use a different stack frame.
    struct Interrupted { uint64_t sp; bool notified{}; };
    std::map<unsigned, Interrupted> interrupted;
    bool original(const Pending& p) const {
        const auto it = interrupted.find(p.event.thread);
        return it != interrupted.end() && it->second.sp == p.event.exit.state.rsp;
    }
    void start_interrupt(unsigned thread, uint64_t sp);
    using Clock = std::chrono::steady_clock;
    std::multimap<Clock::time_point, Pending> timers;
    // A directed handoff can only be completed by the selected child.
    std::optional<unsigned> handoff_child;
    size_t retries{};
    std::optional<uint64_t> saved_caller;
    explicit ThreadWaits(Session& owner) : session(owner) {}
    void pause(unsigned thread);
    bool owns_parent(unsigned thread) const {
        return handoff_child && !waiting.empty() && waiting.front().event.thread == thread;
    }
    Pending resume_front();
    Event resume_timer();
    Event next_impl(std::span<const Trap>, ServiceIndex*, cpu::NativeScalarService* = nullptr);
    std::span<const unsigned> runnable_threads() const;
public:
    ThreadWaits(const ThreadWaits&) = delete;
    ThreadWaits& operator=(const ThreadWaits&) = delete;

    template<class A> void checkpoint(A& ar, std::set<unsigned>& active, auto fs) {
        if (!interrupted.empty()) throw std::runtime_error("checkpoint_interrupted_wait");
        ar(waiting, sleeping, queue_waits, timers, retries, saved_caller);
        if (retries > waiting.size()) throw std::runtime_error("checkpoint_wait_count");

        // Each unfinished worker is runnable or owns one pending import.
        for (auto id : runnable_threads())
            if (!active.erase(id)) throw std::runtime_error("checkpoint_runnable_thread");
        auto validate_pending = [&](const Pending& p) {
            const auto& e = p.event;
            if (!active.erase(e.thread) || fs(e.thread) != e.exit.state.fs ||
                e.exit.reason != cpu::Reason::service || e.exit.detail != "int3" ||
                e.exit.state.rip != e.exit.trap_pc + 1)
                throw std::runtime_error("checkpoint_pending_import");
        };
        for (const auto* queue : {&waiting, &sleeping, &queue_waits})
            for (const auto& p : *queue) validate_pending(p);
        for (const auto& [when, p] : timers) validate_pending(p);
        if (!active.empty()) throw std::runtime_error("checkpoint_missing_thread");
    }

    bool delay(const Event&, uint64_t caller, uint64_t micros);
    Event next(std::span<const Trap> traps) { return next_impl(traps, nullptr); }
    Event next(ServiceIndex& index, cpu::NativeScalarService* scalar = nullptr) {
        return next_impl({}, &index, scalar);
    }
    uint32_t serialized_wait(const Event& event, uint64_t caller, auto&& attempt) {
        // Directed handoffs keep the parent suspended. Only the current
        // import may resume here, never dispatch another guest recursively.
        const auto active = runnable_threads();
        if (active.size() != 1 || active.front() != event.thread || retries || !timers.empty() || saved_caller)
            throw std::runtime_error("invalid_serialized_wait");
        if (auto result = attempt()) return *result;
        const auto resumed = next({});
        validate(caller);
        if (resumed.thread != event.thread || resumed.exit.trap_pc != event.exit.trap_pc)
            throw std::runtime_error("changed_serialized_wait");
        auto result = attempt();
        saved_caller.reset();
        if (!result) throw std::runtime_error("incomplete_serialized_wait");
        return *result;
    }
    void park(const Event&, uint64_t caller);
    void sleep_until_ready(const Event&, uint64_t caller, std::optional<Clock::time_point> deadline = {});
    bool sleep_until(const Event& event, uint64_t caller, auto deadline) {
        if (saved_caller) return false;
        const auto when = deadline();
        if (when <= services::GuestClock::steady_now()) return false;
        sleep_until_ready(event, caller, when);
        return true;
    }
    void sleep_on_queue(const Event&, uint64_t caller);
    void validate(uint64_t caller) const {
        if (saved_caller && caller != *saved_caller) throw std::runtime_error("changed_scoped_return");
    }
    bool resumed() const { return saved_caller.has_value(); }

    bool runnable_for_signal(unsigned thread) const {
        return !handoff_child && !interrupted.contains(thread) &&
               std::ranges::find(runnable_threads(), thread) != runnable_threads().end();
    }

    void interrupt_wait(unsigned thread, auto&& prepare) {
        const auto it = std::ranges::find_if(sleeping, [=](const Pending& p) { return p.event.thread == thread; });
        if (it == sleeping.end() || handoff_child || interrupted.contains(thread))
            throw std::runtime_error("unsupported_guest_signal_target");
        prepare(it->event, it->caller);
        start_interrupt(thread, it->event.exit.state.rsp);
    }
    void finish_interrupt(unsigned thread);

    // Address waits already retain their service and arguments in sleeping.
    // Move at most count matching events, in queue order, to the retry list.
    size_t notify_address(uint64_t trap, uint64_t address, size_t count) {
        size_t moved = 0;
        for (auto it = sleeping.begin(); it != sleeping.end() && moved < count;) {
            const auto& exit = it->event.exit;
            if (exit.trap_pc != trap || exit.state.rdi != address) {
                ++it;
                continue;
            }
            if (original(*it)) {
                auto& flag = interrupted.at(it->event.thread).notified;
                if (!flag) ++moved;
                flag = true;
                ++it;
                continue;
            }
            waiting.push_back(std::move(*it));
            it = sleeping.erase(it);
            ++moved;
        }
        return moved;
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
            if (original(*it) || !ready(it->event.exit.state.fs)) {
                ++it;
                continue;
            }
            waiting.push_back(std::move(*it));
            it = sleeping.erase(it);
        }
    }
    void notify_queues(const auto& queues) {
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
    void wake() { if (!handoff_child) retries = waiting.size(); }
};
}
