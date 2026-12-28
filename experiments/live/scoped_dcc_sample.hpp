#pragma once

#include "gpu/dcc_sample.hpp"
#include "scoped_write_set.hpp"

namespace ps5::runtime::live_profile {
inline auto scoped_dcc_sample_layout(std::span<const uint32_t,8> image) {
    return gpu::dcc_sampled_layout(image);
}

// One owner per ordered submission. Keep the two planes out of PS5S.
// Never reuse by address: intervening ordered stores may change either
// plane. The returned tiled bytes remain valid until this owner is destroyed.
class ScopedDccSamples {
    size_t remaining = 16u << 20;
    std::vector<std::vector<uint8_t>> samples;

public:
    std::span<const uint8_t> load(std::span<const uint32_t,8> image, ScopedWriteSet& journal) {
        const auto layout = scoped_dcc_sample_layout(image);
        const auto [color, keys, width, height] = layout;
        if (color.bytes > remaining || keys.bytes > remaining - color.bytes ||
            samples.size() >= gpu::max_submission_resources)
            throw gpu::Error{"dcc_sample_budget",0,color.address,color.bytes,"resource"};
        remaining -= color.bytes + keys.bytes;
        std::vector<uint8_t> metadata(keys.bytes), pixels(color.bytes);
        journal.read_ordered_image(keys.address,metadata);
        journal.read_ordered_image(color.address,pixels);
        gpu::materialize_dcc_sample(layout,pixels,metadata);
        return samples.emplace_back(std::move(pixels));
    }
};
}
