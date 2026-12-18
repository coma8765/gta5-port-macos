#pragma once
#include "gpu/buffer_view.hpp"

namespace ps5::gpu {
// One uncompressed RGBA8 2D level. AMD AddrLib GFX10 SW_64KB_R_X
// has 128x128 blocks at 32 bpp, one sample per pixel. Only use the
// extent for alias checking and full clears. This is not a byte map.
struct TiledSurface {
    Address address;
    Word width, height;
    std::size_t size;

    bool operator==(const TiledSurface&) const = default;

    void check_clear(BufferExtent fill, std::array<Word,4> rgba) const {
        if (address != fill.address || fill.size != size ||
            fill.stride != 16 || fill.records != size / 16)
            throw Error{"tiled_extent", 0, address, size, "resource"};
        // A uint4 store must repeat the same packed pixel in every lane.
        if (!std::ranges::all_of(rgba, [&](Word x){ return x == rgba[0]; }))
            throw Error{"nonuniform_clear", 0, address, size, "resource"};
    }
};

inline TiledSurface rgba_tiles(Address base, Word width, Word height) {
    if (!base || base % 65536) throw Error{"tiled_alignment", 0, base, 0, "resource"};
    if (!width || !height || width > 16384 || height > 16384)
        throw Error{"tiled_dimensions", 0, base, 0, "resource"};
    const std::size_t bytes = ((width+127)/128) * ((height+127)/128) * 65536;
    check_resource_range(base, bytes);
    return {base, width, height, bytes};
}

// GFX10.1 T# with PERF_MOD=7, identity selectors and nearest clamp S#.
// AMD RDNA 2 ISA §8.1, p.73. An all-zero resource is unbound and
// returns (0,0,0,0). Missing SH words are never equivalent to zero.
inline bool unbound_image(std::array<Word,8> image, std::array<Word,4> sampler) {
    if (sampler != std::array<Word,4>{0x92,0xfff000,0x05000000,0})
        throw Error{"unsupported_sampler", 0, 0, 0, "resource"};
    return image == std::array<Word,8>{};
}

inline TiledSurface tiled_image_geometry(std::span<const Word,8> image) {
    if ((image[1] & ~0xc00000ffu) != (56u << 20) || (image[2] & ~0x0fffcfffu) ||
        image[3] != 0x91b00fac || image[4] || image[5] != 0x700000 || image[6] || image[7])
        throw Error{"unsupported_tiled_image", 0, 0, 0, "resource"};
    return rgba_tiles((Address(image[0]) << 8) | (Address(image[1] & 255) << 40),
                      1 + (image[1] >> 30) + ((image[2] & 4095) << 2),
                      1 + (image[2] >> 14));
}

inline TiledSurface tiled_image(std::array<Word,8> image, std::array<Word,4> sampler) {
    if (unbound_image(image, sampler)) throw Error{"null_image", 0, 0, 0, "resource"};
    return tiled_image_geometry(image);
}

inline TiledSurface tiled_target(const CommandEvent& draw) {
    const Address hi = draw.require(0xa390);
    const Word dims = draw.require(0xa3b0);
    if (draw.kind != CommandKind::draw || hi > 255 || dims >> 28 ||
        draw.require(0xa31b) || draw.require(0xa31c) != 0x8028 ||
        draw.require(0xa31d) || draw.require(0xa31e) != 0x48 ||
        draw.require(0xa3b8) != 0x4dc6c000)
        throw Error{"unsupported_tiled_target", draw.offset};
    return rgba_tiles((Address(draw.require(0xa318)) << 8) | (hi << 40),
                      1 + (dims >> 14), 1 + (dims & 16383));
}
}
