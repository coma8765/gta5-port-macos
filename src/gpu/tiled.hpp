#pragma once
#include "gpu/buffer_view.hpp"
#include <cmath>

namespace ps5::gpu {
enum class TiledPixelFormat { rgba8_unorm, rg16_float, rgba16_float, rgb10a2_unorm, rgba32_float };
enum class TiledFormatPolicy { rgba8_only, compiled };

// Uncompressed, single-level GFX10 SW_64KB_R_X. The guest tile extent
// is used only to check aliasing and whole-surface clears.
struct TiledSurface {
    Address address;
    Word width, height;
    std::size_t size;
    TiledPixelFormat format{TiledPixelFormat::rgba8_unorm};

    bool operator==(const TiledSurface&) const = default;

    Word pixel_bytes() const {
        if (format == TiledPixelFormat::rgba32_float) return 16;
        return format == TiledPixelFormat::rgba16_float ? 8 : 4;
    }
    Word tile_width() const { return pixel_bytes() == 16 ? 64 : 128; }
    Word tile_height() const { return pixel_bytes() == 4 ? 128 : 64; }
    Word row_bytes() const { return width * pixel_bytes(); }

    void check_clear(BufferExtent fill, std::array<Word,4> rgba) const {
        if (address != fill.address || fill.size != size ||
            fill.stride != 16 || fill.records != size / 16)
            throw Error{"tiled_extent", 0, address, size, "resource"};
        // Repeat one complete pixel across the uint4 store. The pixel
        // remains invariant under pixel tiling and row padding.
        const auto pixel_words = pixel_bytes() / sizeof(Word);
        for (std::size_t i = pixel_words; i < rgba.size(); ++i)
            if (rgba[i] != rgba[i % pixel_words])
                throw Error{"nonuniform_clear", 0, address, size, "resource"};
    }
};

inline TiledSurface color_tiles(Address base, Word width, Word height, TiledPixelFormat format) {
    if (!base || base % 65536) throw Error{"tiled_alignment", 0, base, 0, "resource"};
    if (!width || !height || width > 16384 || height > 16384)
        throw Error{"tiled_dimensions", 0, base, 0, "resource"};
    // AnyPS5 7251c7a8 TextureTiling.cpp: its thin 64 KiB block table
    // gives 128x128, 128x64 and 64x64 for 4-, 8- and 16-byte elements.
    TiledSurface surface{base,width,height,0,format};
    const auto w = surface.tile_width(), h = surface.tile_height();
    surface.size = std::size_t((width+w-1)/w) * ((height+h-1)/h) * 65536;
    check_resource_range(base, surface.size);
    return surface;
}

inline TiledSurface rgba_tiles(Address base, Word width, Word height) {
    return color_tiles(base, width, height, TiledPixelFormat::rgba8_unorm);
}

// AnyPS5 7251c7a8 Graphics/src/Texture.cpp, ClearLayoutFor and
// packed UNORM clear conversion. Red is the least-significant field.
inline Word pack_rgb10a2(std::array<float,4> rgba) {
    auto code = [](float v, Word scale) {
        if (!std::isfinite(v)) throw Error{"invalid_packed_color", 0};
        return Word(std::lround(std::clamp(v, 0.f, 1.f) * float(scale)));
    };
    return code(rgba[0], 1023) | (code(rgba[1], 1023) << 10) |
           (code(rgba[2], 1023) << 20) | (code(rgba[3], 3) << 30);
}

inline std::array<float,4> unpack_rgb10a2(Word pixel) {
    return {float(pixel & 1023) / 1023.f, float((pixel >> 10) & 1023) / 1023.f,
            float((pixel >> 20) & 1023) / 1023.f, float(pixel >> 30) / 3.f};
}

// Geometry of the materialized color plane only. The caller must separately
// validate DCC metadata, ownership and visibility before using these bytes.
// AnyPS5 Graphics/src/{TextureFormat,GuestTextureResource}.cpp: format 50,
// identity selectors, a single mip and layer, SW_64KB_R_X without XOR.
inline TiledSurface packed_dcc_image_geometry(std::span<const Word,8> image) {
    if ((image[1] & ~0xc00000ffu) != (50u << 20) || (image[2] & ~0x0fffcfffu) ||
        image[3] != 0x91b00fac || image[4] || image[5] != 0x700000 ||
        (image[6] & 0xffffff) != 0x6b0000 || !(image[6] >> 24 || image[7]))
        throw Error{"unsupported_packed_dcc_image", 0};
    return color_tiles((Address(image[0]) << 8) | (Address(image[1] & 255) << 40),
                       1 + (image[1] >> 30) + ((image[2] & 4095) << 2),
                       1 + (image[2] >> 14), TiledPixelFormat::rgb10a2_unorm);
}

// State.cpp COLOR_2_10_10_10, UNORM, standard channel order, no CMASK
// fast clear. Read relative CX offsets from the actual register snapshot.
inline TiledSurface packed_dcc_target_from_cx(auto&& get, Word slot = 0) {
    if (slot >= 8) throw Error{"unsupported_packed_dcc_target", 0};
    const Word stride = 0xf * slot;
    auto read = [&](Word reg) -> Word {
        const std::optional<Word> value = get(reg);
        if (!value) throw Error{"missing_packed_dcc_register", 0};
        return *value;
    };
    const Word high = read(0x390 + slot), dims = read(0x3b0 + slot);
    if (high > 255 || dims >> 28 || read(0x31b + stride) ||
        read(0x31c + stride) != 0x10008024 || read(0x31d + stride) ||
        read(0x31e + stride) != 0x180028 || read(0x3b8 + slot) != 0x4dc6c000)
        throw Error{"unsupported_packed_dcc_target", 0};
    return color_tiles((Address(read(0x318 + stride)) << 8) | (Address(high) << 40),
                       1 + (dims >> 14), 1 + (dims & 16383), TiledPixelFormat::rgb10a2_unorm);
}

// GFX10.1 T# with PERF_MOD=7, identity selectors and nearest clamp S#.
// AMD RDNA 2 ISA §8.1, p.73. An all-zero resource is unbound and
// returns (0,0,0,0). Missing SH words are never equivalent to zero.
inline bool unbound_image(std::array<Word,8> image, std::array<Word,4> sampler) {
    if (sampler != std::array<Word,4>{0x92,0xfff000,0x05000000,0})
        throw Error{"unsupported_sampler", 0, 0, 0, "resource"};
    return image == std::array<Word,8>{};
}

inline TiledSurface tiled_image_geometry(std::span<const Word,8> image,
                                         TiledFormatPolicy policy = TiledFormatPolicy::rgba8_only) {
    // Format and selectors are GFX10 T# fields; the pinned TextureFormat.cpp
    // maps 29 to RG16Float and 71 to RGBA16Float. RG uses R,G,0,1 selectors.
    const auto raw_format = (image[1] >> 20) & 0x1ff;
    TiledPixelFormat format;
    Word word3 = 0x91b00fac;
    if (raw_format == 56) format = TiledPixelFormat::rgba8_unorm;
    else if (policy == TiledFormatPolicy::compiled && raw_format == 71) format = TiledPixelFormat::rgba16_float;
    else if (policy == TiledFormatPolicy::compiled && raw_format == 29) {
        format = TiledPixelFormat::rg16_float;
        word3 = 0x91b0022c;
    } else throw Error{"unsupported_tiled_image", 0, 0, 0, "resource"};
    if ((image[1] & ~0xc00000ffu) != (raw_format << 20) || (image[2] & ~0x0fffcfffu) ||
        image[3] != word3 || image[4] || image[5] != 0x700000 || image[6] || image[7])
        throw Error{"unsupported_tiled_image", 0, 0, 0, "resource"};
    return color_tiles((Address(image[0]) << 8) | (Address(image[1] & 255) << 40),
                       1 + (image[1] >> 30) + ((image[2] & 4095) << 2),
                       1 + (image[2] >> 14), format);
}

inline TiledSurface tiled_image(std::array<Word,8> image, std::array<Word,4> sampler) {
    if (unbound_image(image, sampler)) throw Error{"null_image", 0, 0, 0, "resource"};
    return tiled_image_geometry(image);
}

inline TiledSurface tiled_target(const CommandEvent& draw,
                                  TiledFormatPolicy policy = TiledFormatPolicy::rgba8_only) {
    const Address hi = draw.require(0xa390);
    const Word dims = draw.require(0xa3b0);
    const auto info = draw.require(0xa31c);
    TiledPixelFormat format;
    if (info == 0x8028) format = TiledPixelFormat::rgba8_unorm;
    else if (policy == TiledFormatPolicy::compiled && info == 0x40730) format = TiledPixelFormat::rgba16_float;
    else if (policy == TiledFormatPolicy::compiled && info == 0x40714) format = TiledPixelFormat::rg16_float;
    else throw Error{"unsupported_tiled_target", draw.offset};
    if (draw.kind != CommandKind::draw || hi > 255 || dims >> 28 || draw.require(0xa31b) ||
        draw.require(0xa31d) || draw.require(0xa31e) != 0x48 ||
        draw.require(0xa3b8) != 0x4dc6c000)
        throw Error{"unsupported_tiled_target", draw.offset};
    return color_tiles((Address(draw.require(0xa318)) << 8) | (hi << 40),
                       1 + (dims >> 14), 1 + (dims & 16383), format);
}
}
