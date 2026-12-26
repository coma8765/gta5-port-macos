#pragma once

#include "gpu/dcc.hpp"
#include "gpu/submission.hpp"

namespace ps5::gpu {
struct IndexedR8Pixels {
    std::vector<uint8_t> native, linear;
};

// A single R8_UNORM level in SW_64KB_R_X, slice zero and no pipe/bank
// XOR. The caller proves ownership, freshness and ordering of both planes.
class IndexedR8Dcc {
    const std::optional<Word> clear_word;

    IndexedR8Dcc(DccCaptureRanges r, Word w, Word h, bool writable, std::optional<Word> clear)
        : clear_word(clear), address(r.address), bytes(r.bytes), key_address(r.key_address),
          key_bytes(r.key_bytes), width(w), height(h), target(writable) {}

    template<class Get> friend IndexedR8Dcc indexed_r8_dcc_target(Get&&,Word);
    friend IndexedR8Dcc indexed_r8_dcc_sampled(std::span<const Word,8>);

public:
    const Address address;
    const std::size_t bytes;
    const Address key_address;
    const std::size_t key_bytes;
    const Word width, height;
    const bool target;

    // AnyPS5 7251c7a8 TextureSwizzleEquations.hpp mode 27, 1 byte.
    // R_X has a different low-byte permutation from Z_X at this width.
    std::size_t offset(Word x, Word y) const {
        if (x >= width || y >= height) throw Error{"invalid_r8_dcc_coordinates",0};
        const auto block = std::size_t(y/256)*((width+255)/256) + x/256;
        const Word low = (x&7) | ((y&2)<<2) | ((y&1)<<4) | ((y&4)<<3) |
                         ((x&8)<<3) | ((y&16)<<3);
        const Word pipes = (((x^y)&24) | (((x>>1)^y)&32) | (((x<<1)^y)&64))<<5;
        const Word high = ((y&64)<<6) | ((x&64)<<7) | ((y&128)<<7) | ((x&128)<<8);
        return block*65536 + (low | pipes | high);
    }

    IndexedR8Pixels read(std::span<const Snapshot> memory) const {
        const auto color = resource_range(address,bytes,memory);
        const auto keys = resource_range(key_address,key_bytes,memory);
        const auto key = keys.front();
        if (!std::ranges::all_of(keys,[key](uint8_t v){ return v == key; }))
            throw Error{"mixed_dcc_keys",0,key_address,key_bytes,"resource"};

        // DccMetadata.cpp ByteKeys / FillDccClear / DccAlphaOnMsb.
        // The validated STD target and alphaPos=0 sampled descriptors both
        // use the sole channel as color on the non-GCN path.
        const auto count = std::size_t(width)*height;
        IndexedR8Pixels pixels;
        if (key != 0xff && key != 0x10) {
            uint8_t value;
            if (key == 0x20) {
                if (!target || !clear_word) throw Error{"missing_dcc_clear_word",0};
                value = uint8_t(*clear_word);
            } else {
                if (key & 0x3f) throw Error{"unsupported_dcc_key",0,key_address,key_bytes,"resource"};
                value = (key & 0x80) ? 255 : 0;
            }
            // Draw.cpp clearTexel/writeTexels materialize all padding too.
            pixels.native.assign(bytes,value);
            pixels.linear.assign(count,value);
            return pixels;
        }

        // Draw.cpp storeSingleTexels uses each physical block's first
        // element, preserving inactive padding in the target backing.
        pixels.native.assign(color.begin(),color.end());
        pixels.linear.resize(count);
        for (Word y=0; y<height; ++y)
            for (Word x=0; x<width; ++x) {
                const auto pos = offset(x,y);
                pixels.linear[std::size_t(y)*width+x] = color[key == 0x10 ? pos & ~std::size_t{255} : pos];
            }
        return pixels;
    }

    // Overlay every active texel on the acquired native bytes. Publish
    // both returned planes together only after successful rendering.
    std::vector<Resource> writeback(std::span<const uint8_t> native,
                                    std::span<const uint8_t> linear) const {
        if (!target || native.size() != bytes || linear.size() != std::size_t(width)*height)
            throw Error{"invalid_r8_dcc_output",0,address,bytes,"resource"};
        std::vector<uint8_t> out(native.begin(),native.end());
        for (Word y=0; y<height; ++y)
            for (Word x=0; x<width; ++x)
                out[offset(x,y)] = linear[std::size_t(y)*width+x];
        std::vector<Resource> writes;
        writes.push_back({address,std::move(out)});
        writes.push_back({key_address,std::vector<uint8_t>(key_bytes,0xff)});
        return writes;
    }
};

template<class Get>
inline IndexedR8Dcc indexed_r8_dcc_target(Get&& get, Word slot) {
    if (slot >= 8 || get(0x31c + 15*slot) != 0x10008004u)
        throw Error{"unsupported_r8_dcc_target",0};
    const auto layout = dcc_capture_ranges(get,slot);
    const auto dims = *get(0x3b0 + slot);
    return {layout,1 + (dims>>14),1 + (dims&16383),true,get(0x323 + 15*slot)};
}

inline IndexedR8Dcc indexed_r8_dcc_target(auto&& get) {
    return indexed_r8_dcc_target(get,0);
}

inline IndexedR8Dcc indexed_r8_dcc_sampled(std::span<const Word,8> d) {
    return {r8_dcc_sample_ranges(d),1 + (d[1]>>30) + ((d[2]&4095)<<2),1 + (d[2]>>14),false,{}};
}
}
