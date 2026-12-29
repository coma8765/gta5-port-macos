#pragma once

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace ps5::services {
// One serialized service owner. The trace never takes part in checkpoint
// state. Emit lengths and heap offsets only, never names or guest pointers.
class AllocationTrace {
    static inline thread_local AllocationTrace* current{};
    uint64_t sequence{};

    void write(const char* op, uint64_t a, uint64_t b) noexcept {
        std::fprintf(stderr, "PS5_ALLOC %" PRIu64 " %s %" PRIu64 " %" PRIu64 "\n",
                     sequence++, op, a, b);
    }

public:
    static constexpr uint64_t limit = 200000;
    explicit AllocationTrace(uint64_t secondary_bytes, bool restoring = false) noexcept {
        const char* option = std::getenv("PS5_TRACE_ALLOCATIONS");
        if (current || restoring || !option || std::string_view(option) != "1") return;
        current = this;
        write("begin", 1, secondary_bytes);
    }
    AllocationTrace(const AllocationTrace&) = delete;
    AllocationTrace& operator=(const AllocationTrace&) = delete;
    ~AllocationTrace() {
        if (current != this) return;
        write("end", 0, 0);
        current = nullptr;
    }
    static bool enabled() noexcept { return current; }
    static void event(const char* op, uint64_t a = 0, uint64_t b = 0) noexcept {
        if (!current) return;
        if (current->sequence <= limit) current->write(op, a, b);
        else {
            current->write("truncated", 0, 0);
            current = nullptr;
        }
    }
};
}
