#pragma once
#include <cstdint>
#include <stdexcept>

namespace ps5::services {
enum class AprReadBudget : uint64_t {
    ordinary = 64ULL << 20,
    large = 256ULL << 20,
    automatic = 16ULL << 30,
};

// One-based read ordinal within the rejected submission. All sizes are bytes.
struct AprReadBudgetError final : std::runtime_error {
    uint64_t ordinal, requested, remaining, limit;

    AprReadBudgetError(uint64_t index, uint64_t size, uint64_t available, uint64_t budget)
        : std::runtime_error("apr_read_budget"), ordinal(index), requested(size),
          remaining(available), limit(budget) {}
};
}
