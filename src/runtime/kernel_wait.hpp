#pragma once
#include "runtime/thread_waits.hpp"
#include "services/scoped_equeue.hpp"

namespace ps5::runtime {
// The caller qualifies the module and live binding. A suspended import
// has no guest result until the scheduler retries it.
inline constexpr std::string_view scoped_usleep_nid = "1jfXLRVzisc";
inline constexpr std::string_view scoped_posix_usleep_nid = "QcteRwbsnV0";

inline bool kernel_sleep(std::string_view nid) {
    return nid == scoped_usleep_nid || nid == scoped_posix_usleep_nid;
}

inline std::optional<uint32_t> kernel_wait(ThreadWaits& waits, services::ScopedEqueue& queues,
        cpu::GuestMemory& memory, std::string_view nid, const Event& event, uint64_t caller) {
    const auto& r = event.exit.state;
    if (kernel_sleep(nid)) {
        if (waits.delay(event, caller, uint32_t(r.rdi))) return {};
        return 0;
    }
    if (nid != services::scoped_equeue_nids.back()) throw std::runtime_error("invalid_kernel_wait");
    const auto result = queues.try_wait(memory, r);
    if (!result) {
        if (r.r8) waits.sleep_until_ready(event, caller, queues.deadline(r.fs));
        else waits.sleep_on_queue(event, caller);
    }
    return result;
}
}
