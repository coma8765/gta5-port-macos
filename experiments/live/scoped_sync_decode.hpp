#pragma once

#include "gpu/sync_span.hpp"

namespace ps5::runtime::live_profile {
using gpu::SyncStep;

inline std::vector<SyncStep> decode_scoped_sync(std::span<const uint32_t> words, uint64_t base = 0) {
    return gpu::decode_sync_span(words, base);
}
}
