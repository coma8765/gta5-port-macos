#pragma once
#include "runtime/bounded.hpp"
#include <filesystem>

namespace ps5::runtime {
// The CLI qualifies the local backend before requesting execution.
struct LiveReport {
    Result result;
    std::optional<bool> unchanged;
    unsigned eager{}, relative{}, lazy{}, deferred{};
    bool verified{};
};
LiveReport live(const std::filesystem::path&, bool execute, Limits, bool init_env = false);
}
