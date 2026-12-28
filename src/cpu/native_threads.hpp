#pragma once
#include "ps5/cpu.hpp"
#include <exception>
#include <semaphore>
#include <thread>
#include <utility>

namespace ps5::cpu::arm_native {

// CheckedEngine is single-owner. The session hands the whole CPU quantum
// to one persistent host at a time. ready transfers ownership to the host,
// done to the caller. A nonempty request borrows the caller synchronously
// before the final done. Only the running side may touch shared state.
// Only Engine::cancel() may race this handoff, via its existing atomic.
class Worker {
    std::binary_semaphore ready{0}, done{0};
    struct Task {
        void* data{};
        void (*execute)(void*){};

        template<class Fn> static Task bind(Fn& fn) {
            return {&fn, [](void* p) { (*static_cast<Fn*>(p))(); }};
        }
    };
    Task job, request;
    std::exception_ptr error;
    std::thread host;

    void run(Task task) noexcept {
        try {
            task.execute(task.data);
        } catch (...) {
            error = std::current_exception();
        }
    }

    void check_error() {
        if (error) std::rethrow_exception(std::exchange(error, nullptr));
    }

    void loop() {
        for (;;) {
            ready.acquire();
            if (!job.execute) return;
            run(job);
            done.release();
        }
    }
public:
    Worker() : host([this] { loop(); }) {}
    ~Worker() {
        job = {};
        ready.release();
        host.join();
    }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;
    std::thread::id id() const { return host.get_id(); }

    template<class Fn> void invoke(Fn& fn) {
        job = Task::bind(fn);
        ready.release();
        done.acquire();
        while (request.execute) {
            run(std::exchange(request, Task{}));
            ready.release();
            done.acquire();
        }
        job = {};
        check_error();
    }

    // Only during invoke. Nested writeback on the caller is already local.
    template<class Fn> void on_owner(Fn&& fn) {
        if (std::this_thread::get_id() != host.get_id()) return fn();
        request = Task::bind(fn);
        done.release();
        ready.acquire();
        check_error();
    }
};

struct Stats {
    unsigned workers{}, active_workers{};
    uint64_t handoffs{}, gpu_owner_runs{};
};

// Internal diagnostics, intentionally outside the Engine ABI.
Stats thread_stats(Engine&);
std::thread::id host_id(const Engine&, unsigned thread);
}
