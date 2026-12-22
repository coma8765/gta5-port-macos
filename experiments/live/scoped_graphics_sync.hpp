#pragma once

#include "gpu/graphics_sync.hpp"
#include "scoped_sync_decode.hpp"

namespace ps5::runtime::live_profile {
inline size_t scoped_graphics_sync_words(std::span<const uint32_t> remaining) {
    return gpu::graphics_sync_words(remaining);
}

inline std::vector<SyncStep> decode_scoped_graphics_sync(std::span<const uint32_t> words,
                                                         uint64_t base = 0, bool after_buffer_flush = false) {
    return gpu::decode_graphics_sync(words, base, after_buffer_flush);
}
}
