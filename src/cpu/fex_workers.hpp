#pragma once
#include "ps5/cpu.hpp"
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <future>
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
        std::mutex mutex;
        std::condition_variable changed;
        std::packaged_task<Exit()> task;
        std::packaged_task<void()> publish;
        bool stopping{}, done{};
        std::thread host{[this] {
            std::unique_lock lock(mutex);
            for (;;) {
                changed.wait(lock, [&] { return stopping || task.valid(); });
                if (stopping) return;
                auto work = std::move(task);
                lock.unlock();
                work();
                lock.lock();
                done = true;
                changed.notify_one();
            }
        }};
        ~Lane() {
            {
                std::lock_guard lock(mutex);
                stopping = true;
            }
            changed.notify_one();
            host.join();
        }
        Exit invoke(std::packaged_task<Exit()> job) {
            auto result = job.get_future();
            std::unique_lock lock(mutex);
            done = false;
            task = std::move(job);
            changed.notify_one();
            for (;;) {
                changed.wait(lock, [&] { return done || publish.valid(); });
                if (done) break;
                auto callback = std::move(publish);
                lock.unlock();
                callback();
                lock.lock();
            }
            return result.get();
        }
        void on_owner(std::function<void()> callback) {
            std::packaged_task<void()> request(std::move(callback));
            auto result = request.get_future();
            {
                std::lock_guard lock(mutex);
                publish = std::move(request);
            }
            changed.notify_one();
            result.get();
        }
    };
    struct Guest {
        std::unique_ptr<Lane> lane;
        uint64_t host{}, visits{};
    };
    std::map<unsigned, Guest> guests;
    Guest* first{};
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
        auto& guest = guests[id];
        if (!first) first = &guest;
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
        return active->invoke(std::packaged_task<Exit()>(visit));
    }
};
}
