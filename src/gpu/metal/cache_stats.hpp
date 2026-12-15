#pragma once
#include <cstdint>

namespace ps5::gpu::metal {
// Snapshot on the serial encoding owner. Creation and hit counters are
// cumulative, including reuse within one batch. retained_bytes is the
// current Metal allocation size of cached textures and buffers only.
struct CacheStats {
    std::uint64_t textures{}, buffers{}, translations{};
    std::uint64_t render_pipelines{}, compute_pipelines{};
    std::uint64_t texture_hits{}, buffer_hits{}, shader_hits{}, render_hits{}, compute_hits{};
    std::uint64_t retained_bytes{};

    CacheStats& operator+=(const CacheStats& other) {
        textures += other.textures;
        buffers += other.buffers;
        translations += other.translations;
        render_pipelines += other.render_pipelines;
        compute_pipelines += other.compute_pipelines;
        texture_hits += other.texture_hits;
        buffer_hits += other.buffer_hits;
        shader_hits += other.shader_hits;
        render_hits += other.render_hits;
        compute_hits += other.compute_hits;
        retained_bytes += other.retained_bytes;
        return *this;
    }
};
}
