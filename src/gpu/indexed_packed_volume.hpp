#pragma once

#include "gpu/indexed_sampled_volume.hpp"

namespace ps5::gpu {
// A single R64KBX level of RGB10A2_UNORM. This identifies physical
// planes only. Decoding the DCC keys and rendering require separate proof.
struct IndexedPackedVolume {
    TiledSurface slice;
    Word depth;
    DccCaptureRanges ranges;

    std::size_t offset(Word x, Word y, Word z) const {
        if (x >= slice.width || y >= slice.height || z >= depth)
            throw Error{"invalid_packed_volume_coordinates",0};
        return indexed_volume_offset(slice,x,y,z);
    }
};

// AnyPS5 7251c7a8 TextureTiling.cpp ComputeMipLayout: thin Z/R64KBX
// volumes use one padded slice per Z. Draw.cpp colorKeyCount and
// DccMetadata.cpp DccKeyCount use one key per physical 256 bytes for 3D.
inline IndexedPackedVolume indexed_packed_volume_planes(Address base, Address keys,
                                                       Word width, Word height, Word depth) {
    const auto slice = color_tiles(base,width,height,TiledPixelFormat::rgb10a2_unorm);
    if (width > 2048 || height > 2048 || depth < 2 || depth > 2048 ||
        slice.size > indexed_range_payload_limit/depth)
        throw Error{"unsupported_packed_volume",0};
    const auto bytes = slice.size*depth;
    const auto key_bytes = bytes/256;
    check_resource_range(base,bytes);
    check_resource_range(keys,key_bytes);
    if (!keys || keys%256 || (keys < base+bytes && base < keys+key_bytes))
        throw Error{"invalid_dcc_range",0,keys,key_bytes};
    return {slice,depth,{base,bytes,keys,key_bytes}};
}

inline IndexedPackedVolume indexed_packed_volume(std::span<const Word,8> d) {
    if ((d[1] & ~0xc00000ffu) != (50u<<20) || (d[2] & ~0x0fffcfffu) ||
        d[3] != 0xa1b00fac || d[4] > 0x1fffu || d[5] != 0x700000 || (d[6]&0xffffff) != 0x6b0000)
        throw Error{"unsupported_packed_volume",0};
    return indexed_packed_volume_planes((Address(d[0])<<8) | (Address(d[1]&255)<<40),
        (Address(d[7])<<16) | (Address(d[6]>>24)<<8),
        1 + (d[1]>>30) + ((d[2]&4095)<<2),1 + (d[2]>>14),1 + d[4]);
}

inline IndexedPackedVolume indexed_packed_volume_target(auto&& get, Word slot) {
    if (slot >= 8) throw Error{"invalid_dcc_slot",0};
    auto read = [&](Word reg) {
        const auto value = get(reg);
        if (!value) throw Error{"missing_dcc_register",0};
        return *value;
    };
    const Word stride = 15*slot;
    const auto mode = read(0x3b8+slot), dims = read(0x3b0+slot);
    const auto view = read(0x31b+stride), depth = (mode&0x1fffu)+1;
    const auto high = read(0x390+slot), key_high = read(0x3a8+slot);
    // State.cpp clamps the inclusive last slice to depth. Require a full
    // view from slice zero and reject mipmapped or partial attachments.
    if ((mode & ~0x1fffu) != 0x4ec6c000 || dims>>28 || high>255 || key_high>255 ||
        (view & ~0x03ffe000u) || (view>>13)+1 < depth ||
        read(0x31c+stride) != 0x10008024 || read(0x31d+stride) || read(0x31e + stride) != 0x180028)
        throw Error{"unsupported_packed_volume",0};
    return indexed_packed_volume_planes((Address(high)<<40) | (Address(read(0x318+stride))<<8),
        (Address(key_high)<<40) | (Address(read(0x325+stride))<<8),
        1 + (dims>>14),1 + (dims&16383),depth);
}
}
