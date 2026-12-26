#pragma once

#include "gpu/graphics_sync.hpp"
#include "gpu/indexed_packet.hpp"

namespace ps5::gpu {
struct IndexedDrawStep {
    IndexedPacket indices;
    std::shared_ptr<const RegisterFile> registers;
    Address occlusion_address{};
};

struct GridStep {
    std::size_t offset;
    Word x, y, z, control;
    std::shared_ptr<const RegisterFile> registers;
};

// Structural observations in issue order. Resource binding, write
// visibility and completion remain the execution consumer's responsibility.
struct IndexedQueue {
    std::vector<std::variant<IndexedDrawStep, GridStep, SyncStep>> steps;
    std::size_t skipped_context_pairs{};
};
}
