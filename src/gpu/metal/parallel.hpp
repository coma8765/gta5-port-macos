#pragma once
#include <atomic>
#include <cstddef>
#include <exception>
#include <thread>
#include <vector>

namespace ps5::gpu::metal {
// One serial encoding owner plus at most one helper. Jobs are ordered by
// first draw, operate on disjoint results, and may finish in either order.
// The caller bounds count by its shader or pipeline variant budget.
template<class Work>
void parallel_jobs(std::size_t count, Work work) {
    if (count == 0) return;
    if (count == 1) return work(0);

    std::vector<std::exception_ptr> failures(count);
    std::atomic<std::size_t> next{};
    auto run = [&] {
        for (;;) {
            const auto i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= count) return;
            try {
                work(i);
            } catch (...) {
                failures[i] = std::current_exception();
            }
        }
    };
    std::thread helper(run);
    run();
    helper.join();
    for (const auto& error : failures)
        if (error) std::rethrow_exception(error);
}
}
