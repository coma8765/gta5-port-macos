#pragma once
#include <cstdint>
#include <span>

namespace ps5::gpu {
struct Snapshot {
    uint64_t address;
    std::span<const uint8_t> data;
};
struct Submission {
    std::span<const uint32_t> words;
    std::span<const Snapshot> snapshots;
};
}
