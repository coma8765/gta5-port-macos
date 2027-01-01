#pragma once
#include "archive_bindings.hpp"
#include "gpu/image_view.hpp"
#include <bit>
#include <cmath>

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
    if (sample.load && !sample.volume) return {resolve_image_load(image, memory), 1};
    if (!sample.load) {
        const auto sampler = descriptor<4>(sample.sampler, reads, buffers, user);
        if (!sample.volume) return {resolve_image(image, sampler, memory), 1};
        // Normalized clamp-to-edge, point XY and point Z, one mip level.
        constexpr std::array<Word,4> nearest{0x92, 0, 0x01000000, 0};
        constexpr std::array<Word,4> nearest_ranged{0x92, 0x00fff000, 0x05000000, 0};
        if (sampler != nearest && sampler != nearest_ranged)
            throw Error{"unsupported_volume_sampler", 0, 0, 0, "resource"};
    }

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

enum class LayeredKind { array2d, cube };

struct LayeredTexel {
    LayeredKind kind;
    unsigned layer; // absolute slice in the allocation
    std::span<const uint8_t,4> rgba;
};

inline std::array<unsigned,2> layered_descriptor_bases(uint32_t word) {
    const unsigned t = ((word >> 16) & 31) * 4;
    const unsigned s = ((word >> 21) & 31) * 4;
    // Both complete descriptors must precede VCC (s106:s107).
    if (t + 8 > 106 || s + 4 > 106 || (t < s + 4 && s < t + 8))
        throw ps5::gpu::Error{"unsupported_layered_descriptors", 1, 0, 0, "resource"};
    return {t, s};
}

// CPU reference only. Supply the bound T# and S# for this decoded instruction
// and the consecutive VADDR values in register order (U, V, layer[, LOD]).
inline LayeredTexel resolve_layered_texel(std::array<uint32_t,2> mimg, bool whole_quad,
                                          std::span<const float> coords,
                                          std::span<const uint32_t> image,
                                          std::span<const uint32_t> sampler,
                                          std::span<const ps5::gpu::Snapshot> memory) {
    using namespace ps5::gpu;
    // RdnaImageOpDecoder maps both DIM encodings to Dim2DArray. Accept
    // only ordinary full-width samples without NSA, offsets or modifiers.
    const Word dim = (mimg[0] >> 3) & 7;
    const Word op = mimg[0] & ~0xf38u; // exclude DMASK and DIM
    layered_descriptor_bases(mimg[1]);
    const Word dst = (mimg[1] >> 8) & 255;
    const Word words = std::popcount(mimg[0] & 0xf00u);
    const bool lod = op == 0xf0900000u;
    if ((dim != 3 && dim != 5) || !words || dst + words > 256 || (mimg[1] >> 26) ||
        (!lod && op != 0xf09c0000u && !(op == 0xf0800000u && whole_quad)) ||
        coords.size() != 3u + lod || (mimg[1] & 255) + coords.size() > 256 ||
        (lod && coords[3] != 0.f))
        throw Error{"unsupported_layered_sample", 0, 0, 0, "resource"};

    constexpr Word nearest[]{0x92, 0, 0, 0};
    constexpr Word ranged[]{0x92, 0x00fff000, 0x05000000, 0};
    if (!std::ranges::equal(sampler, nearest) && !std::ranges::equal(sampler, ranged))
        throw Error{"unsupported_sampler", 0, 0, 0, "resource"};

    // GuestTextureResource: TYPE 13 or 11, linear identity RGBA8, one
    // level, inclusive BASE_ARRAY..DEPTH. Never synthesize missing faces.
    if (image.size() != 8 || (image[3] != 0xd0000fac && image[3] != 0xb0000fac))
        throw Error{"unsupported_layered_binding", 3, 0, 0, "resource"};
    const bool cube = image[3] == 0xb0000fac;
    const Address base = (Address(image[0]) << 8) | (Address(image[1] & 255) << 40);
    if (!base || (image[1] & ~0xc00000ffu) != (56u << 20) ||
        (image[2] & ~0x0fffcfffu) != (1u << 31) ||
        (image[4] & ~0x1fff1fffu) || image[5] || image[6] || image[7])
        throw Error{"unsupported_layered_binding", 0, base, 0, "resource"};
    const Word width = 1 + ((image[1] >> 30) | ((image[2] & 0xfff) << 2));
    const Word height = 1 + ((image[2] >> 14) & 0x3fff);
    const Word first = image[4] >> 16, last = image[4] & 0x1fff;
    if (first > last || (cube && (width != height || first != 0 || last != 5)))
        throw Error{"unsupported_layered_extent", 4, base, 0, "resource"};

    // SpirvImageEmitter CubeAxis/CubeLayer: biased UV and packed cube/face.
    // Only one cube is proven here. Reject padding faces and any index
    // requiring rounding or clamping before conversion to an integer.
    const float index = coords[2];
    if (!std::isfinite(coords[0]) || !std::isfinite(coords[1]) ||
        !std::isfinite(index) || index < 0 || index > last - first || std::trunc(index) != index)
        throw Error{"unsupported_layered_coordinate", 0, base, 0, "resource"};
    const Word layer = first + Word(index);
    auto point = [cube](float coord, Word extent) {
        const float uv = coord - (cube ? 1.f : 0.f);
        return std::min(Word(std::clamp(uv, 0.f, 1.f) * extent), extent - 1);
    };
    // TextureTiling::FillLinearMipLayout and DescribeSurface include
    // all layers through DEPTH, including those before BASE_ARRAY.
    const Address row = (width * 4 + 255) & ~255u;
    const Address slice = row * height;
    const auto bytes = resource_range(base, slice * (last + 1), memory);
    const Address offset = slice * layer + row * point(coords[1], height) + 4 * point(coords[0], width);
    return {cube ? LayeredKind::cube : LayeredKind::array2d, layer, bytes.subspan(offset).first<4>()};
}

// Follow the pixel path's reaching definitions at the sample, including
// pending-load checks. Resolve both descriptors against the same draw.
inline LayeredTexel preflight_layered_texel(std::array<uint32_t,2> mimg, bool whole_quad,
        std::span<const float> coords, ScalarMemory& sm, std::span<const Read> reads,
        std::span<const uint32_t> user, std::span<const ps5::gpu::Snapshot> memory) {
    const auto [t, s] = layered_descriptor_bases(mimg[1]);
    const auto image = sm.reference(t, 8);
    const auto sampler = sm.composed(s, true);
    const auto buffers = archive_graphics::bind(reads, user, memory);
    return resolve_layered_texel(mimg, whole_quad, coords,
        descriptor<8>(image, reads, buffers, user), descriptor<4>(sampler, reads, buffers, user), memory);
}
}
