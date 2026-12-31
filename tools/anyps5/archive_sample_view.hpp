#pragma once
#include "archive_bindings.hpp"
#include "gpu/image_view.hpp"

namespace archive_graphics {
struct SampleView {
    ps5::gpu::ImageView image; // borrows all planes until replaceRegion copies them
    unsigned depth;

    size_t slice_bytes() const { return size_t(image.row_bytes) * image.height; }
};

inline SampleView resolve_sample(const Sample& sample, std::span<const Read> reads,
                                 std::span<const Bound> buffers, std::span<const uint32_t> user,
                                 std::span<const ps5::gpu::Snapshot> memory) {
    using namespace ps5::gpu;
    const auto image = descriptor<8>(sample.image, reads, buffers, user);
    if (sample.load) {
        if (sample.volume) throw Error{"unsupported_volume_load", 0, 0, 0, "resource"};
        return {resolve_image_load(image, memory), 1};
    }
    const auto sampler = descriptor<4>(sample.sampler, reads, buffers, user);
    if (!sample.volume) return {resolve_image(image, sampler, memory), 1};

    // As in resolve_image, require normalized clamp-to-edge and point XY.
    // A 3D view also needs Z_FILTER=POINT, even with only one mip level.
    constexpr std::array<Word,4> nearest{0x92, 0, 0x01000000, 0};
    constexpr std::array<Word,4> nearest_ranged{0x92, 0x00fff000, 0x05000000, 0};
    if (sampler != nearest && sampler != nearest_ranged)
        throw Error{"unsupported_volume_sampler", 0, 0, 0, "resource"};

    // Same linear RGBA8Unorm, identity XYZW, level-one resource as the
    // 2D profile. For TYPE=3D word 4 is depth minus one, never a pitch.
    const Address base = (Address(image[0]) << 8) | (Address(image[1] & 255) << 40);
    if (!base) throw Error{"unsupported_volume_binding", 0, base, 0, "resource"};
    constexpr Word fixed[]{0, 56u << 20, 1u << 31, 0xa0000fac, 0, 0, 0, 0};
    constexpr Word variable[]{~0u, 0xc00000ff, 0x0fffcfff, 0, ~0u, 0, 0, 0};
    for (size_t i = 1; i < image.size(); ++i)
        if ((image[i] & ~variable[i]) != fixed[i])
            throw Error{"unsupported_volume_binding", i, base, 0, "resource"};
    const Word width = 1 + ((image[1] >> 30) | ((image[2] & 0xfff) << 2));
    const Word height = 1 + ((image[2] >> 14) & 0x3fff);
    // Metal's 3D limit applies to every axis. Check the entire depth word
    // before adding one so base-array bits and wrapping values cannot pass.
    if (width > 2048 || height > 2048)
        throw Error{"unsupported_volume_extent", 2, base, 0, "resource"};
    if (image[4] >= 2048)
        throw Error{"unsupported_volume_extent", 4, base, 0, "resource"};
    const Word depth = image[4] + 1;
    // AnyPS5 ComputeThickLayout aligns linear rows to 256 bytes. Require
    // one unambiguous allocation for all slices, including final padding.
    const Word row = (width * 4 + 255) & ~255u;
    const auto bytes = resource_range(base, Address(row) * height * depth, memory);
    return {{base, width, height, row, bytes}, depth};
}
}
