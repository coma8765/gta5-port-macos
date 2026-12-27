#pragma once

#include "gpu/indexed_queue.hpp"
#include "gpu/submission.hpp"
#include "gpu/tiled.hpp"
#include <cstring>

namespace ps5::gpu {
// AnyPS5 DccMetadata.cpp DccKeyCount for single-level R64KBX surfaces.
inline std::size_t dcc_key_count(TiledSurface surface) {
    const auto keys = surface.size / 256;
    if (surface.pixel_bytes() != 4) return keys;
    const std::size_t columns = (surface.width + 511) / 512;
    const std::size_t rows = (surface.height + 511) / 512;
    return std::max(keys, columns * rows * 4096);
}

// AnyPS5 7251c7a8 Graphics/src/{GuestTextureResource,State,DccMetadata}.cpp.
// One pipe-aligned R64KBX surface, one slice, one mip, packed RGB10A2
// UNORM with alpha in the high bits. The geometry decoders check that ABI.
class DccLayout {
    DccLayout(TiledSurface surface, Address keys, bool target)
        : address(surface.address), bytes(surface.size), key_address(keys),
          key_bytes(dcc_key_count(surface)), width(surface.width), height(surface.height),
          render_target(target) {
        check_resource_range(keys, key_bytes);
        if (!keys || (keys < address + bytes && address < keys + key_bytes))
            throw Error{"invalid_dcc_range", 0, keys, key_bytes, "resource"};
    }

