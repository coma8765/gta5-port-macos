#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace ps5::cpu::cold {

// Optional diagnostic sink. Installed by the live process before creating
// guest workers and removed only after they join. All times are monotonic.
struct Trace {
    std::atomic<uint64_t> first_guest{};
    virtual void interval(const char* stage, uint64_t begin, uint64_t end) = 0;
    virtual void miss(uint64_t pc, const char* reason, uint64_t elapsed) = 0;
    // Only the legacy gap and checked-site ledgers need a join key.
    // Derived observers may assign opaque session ordinals at report time.
    virtual uint64_t site_id(uint64_t) { return 0; }
    virtual ~Trace() = default;
};

inline Trace* observer{};
inline bool trace_enabled() { return observer != nullptr; }
inline uint64_t trace_now() {
    if (!observer) return 0;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
inline void trace_interval(const char* stage, uint64_t begin, uint64_t end) {
    if (observer) observer->interval(stage, begin, end);
}
inline void trace_guest() {
    if (observer && !observer->first_guest.load(std::memory_order_relaxed)) {
        uint64_t empty{};
        observer->first_guest.compare_exchange_strong(empty, trace_now(), std::memory_order_relaxed);
    }
}
inline void trace_miss(uint64_t pc, const char* reason, uint64_t ns) {
    if (observer) observer->miss(pc, reason, ns);
}
}
