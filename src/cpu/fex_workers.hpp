#pragma once
#include "ps5/cpu.hpp"
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <map>
#include <mutex>
#include <pthread.h>
#include <thread>

namespace ps5::cpu {

// The caller keeps the first guest. A secondary guest owns a persistent
// lane, but receives the single engine only for the duration of run().
// A callback transfers ownership back to the waiting caller synchronously.
class FexWorkers {
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    struct Lane {
        // A synchronous one-slot mailbox. Only the current phase owner
        // accesses the shared payload. Release/acquire transfers ownership.
        enum Phase : unsigned { idle, running, publishing, published, stop };
        std::atomic<unsigned> phase{idle};
        void* context{};
        Exit (*execute)(void*){};
        std::function<void()>* callback{};
        std::exception_ptr failure;
        Exit result{};
        Clock::duration work{};

        void signal(Phase next) {
            phase.store(next, std::memory_order_release);
            phase.notify_one();
        }
        std::thread host{[this] {
            for (;;) {
                phase.wait(idle, std::memory_order_acquire);
                if (phase.load(std::memory_order_relaxed) == stop) return;
                auto start = Clock::now();
                try { result = execute(context); }
                catch (...) { failure = std::current_exception(); }
                work = Clock::now() - start;
                signal(idle);
            }
        }};
        ~Lane() {
            signal(stop);
            host.join();
        }
        template<class F>
        Exit invoke(F& job) {
            context = &job;
            execute = [](void* ptr) { return (*static_cast<F*>(ptr))(); };
            failure = nullptr;
            signal(running);
            for (;;) {
                auto state = phase.load(std::memory_order_acquire);
                if (state == idle) break;
                if (state == publishing) {
                    try { (*callback)(); }
                    catch (...) { failure = std::current_exception(); }
                    signal(published);
                } else {
                    phase.wait(state, std::memory_order_acquire);
                }
            }
            if (failure) std::rethrow_exception(failure);
            return std::move(result);
        }
        void on_owner(std::function<void()> cb) {
            callback = &cb;
            signal(publishing);
            phase.wait(publishing, std::memory_order_acquire);
            signal(running);
            if (failure) std::rethrow_exception(failure);
        }
    };
    struct Guest {
        std::unique_ptr<Lane> lane;
        uint64_t host{}, visits{};
    };
    std::map<unsigned, Guest> guests;
    Guest* first{};
    unsigned primary{};
    Clock::duration handoff{};
    Lane* active{};
    uint64_t inline_runs{}, handed{}, arms{}, expirations{};
    Time limit{Time::max()};
    std::mutex mutex;
    std::condition_variable changed;
    bool stopping{};
    std::atomic<bool> elapsed{};
    std::thread timer{[this] {
        std::unique_lock lock(mutex);
        while (!stopping) {
            const auto until = limit;
            auto reset = [&] { return stopping || limit != until; };
            if (until == Time::max() || elapsed.load(std::memory_order_relaxed)) {
                changed.wait(lock, reset);
            } else if (!changed.wait_until(lock, until, reset)) {
                elapsed.store(true, std::memory_order_release);
                ++expirations;
            }
        }
    }};

public:
    ~FexWorkers() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        changed.notify_one();
        timer.join();
        for (auto& [id, g] : guests)
            std::fprintf(stderr, "FEX_WORKER_ID guest=%u host=%llu visits=%llu\n", id,
                         (unsigned long long)g.host, (unsigned long long)g.visits);
        std::fprintf(stderr, "FEX_THREAD_WORKERS guests=%zu inline=%llu handed=%llu arms=%llu expired=%llu\n",
                     guests.size(), (unsigned long long)inline_runs, (unsigned long long)handed,
                     (unsigned long long)arms, (unsigned long long)expirations);
    }
    void frame(uint64_t sequence) const {
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(handoff).count();
        std::fprintf(stderr, "FEX_WORKER_FRAME %llu %llu %llu %lld\n",
                     (unsigned long long)sequence, (unsigned long long)inline_runs,
                     (unsigned long long)handed, (long long)ns);
    }
    const std::atomic<bool>* expired() const { return &elapsed; }
    void retire(std::function<void()> callback) {
        if (active && std::this_thread::get_id() == active->host.get_id())
            active->on_owner(std::move(callback));
        else callback();
    }
    template<class F>
    Exit run(unsigned id, bool owner_call, Time deadline, F execute) {
        if (active) throw std::logic_error("recursive_fex_worker_dispatch");
        // The only writer is the serialized caller. The timer only reads
        // limit under the mutex, including when publishing expiry.
        if (deadline != limit) {
            {
                std::lock_guard lock(mutex);
                elapsed.store(false, std::memory_order_release);
                limit = deadline;
                ++arms;
            }
            changed.notify_one();
        }
        if (owner_call) return execute();
        if (first && id == primary) {
            ++inline_runs;
            ++first->visits;
            return execute();
        }
        auto& guest = guests[id];
        if (!first) {
            first = &guest;
            primary = id;
        }
        auto visit = [&] {
            if (!guest.visits++) pthread_threadid_np(nullptr, &guest.host);
            return execute();
        };
        if (&guest == first) {
            ++inline_runs;
            return visit();
        }
        if (!guest.lane) guest.lane = std::make_unique<Lane>();
        ++handed;
        struct Reset { Lane*& slot; ~Reset() { slot = nullptr; } } reset{active};
        active = guest.lane.get();
        auto start = Clock::now();
        auto result = active->invoke(visit);
        handoff += Clock::now() - start - active->work;
        return result;
    }
};
}
