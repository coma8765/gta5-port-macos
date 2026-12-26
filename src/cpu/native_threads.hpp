#pragma once
#include "ps5/cpu.hpp"
#include <exception>
#include <semaphore>
#include <thread>
#include <utility>

namespace ps5::cpu::arm_native {

// CheckedEngine is single-owner. The session hands the whole CPU quantum
// to one persistent host at a time. The caller is parked until the worker
// publishes its result, including when an exception leaves the quantum.
// Only Engine::cancel() may race this handoff, via its existing atomic.
class Worker {
    std::binary_semaphore ready{0}, done{0};
    void* job{};
    void (*execute)(void*){};
    std::exception_ptr error;
    std::thread host;

    void loop() {
        for (;;) {
            ready.acquire();
            if (!execute) return;
            try {
                execute(job);
            } catch (...) {
                error = std::current_exception();
            }
            done.release();
        }
    }
public:
    Worker() : host([this] { loop(); }) {}
    ~Worker() {
        execute = nullptr;
        ready.release();
        host.join();
    }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    template<class Fn> void invoke(Fn& fn) {
        job = &fn;
        execute = [](void* p) { (*static_cast<Fn*>(p))(); };
        ready.release();
        done.acquire();
        job = nullptr;
        if (error) {
            auto e = std::move(error);
            error = nullptr;
            std::rethrow_exception(e);
        }
    }
};

struct Stats {
    unsigned workers{}, active_workers{};
    uint64_t handoffs{}, gpu_owner_runs{};
};

// Internal diagnostics, intentionally outside the Engine ABI.
Stats thread_stats(Engine&);
}
