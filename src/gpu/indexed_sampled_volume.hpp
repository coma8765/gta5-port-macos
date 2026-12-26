#pragma once

#include "gpu/dcc.hpp"
#include "gpu/guest_surface_write.hpp"
#include "gpu/indexed_r16_volume.hpp"
#include "gpu/indexed_stream.hpp"
#include "gpu/scoped_volume_layout.hpp"

namespace ps5::gpu {
struct IndexedSampledVolume {
    enum class Format { rgba16_float, r16_float, rgba8_unorm, rgb10a2_unorm };
    Word width, height, depth;
    std::vector<uint8_t> linear;
    Format format = Format::rgba16_float;

    std::size_t row_bytes() const {
        if (format == Format::rgba8_unorm || format == Format::rgb10a2_unorm) return std::size_t(width) * 4;
        return std::size_t(width) * (format == Format::r16_float ? 2 : 8);
    }
};

// AnyPS5 7251c7a8 GuestTextureResource.cpp and TextureTiling.cpp:
// SW_4KB_S, four bytes per element, thick 8x16x8 blocks. A single mip
// never uses a mip tail. For a unit volume the only texel is at offset 0.
inline BufferRange indexed_unit_bgra_volume(std::span<const Word,8> d) {
    if ((d[1] & ~255u) != (56u << 20) || d[2] || d[3] != 0xa0500f2e ||
        d[4] || d[5] != 0x700000 || d[6] || d[7])
        throw Error{"unsupported_unit_bgra_volume",0};
    const Address base = (Address(d[0]) << 8) | (Address(d[1] & 255) << 40);
    if (!base || base % 4096) throw Error{"invalid_unit_bgra_volume_base",0,base,4096,"resource"};
    check_resource_range(base,4096);
    return {base,4096};
}

// GuestTextureResource.cpp exposes cube faces through an Image2DArray.
// TextureTiling.cpp FillTiledMipLayout: in Standard256B mode, a single
// mip and one BGRA texel per face give six separate 256-byte blocks.
inline BufferRange indexed_unit_bgra_cube(std::span<const Word,8> d) {
    if ((d[1]&~255u)!=(56u<<20) || d[2] || d[3]!=0xb0100f2e ||
        d[4]!=5 || d[5]!=0x700000 || d[6] || d[7])
        throw Error{"unsupported_unit_bgra_cube",0};
    const Address base = (Address(d[0])<<8) | (Address(d[1]&255)<<40);
    if (!base) throw Error{"invalid_unit_bgra_cube_base",0,base,6*256,"resource"};
    check_resource_range(base,6*256);
    return {base,6*256};
}

struct IndexedBgraVolume {
    BufferRange storage;
    Word width, height, depth, pitch;
};

inline bool indexed_bgra_volume_control(Word control) {
    return control == 0xa0500f2e || control == 0xa0000f2e;
}

inline IndexedBgraVolume indexed_bgra_volume(std::span<const Word,8> d) {
    if (d[3] == 0xa0500f2e) return {indexed_unit_bgra_volume(d),1,1,1,4};
    // AnyPS5 7251c7a8 TextureTiling.cpp ComputeThickLayout, linear branch.
    // A single mip has 256-byte rows (rounded up) and one slice per slab.
    if ((d[1] & ~0xc00000ffu) != (56u << 20) || (d[2] & ~0x0fffcfffu) ||
        d[3] != 0xa0000f2e || d[4] > 0x1fff || d[5] != 0x700000 || d[6] || d[7])
        throw Error{"unsupported_linear_bgra_volume",0};
    const Address base = (Address(d[0]) << 8) | (Address(d[1] & 255) << 40);
    const Word width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    const Word depth = 1 + d[4];
    const Word pitch = ((width + 63) / 64) * 256;
    const auto bytes = std::size_t(pitch) * height * depth;
    if (width > 2048 || height > 2048 || depth > 2048 || bytes > indexed_range_payload_limit)
        throw Error{"unsupported_linear_bgra_volume",0};
    if (!base) throw Error{"invalid_linear_bgra_volume_base",0,base,bytes,"resource"};
    check_resource_range(base,bytes);
    return {{base,bytes},width,height,depth,pitch};
}

// AnyPS5 7251c7a8 TextureDetile.comp equationOffset, thin R64KBX
// equation 27 for eight-byte texels. guest_surface_offset handles the
// absolute XY bits. Z0..3 additionally XOR address bits 11..8.
inline std::size_t indexed_volume_offset(TiledSurface slice, Word x, Word y, Word z) {
    const Word z_xor = ((z & 1) << 11) | ((z & 2) << 9) | ((z & 4) << 7) | ((z & 8) << 5);
    return z*slice.size + (guest_surface_offset(slice,x,y) ^ z_xor);
}

inline std::vector<uint8_t> indexed_volume_linear(TiledSurface slice, Word depth,
                                                   DccCaptureRanges ranges,
                                                   std::span<const Snapshot> memory) {
    const auto width = slice.width, height = slice.height;
    if (width > 2048 || height > 2048 || !depth || depth > 2048 ||
        ranges.bytes > indexed_range_payload_limit ||
        slice != color_tiles(ranges.address,width,height,TiledPixelFormat::rgba16_float))
        throw Error{"unsupported_rgba16_volume",0};
    const auto expected = rgba16_dcc_planes(ranges.address,ranges.key_address,width,height,depth);
    if (ranges.bytes != expected.bytes || ranges.key_bytes != expected.key_bytes)
        throw Error{"invalid_dcc_range",0,ranges.key_address,ranges.key_bytes};
    const auto color = resource_range(ranges.address,ranges.bytes,memory);
    const auto keys = resource_range(ranges.key_address,ranges.key_bytes,memory);
    const auto key = keys.front();
    if (!std::ranges::all_of(keys,[key](uint8_t k) { return k == key; }))
        throw Error{"mixed_dcc_keys",0,ranges.key_address,ranges.key_bytes,"resource"};

    // DccMetadata.cpp ByteKeys, FillDccClear and ExpandSingleBlocks.
    // The verified descriptor has DCC_ALPHA_ON_MSB and identity selectors.
    std::array<uint8_t,8> clear{};
    if (key != 0xff && key != 0x10) {
        if (key & 0x3f) throw Error{"unsupported_dcc_key",0,ranges.key_address,ranges.key_bytes,"resource"};
        if (key & 0x80) clear[1] = clear[3] = clear[5] = 0x3c;
        if (key & 0x40) clear[7] = 0x3c;
    }
    std::vector<uint8_t> out(size_t(width)*height*depth*8);
    auto dst = out.data();
    for (Word z = 0; z < depth; ++z) {
        for (Word y = 0; y < height; ++y) {
            for (Word x = 0; x < width; ++x) {
                const auto offset = indexed_volume_offset(slice,x,y,z);
                const auto* src = key == 0xff ? color.data()+offset :
                    key == 0x10 ? color.data()+(offset & ~size_t{255}) : clear.data();
                std::memcpy(dst,src,8);
                dst += 8;
            }
        }
    }
    return out;
}

inline IndexedSampledVolume indexed_sampled_volume(std::span<const Word,8> d,
                                                   std::span<const Snapshot> memory) {
    const auto r16 = [&](const auto& v) {
        if (v.width > 2048 || v.height > 2048 || v.depth > 2048 || v.bytes > indexed_range_payload_limit)
            throw Error{"unsupported_r16_volume",0};
        const auto tiled = resource_range(v.address,v.bytes,memory);
        IndexedSampledVolume out{v.width,v.height,v.depth,{},IndexedSampledVolume::Format::r16_float};
        out.linear.resize(out.row_bytes()*v.height*v.depth);
        auto* dst = out.linear.data();
        for (Word z = 0; z < v.depth; ++z)
            for (Word y = 0; y < v.height; ++y)
                for (Word x = 0; x < v.width; ++x) {
                    std::memcpy(dst,tiled.data()+v.offset(x,y,z),2);
                    dst += 2;
                }
        return out;
    };
    if (indexed_bgra_volume_control(d[3])) {
        const auto v = indexed_bgra_volume(d);
        const auto bytes = resource_range(v.storage.address,v.storage.bytes,memory);
        IndexedSampledVolume out{v.width,v.height,v.depth,{},IndexedSampledVolume::Format::rgba8_unorm};
        out.linear.resize(out.row_bytes()*v.height*v.depth);
        // Format 56 stores RGBA8_UNORM. Apply the Z,Y,X,W selectors once.
        for (size_t row = 0; row < size_t(v.height)*v.depth; ++row) {
            const auto* src = bytes.data()+row*v.pitch;
            auto* dst = out.linear.data()+row*out.row_bytes();
            for (Word x = 0; x < v.width; ++x, src += 4, dst += 4) {
                dst[0] = src[2];
                dst[1] = src[1];
                dst[2] = src[0];
                dst[3] = src[3];
            }
        }
        return out;
    }
    if (d[3] == 0xa0900204) return r16(scoped_sampled_volume_layout(d));
    if (d[3] == 0xa1b00204) return r16(indexed_r16_volume(d));
    if (d[3] != 0xa1b00fac) throw Error{"unsupported_rgba16_volume",0};
    const auto ranges = rgba16_dcc_sample_ranges(d);
    const Word width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    const Word depth = 1 + d[4];
    const auto slice = color_tiles(ranges.address,width,height,TiledPixelFormat::rgba16_float);
    return {width,height,depth,indexed_volume_linear(slice,depth,ranges,memory)};
}
}