    friend DccLayout dcc_sampled_layout(std::span<const Word,8>);
    template<class Get> friend DccLayout dcc_target_layout_from_cx(Get&&, Word);

public:
    const Address address;
    const std::size_t bytes;
    const Address key_address;
    const std::size_t key_bytes;
    const Word width, height;
    const bool render_target;
};

inline DccLayout dcc_sampled_layout(std::span<const Word,8> image) {
    const auto surface = packed_dcc_image_geometry(image);
    // T# META_DATA_ADDRESS is a 40-bit address in 256-byte units.
    const Address keys = (Address(image[7]) << 16) | (Address(image[6] >> 24) << 8);
    return {surface, keys, false};
}

// get(relative CX offset) returns optional<Word>. Even a zero extension
// must come from actual register state.
template<class Get>
inline DccLayout dcc_target_layout_from_cx(Get&& get, Word slot) {
    if (slot >= 8) throw Error{"invalid_dcc_slot", 0};
    const auto surface = packed_dcc_target_from_cx(get, slot);
    const auto low = get(0x325 + slot * 0xf);
    const auto high = get(0x3a8 + slot);
    if (!low || !high || *high > 255) throw Error{"invalid_dcc_address", 0};
    return {surface, (Address(*high) << 40) | (Address(*low) << 8), true};
}

// Byte ranges only. These cannot be passed to packed clear decoding or
// writeback. Channel order and number type do not affect the tile extent.
struct DccCaptureRanges {
    Address address;
    std::size_t bytes;
    Address key_address;
    std::size_t key_bytes;
};

// AnyPS5 7251c7a8 TextureTiling.cpp kLog2BlockThin64KB[0] and
// DccMetadata.cpp DccKeyCount. R8 has 256-square R64KBX blocks;
// only four-byte formats apply the extra 512-square metadata padding.
inline DccCaptureRanges r8_dcc_planes(Address base, Address keys, Word width, Word height) {
    if (!width || !height || width > 16384 || height > 16384)
        throw Error{"tiled_dimensions",0,base,0,"resource"};
    const auto bytes = std::size_t((width+255)/256) * ((height+255)/256) * 65536;
    const auto key_bytes = bytes/256;
    check_resource_range(base,bytes);
    check_resource_range(keys,key_bytes);
    if (!base || base%65536 || !keys || keys%256 ||
        (keys < base+bytes && base < keys+key_bytes))
        throw Error{"invalid_dcc_range",0,keys,key_bytes,"resource"};
    return {base,bytes,keys,key_bytes};
}

// Format 23 stores two UNORM16 components in the same four-byte
// R64KBX blocks and DCC pages as RGBA8.
inline DccCaptureRanges rg16_dcc_sample_ranges(std::span<const Word,8> d) {
    if ((d[1]&~0xc00000ffu)!=(23u<<20) || (d[2]&~0x0fffcfffu) ||
        d[3]!=0x91b0022c || d[4] || d[5]!=0x700000 || (d[6]&0xffffff)!=0x6b0000)
        throw Error{"unsupported_rg16_dcc_sample",0};
    const auto color = rgba_tiles((Address(d[0])<<8) | (Address(d[1]&255)<<40),
        1 + (d[1]>>30) + ((d[2]&4095)<<2),1 + (d[2]>>14));
    const Address keys = (Address(d[7])<<16) | (Address(d[6]>>24)<<8);
    const auto bytes = dcc_key_count(color);
    check_resource_range(keys,bytes);
    if (!keys || (keys < color.address+color.size && color.address < keys+bytes))
        throw Error{"invalid_dcc_range",0,keys,bytes,"resource"};
    return {color.address,color.size,keys,bytes};
}

inline DccCaptureRanges r8_dcc_sample_ranges(std::span<const Word,8> d) {
    if ((d[1] & ~0xc00000ffu) != (1u<<20) || (d[2] & ~0x0fffcfffu) ||
        d[3] != 0x91b00204 || d[4] || d[5] != 0x700000 || (d[6] & 0xffffff) != 0x2b0000)
        throw Error{"unsupported_r8_dcc_sample",0};
    return r8_dcc_planes((Address(d[0])<<8) | (Address(d[1]&255)<<40),
        (Address(d[7])<<16) | (Address(d[6]>>24)<<8),
        1 + (d[1]>>30) + ((d[2]&4095)<<2),1 + (d[2]>>14));
}

// AnyPS5 TextureTiling.cpp ComputeMipLayout and DccMetadata.cpp:
// single-level R64KBX volumes use independent thin slices. These ranges
// authorize neither a 2D reinterpretation nor compressed writeback.
inline DccCaptureRanges rgba16_dcc_planes(Address base, Address keys, Word width, Word height, Word depth) {
    const auto slice = color_tiles(base,width,height,TiledPixelFormat::rgba16_float);
    const auto bytes = Address(slice.size) * depth;
    check_resource_range(base,bytes);
    const auto key_bytes = bytes / 256;
    check_resource_range(keys,key_bytes);
    if (!keys || (keys < base + bytes && base < keys + key_bytes))
        throw Error{"invalid_dcc_range",0,keys,key_bytes};
    return {base,bytes,keys,key_bytes};
}

inline DccCaptureRanges rgba16_dcc_sample_ranges(std::span<const Word,8> d) {
    const bool volume = d[3] == 0xa1b00fac;
    if ((d[1] & ~0xc00000ffu) != (71u<<20) || (d[2] & ~0x0fffcfffu) ||
        (!volume && d[3] != 0x91b00fac) || d[4] > (volume ? 0x1fffu : 0u) ||
        d[5] != 0x700000 || (d[6] & 0xffffff) != 0x6b0000)
        throw Error{"unsupported_rgba16_sample",0};
    return rgba16_dcc_planes((Address(d[0]) << 8) | (Address(d[1] & 255) << 40),
        (Address(d[7]) << 16) | (Address(d[6] >> 24) << 8),
        1 + (d[1] >> 30) + ((d[2] & 4095) << 2),1 + (d[2] >> 14),1 + d[4]);
}

inline DccCaptureRanges rgba32_dcc_sample_ranges(std::span<const Word,8> d) {
    if ((d[1] & ~0xc00000ffu) != (77u<<20) || (d[2] & ~0x0fffcfffu) ||
        d[3] != 0x91b00fac || d[4] || d[5] != 0x700000 || (d[6] & 0xffffff) != 0x6b0000)
        throw Error{"unsupported_rgba32_sample",0};
    const auto surface = color_tiles((Address(d[0]) << 8) | (Address(d[1] & 255) << 40),
        1 + (d[1] >> 30) + ((d[2] & 4095) << 2),1 + (d[2] >> 14),TiledPixelFormat::rgba32_float);
    const Address keys = (Address(d[7]) << 16) | (Address(d[6] >> 24) << 8);
    const auto bytes = dcc_key_count(surface);
    check_resource_range(keys,bytes);
    if (!keys || (keys < surface.address + surface.size && surface.address < keys + bytes))
        throw Error{"invalid_dcc_range",0,keys,bytes};
    return {surface.address,surface.size,keys,bytes};
}

inline DccCaptureRanges rgba16_dcc_volume_ranges(auto&& get, Word slot) {
    if (slot >= 8) throw Error{"invalid_dcc_slot",0};
    auto read = [&](Word reg) {
        const auto value = get(reg);
        if (!value) throw Error{"missing_dcc_register",0};
        return *value;
    };
    const Word stride = 15 * slot;
    const auto mode = read(0x3b8 + slot), dims = read(0x3b0 + slot);
    const auto view = read(0x31b + stride), depth = (mode & 0x1fffu) + 1;
    const auto high = read(0x390 + slot), key_high = read(0x3a8 + slot);
    // State.cpp clamps the inclusive last slice to the volume depth.
    // Only full views from slice zero at mip zero are supported here.
    if ((mode & ~0x1fffu) != 0x4ec6c000 || dims >> 28 || high > 255 || key_high > 255 ||
        (view & ~0x03ffe000u) || (view >> 13) + 1 < depth ||
        read(0x31c + stride) != 0x10040730 || read(0x31d + stride) || read(0x31e + stride) != 0x180028)
        throw Error{"unsupported_rgba16_volume",0};
    return rgba16_dcc_planes((Address(high)<<40) | (Address(read(0x318 + stride))<<8),
        (Address(key_high)<<40) | (Address(read(0x325 + stride))<<8),
        1 + (dims >> 14),1 + (dims & 16383),depth);
}

// FillTiledMipLayout puts the tail and level one before the four
// 64 KiB level-zero tiles of a 256-square nine-level R64KBX chain.
// DccKeyCount covers the entire chain, including inactive mips.
inline DccCaptureRanges packed_mip_planes(Address base, Address keys, Word layers) {
    if (layers != 1 && layers != 6) throw Error{"unsupported_packed_layers",0};
    const std::size_t bytes = layers * 6 * 65536;
    check_resource_range(base,bytes);
    check_resource_range(keys,bytes/256);
    if (!base || base%65536 || !keys || keys%4096 || (keys<base+bytes && base<keys+bytes/256))
        throw Error{"invalid_dcc_range",0,keys,bytes/256};
    return {base,bytes,keys,bytes/256};
}

// R11G11B10_FLOAT cube, R64KB_X, mip zero of nine, all six faces.
// The packed storage image uses the same physical planes with uint selectors.
inline DccCaptureRanges packed_cube_view(std::span<const Word> d) {
    if (d.size()!=8 || (d[1] & ~255u)!=0xc2400000 || d[2]!=0x3fc03f ||
        d[3]!=0xb1b803ac || d[4]!=5 || d[5]!=0x700080 || (d[6]&0xffffff)!=0x6b0000)
        throw Error{"unsupported_indexed_cube_layout",0};
    const Address base = (Address(d[0]) << 8) | (Address(d[1] & 255) << 40);
    const Address keys = (Address(d[7]) << 16) | (Address(d[6] >> 24) << 8);
    return packed_mip_planes(base,keys,6);
}

inline DccCaptureRanges dcc_capture_ranges(auto&& get, Word slot) {
    if (slot >= 8) throw Error{"invalid_dcc_slot", 0};
    const Word stride = 15 * slot;
    auto read = [&](Word reg) {
        const auto value = get(reg);
        if (!value) throw Error{"missing_dcc_register", 0};
        return *value;
    };
    const auto info = read(0x31c + stride);
    if (info == 0x10008024) {
        const auto packed = dcc_target_layout_from_cx(get, slot);
        return {packed.address, packed.bytes, packed.key_address, packed.key_bytes};
    }
    const auto hi = read(0x390 + slot), key_hi = read(0x3a8 + slot), dims = read(0x3b0 + slot);
    const bool packed = info == 0x10040718;
    if (hi > 255 || key_hi > 255 || (packed ? dims != 0x803fc0ff : dims >> 28 != 0) ||
        read(0x31b + stride) ||
        read(0x31d + stride) || read(0x31e + stride) != 0x180028 || read(0x3b8 + slot) != 0x4dc6c000)
        throw Error{"unsupported_dcc_capture", 0};
    if (!packed && info != 0x10040730 && info != 0x10040738 &&
        info != 0x10008828 && info != 0x10008e28 && info != 0x10008014 && info != 0x10008004)
        throw Error{"unsupported_dcc_capture", 0};
    const auto address = (Address(hi) << 40) | (Address(read(0x318 + stride)) << 8);
    const auto keys = (Address(key_hi) << 40) | (Address(read(0x325 + stride)) << 8);
    if (packed) return packed_mip_planes(address,keys,1);
    if (info == 0x10008004)
        return r8_dcc_planes(address,keys,1 + (dims >> 14),1 + (dims & 16383));
    const auto surface = color_tiles(address, 1 + (dims >> 14), 1 + (dims & 16383),
        info == 0x10040738 ? TiledPixelFormat::rgba32_float :
        info == 0x10040730 ? TiledPixelFormat::rgba16_float : TiledPixelFormat::rgba8_unorm);
    const auto bytes = dcc_key_count(surface);
    check_resource_range(keys, bytes);
    if (!keys || (keys < address + surface.size && address < keys + bytes))
        throw Error{"invalid_dcc_range", 0, keys, bytes, "resource"};
    return {address, surface.size, keys, bytes};
}

struct FloatDccTarget {
    TiledSurface color;
    Address key_address;
    std::size_t key_bytes;
};

inline FloatDccTarget float_dcc_target_from_cx(auto&& get, Word slot = 0) {
    if (slot >= 8) throw Error{"invalid_dcc_slot", 0};
    const Word stride = 15 * slot;
    const auto dims = get(0x3b0 + slot);
    const bool wide = get(0x31c + stride) == 0x10040738u;
    if (!dims || (!wide && get(0x31c + stride) != 0x10040730u) ||
        get(0x323 + stride) != 0u || get(0x324 + stride) != 0u)
        throw Error{wide ? "unsupported_rgba32_dcc_target" : "unsupported_rgba16_dcc_target", 0};
    const auto ranges = dcc_capture_ranges(get, slot);
    const auto color = color_tiles(ranges.address, 1 + (*dims >> 14), 1 + (*dims & 16383),
                                   wide ? TiledPixelFormat::rgba32_float : TiledPixelFormat::rgba16_float);
    return {color, ranges.key_address, ranges.key_bytes};
}

inline FloatDccTarget rgba16_dcc_target_from_cx(auto&& get, Word slot = 0) {
    if (slot >= 8) throw Error{"invalid_dcc_slot",0};
    if (get(0x31c + slot*15) != 0x10040730u) throw Error{"unsupported_rgba16_dcc_target",0};
    return float_dcc_target_from_cx(get, slot);
}

// DccMetadata.cpp DccKeyCount and MarkDccUncompressed: only size/256
// bytes are keys for 64- and 128-bit pixels. DccMipKeySlice rounds an
// RGBA16F backing up to 4 KiB per 512x256 texels. This proves a possible
// layout only. Larger allocations additionally require a preceding grid
// owning the entire backing (Texture.cpp keysFillMatches overlap rule).
inline std::size_t float_dcc_key_extent(const FloatDccTarget& layout,
                                        std::span<const Snapshot> memory) {
    const auto base = layout.key_address;
    const auto it = std::ranges::find(memory, base, &Snapshot::address);
    if (it == memory.end()) throw Error{"missing_range", 0, base, layout.key_bytes, "resource"};
    const auto bytes = it->data.size();
    const auto& c = layout.color;
    if (bytes != layout.key_bytes) {
        const auto blocks = ((size_t(c.width)+511)/512)*((size_t(c.height)+255)/256);
        const bool block_extent = c.format == TiledPixelFormat::rgba16_float &&
            bytes > 4096 && bytes == blocks*4096 && layout.key_bytes == c.size/256;
        if (base%4096 || bytes < layout.key_bytes || (bytes != 4096 && !block_extent))
            throw Error{"invalid_dcc_snapshot", 0, base, bytes, "resource"};
    }
    resource_range(base, bytes, memory);
    if (base < c.address+c.size && c.address < base+bytes)
        throw Error{"invalid_dcc_range",0,base,bytes,"resource"};
    return bytes;
}

// prior_grid is the validated, ordered V# write covering this address,
// or {}. A containing snapshot alone cannot authorize a larger output.
inline size_t validate_float_dcc_key_backing(const FloatDccTarget& target,
        std::span<const Snapshot> current, BufferRange prior_grid, size_t at) try {
    const auto bytes = float_dcc_key_extent(target,current);
    if (bytes != target.key_bytes && bytes > 4096 &&
        (prior_grid.address != target.key_address || prior_grid.bytes != bytes))
        throw Error{"unproven_dcc_key_backing",at,target.key_address,bytes,"resource"};
    return bytes;
} catch (Error& e) {
    e.offset = at;
    throw;
}

// Compare with the version acquired after the grid, not the submission's
// original data. Only the active prefix may change during rasterization.
inline void validate_float_dcc_key_suffix(const FloatDccTarget& target,
        std::span<const Snapshot> current, const Resource& write, BufferRange prior_grid, size_t at) {
    const auto bytes = validate_float_dcc_key_backing(target,current,prior_grid,at);
    const auto prior = resource_range(target.key_address,bytes,current);
    const auto keys = std::span(write.bytes);
    if (write.address != target.key_address || keys.size() != bytes ||
        !std::ranges::all_of(keys.first(target.key_bytes),[](uint8_t k){ return k == 0xff; }) ||
        !std::ranges::equal(keys.subspan(target.key_bytes),prior.subspan(target.key_bytes)))
        throw Error{"invalid_dcc_key_write",at,target.key_address,bytes,"resource"};
}

template<class Get>
inline DccLayout dcc_target_layout_from_cx(Get&& get) {
    return dcc_target_layout_from_cx(get, 0);
}

inline DccLayout dcc_target_layout(const IndexedDrawStep& draw, Word slot = 0) try {
    return dcc_target_layout_from_cx([&](Word reg) {
        return register_value(draw.registers, 0xa000 + reg);
    }, slot);
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

namespace dcc_detail {
inline uint8_t uniform_key(const DccLayout& layout, Snapshot keys) {
    if (keys.address != layout.key_address || keys.data.size() != layout.key_bytes)
        throw Error{"invalid_dcc_snapshot", 0, keys.address, keys.data.size(), "resource"};
    const auto key = keys.data.front();
    if (!std::ranges::all_of(keys.data, [key](auto byte) { return byte == key; }))
        throw Error{"mixed_dcc_keys", 0, keys.address, keys.data.size(), "resource"};
    return key;
}

inline std::optional<Word> clear_texel(uint8_t key, Snapshot keys) {
    if (key == 0xff) return std::nullopt;
    if (key & 0x3f) throw Error{"unsupported_dcc_key", 0, keys.address, keys.data.size(), "resource"};
    const float rgb = (key & 0x80) ? 1.f : 0.f;
    return pack_rgb10a2({rgb, rgb, rgb, (key & 0x40) ? 1.f : 0.f});
}
}

// ByteKeys / FillDccClear. The caller supplies owned, current metadata
// after pending writes. Only an all-FF result authorizes reading raw color.
// Mixed, register-based and per-block clears require additional evidence.
inline std::optional<Word> dcc_clear_texel(const DccLayout& layout, Snapshot keys) {
    return dcc_detail::clear_texel(dcc_detail::uniform_key(layout, keys), keys);
}

// Packed 11:11:10 mip chains use one key per physical block, without
// key padding. Resolve the complete chain before retiring its clear keys.
inline std::vector<uint8_t> materialize_packed_mips(std::span<const uint8_t> color,
                                                     std::span<const uint8_t> keys) {
    if (color.empty() || color.size()%256 || keys.size()!=color.size()/256 ||
        !std::ranges::all_of(keys,[&](auto v){return v==keys.front();}))
        throw Error{"unmaterialized_packed_dcc",0};
    if (keys.front()==0xff) return {color.begin(),color.end()};
    if (keys.front()!=0x10 && keys.front()!=0) throw Error{"unmaterialized_packed_dcc",0};
    std::vector<uint8_t> out(color.size());
    if (keys.front()==0x10)
        for (size_t off=0;off<out.size();off+=4)
            std::memcpy(out.data()+off,color.data()+(off & ~size_t{255}),4);
    return out;
}

// AnyPS5 DccMetadata.cpp ExpandSingleBlocks. A uniform ClearSingle
// key plane does not imply a uniform color. Each physical 256-byte
// block has its own first texel. Materialize before detiling, including
// color padding, without extending the color span to match key padding.
inline std::vector<uint8_t> dcc_materialize_color(const DccLayout& layout, Snapshot keys,
                                                  Snapshot color) {
    constexpr std::size_t block = 256;
    const auto key = dcc_detail::uniform_key(layout, keys);
    if (color.address != layout.address || color.data.size() != layout.bytes ||
        layout.bytes % block || layout.bytes / block > layout.key_bytes)
        throw Error{"invalid_dcc_color", 0, color.address, color.data.size(), "resource"};
    if (key == 0xff) return {color.data.begin(), color.data.end()};
    std::array<uint8_t, 4> constant{};
    if (key != 0x10) {
        const Word value = *dcc_detail::clear_texel(key, keys);
        for (unsigned i = 0; i < 4; ++i) constant[i] = uint8_t(value >> (8 * i));
    }
    std::vector<uint8_t> result(layout.bytes);
    for (std::size_t i = 0; i < layout.bytes; i += block) {
        auto* dst = result.data() + i;
        std::memcpy(dst, key == 0x10 ? color.data.data() + i : constant.data(), 4);
        for (std::size_t n = 4; n < block; n *= 2) std::memcpy(dst + n, dst, n);
    }
    return result;
}

// MarkDccUncompressed. Call only after successful rendering or explicit
// materialization, including any preserved padding. Stage these keys and
// the exact same guest color allocation in a single ordered publication.
inline std::vector<uint8_t> dcc_output_keys(const DccLayout& layout, Snapshot materialized) {
    if (!layout.render_target || materialized.address != layout.address ||
        materialized.data.size() != layout.bytes)
        throw Error{"invalid_dcc_output", 0, materialized.address, materialized.data.size(), "resource"};
    return std::vector<uint8_t>(layout.key_bytes, 0xff);
}
}
