#pragma once

#include "indexed_copy.hpp"

namespace ps5::gpu {
namespace indexed_array_copy_detail {
// AnyPS5 7251c7a8 TextureTiling.cpp FillTiledMipLayout. For 256x256,
// four-byte R64KBX and nine levels, the shared tail (2..8) comes first,
// then mip 1 and finally the four 64 KiB blocks of mip 0, in each layer.
inline constexpr size_t mip_bytes = 4 * 65536, mip_offset = 2 * 65536;
inline constexpr size_t slice_bytes = mip_offset + mip_bytes;

struct Plane {
    std::span<const uint8_t> color;
    uint8_t code;
};

struct Views {
    IndexedCopyDestination output;
    Plane source, destination;
    Word layer;
};

// DccMetadata.cpp DccKeyCount(GuestTextureResource), ByteKeys, ReadTextureSurface.
// For these mipmapped T# views one key covers 256 color bytes. No per-CX
// slice padding. Require uniform Clear0000, ClearSingle or Uncompressed.
inline Plane plane(const IndexedCopyDestination& layout, std::span<const Snapshot> current) {
    const auto keys = resource_range(layout.keys.address,layout.keys.bytes,current);
    const auto color = resource_range(layout.color.address,layout.color.bytes,current);
    const auto code = keys.front();
    if ((code != 0 && code != 0x10 && code != 0xff) || !std::ranges::all_of(keys,[&](auto k){ return k == code; }))
        throw Error{"unsupported_indexed_array_keys",0,layout.keys.address,layout.keys.bytes};
    return {color,code};
}

struct Layout {
    IndexedCopyDestination input, output;
    Word layer;
};

// The journal replays address validation against the initial snapshot.
// Compression codes can change under a validated fill before the copy.
inline Layout layout(std::span<const Word,14> user, std::array<Word,3> groups,
                   std::span<const Snapshot> original, std::span<const Snapshot> current,
                   std::span<const BufferRange> reserved) {
    const auto [constants,table,args,dst] = indexed_copy_detail::parameters(user,original,current,reserved);
    // ImageLoad(2D), ImageStore(2DArray), identical Format11_11_10UInt,
    // selectors XYZ1, mip 0. Full-width integer channels survive unchanged.
    const auto output = indexed_copy_destination(dst);
    if (!output || output->color.bytes != 6*slice_bytes || output->keys.bytes != 6*slice_bytes/256 ||
        dst[3] != 0xd1b003ac || (user[1] & ~255u) != 0xc2200000 || user[2] != 0x3fc03f ||
        user[3] != 0x91b003ac || user[4] || user[5] != 0x700080 || (user[6] & 0xffffff) != 0x6b0000)
        throw Error{"unsupported_indexed_array_layout",0};
    const Address base = (Address(user[0]) << 8) | (Address(user[1] & 255) << 40);
    const Address keys = (Address(user[7]) << 16) | (Address(user[6] >> 24) << 8);
    if (!base || base % 65536 || output->color.address % 65536 || !keys || keys % 4096)
        throw Error{"invalid_indexed_array_address",0};
    const IndexedCopyDestination input{{base,slice_bytes},{keys,slice_bytes/256}};
    // The authenticated kernel adds args[4:5] to source XY, args[0:1] to
    // destination XY, and args[2] to the group Z index. No partial dispatch.
    if (groups != std::array<Word,3>{32,32,1} || args[0] || args[1] || args[2] >= 6 ||
        args[4] || args[5] || args[8] != 256 || args[9] != 256 || args[10] != 1)
        throw Error{"invalid_indexed_array_extent",0};
    const std::array ranges{input.color,input.keys,output->color,output->keys,constants,table};
    for (size_t i = 0; i < 4; ++i) {
        const auto r = ranges[i];
        check_resource_range(r.address,r.bytes);
        indexed_copy_detail::protect(r,reserved);
        for (size_t j = i+1; j < ranges.size(); ++j)
            if (indexed_copy_detail::overlaps(r,ranges[j]))
                throw Error{"indexed_copy_alias",0,r.address,r.bytes};
    }
    for (size_t i = 0; i < 4; ++i)
        resource_range(ranges[i].address,ranges[i].bytes,current);
    return {input,*output,args[2]};
}

inline Views views(std::span<const Word,14> user, std::array<Word,3> groups,
                   std::span<const Snapshot> original, std::span<const Snapshot> current,
                   std::span<const BufferRange> reserved) {
    const auto [input,output,layer] = layout(user,groups,original,current,reserved);
    return {output,plane(input,current),plane(output,current),layer};
}

// DccMetadata.cpp ExpandSingleBlocks. A ClearSingle surface can have
// a different first packed texel in every physical 256-byte block.
inline void expand(Plane input, std::span<uint8_t> output, size_t start, Word slice_xor) {
    if (input.code == 0) {
        std::ranges::fill(output,0);
        return;
    }
    const auto src = input.color.subspan(start,output.size());
    for (size_t i = 0; i < output.size(); i += 256) {
        auto* block = output.data()+(i^slice_xor);
        if (input.code == 0xff) std::memcpy(block,src.data()+i,256);
        else {
            std::memcpy(block,src.data()+i,4);
            for (size_t n = 4; n < 256; n *= 2) std::memcpy(block+n,block,n);
        }
    }
}

inline std::array<Resource,2> materialize(const Views& v) {
    // Resolve the complete prior destination before marking every key FF.
    // Other layers and all lower mips retain their logical guest contents.
    Resource color{v.output.color.address,std::vector<uint8_t>(v.output.color.bytes)};
    expand(v.destination,color.bytes,0,0);
    auto target = std::span(color.bytes).subspan(v.layer*slice_bytes+mip_offset,mip_bytes);
    // TextureSwizzleEquations.hpp {27,4} and TextureDetile.comp equationBit:
    // for matching 64 KiB-aligned layouts only slice bits 0..2 of layers 0..5
    // differ, XORing address bits 11..9. Each 256-byte block stays contiguous.
    const Word x = ((v.layer&1)<<11) | ((v.layer&2)<<9) | ((v.layer&4)<<7);
    expand(v.source,target,mip_offset,x);
    return {std::move(color),Resource{v.output.keys.address,std::vector<uint8_t>(v.output.keys.bytes,0xff)}};
}
} // namespace indexed_array_copy_detail

inline IndexedCopyDestination indexed_array_copy_extent(const SubmissionCapture& capture, const GridStep& grid,
                                                         std::span<const Snapshot> current) {
    return indexed_copy_detail::resolve_program(capture,grid,current,true,indexed_array_copy_detail::layout).output;
}

inline std::array<Resource,2> indexed_array_copy(const SubmissionCapture& capture, const GridStep& grid,
                                                std::span<const Snapshot> current) {
    return indexed_array_copy_detail::materialize(
        indexed_copy_detail::resolve_program(capture,grid,current,true,indexed_array_copy_detail::views));
}
} // namespace ps5::gpu
