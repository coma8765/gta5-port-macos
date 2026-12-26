#pragma once

#include "gpu/scoped_storage_array.hpp"
#include "gpu/indexed_sampled.hpp"
#include <cstring>

namespace ps5::gpu {
enum class IndexedDataFormat { r16_unorm, bgra8_unorm, r32_float, rg16_unorm, r8_uint, rg8_unorm };

inline constexpr Word indexed_data_texel_bytes(IndexedDataFormat format) {
    if (format == IndexedDataFormat::r8_uint) return 1;
    return format == IndexedDataFormat::r16_unorm || format == IndexedDataFormat::rg8_unorm ? 2 : 4;
}

inline bool indexed_data_control(Word control) {
    return control == 0x90900204 || control == 0x90000f2e || control == 0x91800204 || control == 0x9050022c;
}

struct IndexedDataImage {
    Address address;
    Word width, height;
    size_t bytes;
    IndexedDataFormat format;
    Word texel_bytes;

    size_t offset(Word x, Word y) const {
        if (x >= width || y >= height)
            throw Error{"indexed_data_coordinates",0,address,bytes,"resource"};
        if (format == IndexedDataFormat::bgra8_unorm)
            return (size_t(y)*((width+63)&~63u) + x)*4;
        if (format == IndexedDataFormat::rg16_unorm)
            return standard_texel_offset<32>(width,x,y);
        if (format == IndexedDataFormat::r32_float || format == IndexedDataFormat::r8_uint)
            return ScopedStorageArray{address,bytes,width,height,1,texel_bytes}.offset(x,y,0);

        // AnyPS5 7251c7a8 TextureDetile.comp standardOffset + standard64Extra.
        // In a 256x128 two-byte block, x0..2 and y0..2 select an 8x8 cell
        // texel. Byte bits 7..15 alternate x3,y3 through x7.
        const bool small = format == IndexedDataFormat::rg8_unorm;
        const Word tw = small ? 64 : 256, th = tw/2;
        const auto block = size_t(y/th)*((width+tw-1)/tw) + x/tw;
        x %= tw;
        y %= th;
        Word within = (x&7)*2 + (y&7)*16;
        for (Word i = 0; i < 5; ++i) within |= ((x >> (3+i)) & 1) << (7+2*i);
        for (Word i = 0; i < 4; ++i) within |= ((y >> (3+i)) & 1) << (8+2*i);
        return block*tw*th*2 + within;
    }

    std::vector<uint8_t> detile(std::span<const uint8_t> raw) const {
        if (raw.size() != bytes || !width || !height || width > 16384 || height > 16384 ||
            texel_bytes != indexed_data_texel_bytes(format) ||
            size_t(width)*height*texel_bytes > bytes)
            throw Error{"invalid_indexed_data_snapshot",0,address,bytes,"resource"};
        std::vector<uint8_t> result(size_t(width)*height*texel_bytes);
        for (Word y = 0; y < height; ++y) {
            for (Word x = 0; x < width; ++x) {
                const auto at = offset(x,y);
                if (at > bytes-texel_bytes)
                    throw Error{"invalid_indexed_data_offset",0,address,bytes,"resource"};
                std::memcpy(result.data()+(size_t(y)*width+x)*texel_bytes,raw.data()+at,texel_bytes);
            }
        }
        return result;
    }
};

// AnyPS5 TextureFormat.cpp and TextureTiling.cpp, one 2D mip and layer.
// No metadata, custom linear pitch, base XOR or mip-tail addressing.
inline IndexedDataImage indexed_data_image(std::span<const Word,8> d) {
    const Address base = (Address(d[0]) << 8) | (Address(d[1]&255) << 40);
    const Word raw = d[1] & ~0xc00000ffu;
    if (!base || (d[2] & ~0x0fffcfffu) || d[4] || d[5] != 0x700000 || d[6] || d[7])
        throw Error{"unsupported_indexed_data_image",0};
    const Word width = 1 + (d[1] >> 30) + ((d[2]&4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    IndexedDataFormat format;
    size_t bytes;
    if (d[3] == 0x90000f2e && raw == (56u << 20)) {
        format = IndexedDataFormat::bgra8_unorm;
        bytes = size_t((width+63)&~63u)*height*4;
    } else if (d[3] == 0x90900204 && raw == (7u << 20) && !(base%65536)) {
        format = IndexedDataFormat::r16_unorm;
        bytes = size_t((width+255)/256)*((height+127)/128)*65536;
    } else if (d[3] == 0x9050022c && raw == (14u << 20) && !(base%4096)) {
        format = IndexedDataFormat::rg8_unorm;
        bytes = size_t((width+63)/64)*((height+31)/32)*4096;
    } else if (d[3] == 0x9050022c && raw == (23u << 20) && !(base%4096)) {
        format = IndexedDataFormat::rg16_unorm;
        bytes = size_t((width+31)/32)*((height+31)/32)*4096;
    } else if (d[3] == 0x91800204 && raw == (5u << 20) && !(base%65536)) {
        // R8_UINT sampled through a 2D T# uses the same Z_X equation
        // as slice zero of a single-layer writable R8_UINT array.
        format = IndexedDataFormat::r8_uint;
        bytes = size_t((width+255)/256)*((height+255)/256)*65536;
    } else if (d[3] == 0x91800204 && raw == (22u << 20) && !(base%65536)) {
        format = IndexedDataFormat::r32_float;
        bytes = size_t((width+127)/128)*((height+127)/128)*65536;
    } else throw Error{"unsupported_indexed_data_image",0};
    check_resource_range(base,bytes);
    return {base,width,height,bytes,format,indexed_data_texel_bytes(format)};
}
}
