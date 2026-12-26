#pragma once

#include "gpu/dcc.hpp"

namespace ps5::gpu {
// AnyPS5 TextureFormat.cpp format 77 and TextureTiling.cpp thin R64KBX.
// Uncompressed RGBA32 float has 64 x 64 texels per block, even for 1 x 1.
inline TiledSurface indexed_plain_rgba32_image(std::span<const Word,8> d) {
    if ((d[1] & ~0xc00000ffu) != (77u<<20) || (d[2] & ~0x0fffcfffu) ||
        d[3] != 0x91b00fac || d[4] || d[5] != 0x700000 || d[6] || d[7])
        throw Error{"unsupported_plain_rgba32_image",0};
    return color_tiles((Address(d[0])<<8) | (Address(d[1]&255)<<40),
        1+(d[1]>>30)+((d[2]&4095)<<2),1+(d[2]>>14),TiledPixelFormat::rgba32_float);
}

// AnyPS5 DecodeColorBuffer. DCC and CMASK are disabled. The color
// plane still covers full R_X blocks, including the last partial tile.
inline TiledSurface indexed_plain_float_target(auto&& get, Word slot=0) {
    if (slot>=8) throw Error{"invalid_indexed_target_slot",0};
    const Word stride = slot*15;
    const auto info = get(0x31c+stride);
    const auto dims = get(0x3b0+slot), base = get(0x318+stride), high = get(0x390+slot);
    if (!dims || *dims>>28 || !base || !high || *high>255 || get(0x31b+stride)!=0u ||
        (info!=0x40738u && info!=0x40730u) || get(0x31d+stride)!=0u ||
        get(0x31e + stride)!=0x48u || get(0x3b8+slot)!=0x4dc6c000u)
        throw Error{"unsupported_plain_float_target",0};
    return color_tiles((Address(*base)<<8) | (Address(*high)<<40),
        1+(*dims>>14),1+(*dims&16383),
        info==0x40738u ? TiledPixelFormat::rgba32_float : TiledPixelFormat::rgba16_float);
}

// AnyPS5 7251c7a8 TextureFormat.cpp, TextureTiling.cpp and DccMetadata.cpp.
// These are byte extents only. A single-level R_X 11:11:10 float plane
// has the same block and metadata geometry as other 32-bit color planes.
// Do not apply the packed mip chain's level-zero offset or key count.
inline DccCaptureRanges indexed_rgb11_planes(Address address, Address keys, Word width, Word height) {
    const auto surface = rgba_tiles(address,width,height);
    const auto count = dcc_key_count(surface);
    check_resource_range(keys,count);
    if (!keys || keys%4096 || (keys<address+surface.size && address<keys+count))
        throw Error{"invalid_dcc_range",0,keys,count,"resource"};
    return {address,surface.size,keys,count};
}

inline bool indexed_float_sample_control(std::span<const Word,8> d) {
    const Word format = (d[1]>>20)&511;
    return (format == 71 && d[3] == 0x90900fac) ||
           (format == 36 && (d[3] == 0x91b003ac || d[3] == 0x909003ac));
}

inline DccCaptureRanges indexed_float_sample_ranges(std::span<const Word,8> d) {
    if (!indexed_float_sample_control(d) || (d[1]&~0xdff000ffu) || (d[2]&~0x0fffcfffu) ||
        d[4] || d[5]!=0x700000)
        throw Error{"unsupported_indexed_float_sample",0};
    const Address base = (Address(d[0])<<8) | (Address(d[1]&255)<<40);
    const Word width = 1+(d[1]>>30)+((d[2]&4095)<<2), height = 1+(d[2]>>14);
    if (d[3] == 0x90900fac) {
        // Standard64KB, one 128 x 64 block per padded region, no DCC.
        if (d[6] || d[7]) throw Error{"unsupported_indexed_float_sample",0};
        const auto image = color_tiles(base,width,height,TiledPixelFormat::rgba16_float);
        return {base,image.size,0,0};
    }
    if (d[3] == 0x909003ac) {
        if (d[6] || d[7]) throw Error{"unsupported_indexed_float_sample",0};
        // Standard64KB uses 128x128 blocks for four-byte pixels.
        const auto image = color_tiles(base,width,height,TiledPixelFormat::rgba8_unorm);
        return {base,image.size,0,0};
    }
    if ((d[6]&0xffffff)!=0x6b0000) throw Error{"unsupported_indexed_float_sample",0};
    const Address keys = (Address(d[7])<<16) | (Address(d[6]>>24)<<8);
    return indexed_rgb11_planes(base,keys,width,height);
}

inline DccCaptureRanges indexed_rgb11_target_ranges(auto&& get, Word slot=0) {
    if (slot>=8) throw Error{"invalid_dcc_slot",0};
    auto read = [&](Word reg) {
        const auto value = get(reg);
        if (!value) throw Error{"missing_dcc_register",0};
        return *value;
    };
    const Word stride = slot*15, dims = read(0x3b0+slot);
    const Word high = read(0x390+slot), key_high = read(0x3a8+slot);
    if (high>255 || key_high>255 || dims>>28 || read(0x31b+stride) ||
        read(0x31c+stride)!=0x10040718 || read(0x31d+stride) ||
        read(0x31e + stride)!=0x180028 || read(0x3b8+slot)!=0x4dc6c000)
        throw Error{"unsupported_dcc_capture",0};
    return indexed_rgb11_planes((Address(high)<<40) | (Address(read(0x318+stride))<<8),
        (Address(key_high)<<40) | (Address(read(0x325+stride))<<8),
        1+(dims>>14),1+(dims&16383));
}
}
