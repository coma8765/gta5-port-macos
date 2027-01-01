#pragma once
#include "gpu/buffer_view.hpp"

namespace ps5::gpu {
// A linear, single-level RGBA8Unorm view. The span includes row padding.
struct ImageView {
    Address address;
    Word width, height, row_bytes;
    std::span<const uint8_t> bytes;
};

// Integer image loads need the same storage checks without a sampler.
inline ImageView resolve_image_load(std::span<const Word> image, std::span<const Snapshot> resources);

// AMD RDNA 2 ISA §§8.2 (T# and S#), GFX10.3 SQ_IMG_RSRC_WORD4.
// Mesa src/amd/common/ac_descriptors.c stores custom pitch minus one in
// DEPTH and PITCH_MSB. Admit only explicit or naturally 256-byte aligned rows.
inline ImageView resolve_image(std::span<const Word> image, std::span<const Word> sampler,
                               std::span<const Snapshot> resources) {
    if (image.size() != 8) throw Error{"invalid_image_descriptor", 0, 0, 0, "resource"};
    // Mesa src/amd/registers/gfx10-rsrc.json, SQ_IMG_SAMP_WORD0..2.
    // Both profiles clamp normalized coordinates to the edge and select
    // nearest XY minification and magnification (word 2 bits 20..23).
    // The second sets MAX_LOD=0xfff, Z_FILTER=1 and MIP_FILTER=1.
    // These are equivalent only for the single-level 2D views checked below.
    constexpr Word nearest[]{0x92, 0, 0, 0};
    constexpr Word nearest_ranged[]{0x92, 0x00fff000, 0x05000000, 0};
    if (!std::ranges::equal(sampler, nearest) && !std::ranges::equal(sampler, nearest_ranged))
        throw Error{"unsupported_sampler", 0, 0, 0, "resource"};
    return resolve_image_load(image, resources);
}

inline ImageView resolve_image_load(std::span<const Word> image, std::span<const Snapshot> resources) {
    if (image.size() != 8) throw Error{"invalid_image_descriptor", 0, 0, 0, "resource"};
    // 2D, identity XYZW, resource level one, no compression or tiling.
    constexpr Word fixed[]{0, 56u << 20, 1u << 31, 0x90000fac, 0, 0, 0, 0};
    constexpr Word variable[]{~0u, 0xc00000ff, 0x0fffcfff, 0, 0x3fff, 0, 0, 0};
    for (std::size_t i = 0; i < image.size(); ++i)
        if ((image[i] & ~variable[i]) != fixed[i])
            throw Error{"unsupported_image", i, 0, 0, "resource"};
    const auto base = (Address(image[0]) << 8) | (Address(image[1] & 255) << 40);
    const Word width = 1 + ((image[1] >> 30) | ((image[2] & 0xfff) << 2));
    const Word height = 1 + ((image[2] >> 14) & 0x3fff);
    const Word pitch = image[4] ? image[4] + 1 : width;
    if (pitch < width || pitch % 64) throw Error{"unsupported_pitch", 4, base, 0, "resource"};
    return {base, width, height, pitch*4, resource_range(base, Address(pitch)*height*4, resources)};
}

// GFX10.3 CB_COLOR0_* context registers, linear 2D RGBA8 with blend clamp.
// Only the full mip-zero extent is supported, with no DCC, MSAA or arrays.
inline ImageView resolve_target(const CommandEvent& draw, std::span<const Snapshot> resources) {
    const Address lo = draw.require(0xa318);
    const Address hi = draw.require(0xa390);
    const auto dimensions = draw.require(0xa3b0);
    if (draw.kind != CommandKind::draw || hi > 255 || dimensions >> 28 ||
        draw.require(0xa31b) || draw.require(0xa31c) != 0x8028 || draw.require(0xa31d) ||
        draw.require(0xa3b8) != 0x09000000)
        throw Error{"unsupported_target", draw.offset};
    const Address base = (lo << 8) | (hi << 40);
    const Word width = (dimensions >> 14) + 1;
    const Word height = (dimensions & 0x3fff) + 1;
    if (width % 64) throw Error{"unsupported_pitch", draw.offset, base};
    return {base, width, height, width*4, resource_range(base, Address(width)*height*4, resources)};
}
}
