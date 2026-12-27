#pragma once
#include "runtime/thread_waits.hpp"
#include "services/scoped_equeue.hpp"

namespace ps5::runtime {
// The caller qualifies the module and live binding. A suspended import
// has no guest result until the scheduler retries it.
inline constexpr std::string_view scoped_usleep_nid = "1jfXLRVzisc";
inline constexpr std::string_view scoped_posix_usleep_nid = "QcteRwbsnV0";

enum class KernelWait { sleep, queue };

inline std::optional<KernelWait> kernel_wait_operation(std::string_view nid) {
    if (nid == scoped_usleep_nid || nid == scoped_posix_usleep_nid) return KernelWait::sleep;
    if (nid == services::scoped_equeue_nids.back()) return KernelWait::queue;
    return {};
}

inline std::optional<uint32_t> kernel_wait(ThreadWaits& waits, services::ScopedEqueue& queues,
        cpu::GuestMemory& memory, KernelWait operation, const Event& event, uint64_t caller) {
    const auto& r = event.exit.state;
    if (operation == KernelWait::sleep) {
        if (waits.delay(event, caller, uint32_t(r.rdi))) return {};
        return 0;
    }
    const auto result = queues.try_wait(memory, r);
    if (!result) {
        if (r.r8) waits.sleep_until_ready(event, caller, queues.deadline(r.fs));
        else waits.sleep_on_queue(event, caller);
    }
    return result;
}
}
