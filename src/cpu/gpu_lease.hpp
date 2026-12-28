#pragma once

#include "ps5/cpu.hpp"
#include <memory>
#include <optional>

namespace ps5::cpu {

// Pins the allocation only. The paused owner must fence every conflicting
// address before handing out data(), and join the worker before publication.
struct GpuLease {
    std::shared_ptr<const void> owner;
    uint64_t generation{}, address{}, host_length{}, guest_length{}, offset{}, size{};
    uint8_t* base{};

    uint8_t* data() const { return base + offset; }
};

[[nodiscard]] std::optional<GpuLease> pin_gpu(Engine&, uint64_t address, uint64_t size, bool write);
// Metadata only. A positive result does not authorize access during a fence.
[[nodiscard]] bool current_gpu(Engine&, const GpuLease&, bool write);
// The owner has joined a successful GPU write. Publish metadata, never bytes.
void commit_gpu(Engine&, const GpuLease&);

}
