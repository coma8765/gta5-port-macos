#pragma once

#include "scoped_copy_shader.hpp"
#include <bit>

namespace ps5::runtime::live_profile {
struct ScopedDccCopy {
    struct Planes { gpu::BufferRange color, keys; };
    Planes source, target;
    uint32_t layer;
    size_t mip_offset, mip_bytes, slice_bytes;
};

// R64KB_X packed 11/11/10 UINT, XYZ1. A full mip-zero transfer between
// matching square chains preserves each physical 256-byte block.
inline ScopedDccCopy plan_dcc_copy(const ScopedCopyShader& shader,
        const std::array<uint32_t,12>& c, const std::array<uint32_t,8>& dst) {
    const auto layer = validate_image_copy_dispatch(shader, c, dst);
    const auto src = scoped_copy_shape(shader.source);
    const auto out = scoped_copy_shape(dst);
    const auto side = src.width;
    if (!shader.array || src.format != 34 || out.first || !std::has_single_bit(side) ||
        side < 128 || side != src.height || side != out.width || side != out.height ||
        c[8] != side || c[9] != side)
        throw std::runtime_error("unsupported_scoped_copy_dcc_geometry");

    // AnyPS5 7251c7a8 TextureTiling.cpp FillTiledMipLayout. The shared
    // tail starts at 64x64 and occupies the first 64 KiB. Larger levels
    // follow in reverse order, in complete 128x128 four-byte tiles.
    size_t offset = 65536;
    for (size_t level = 128; level < side; level *= 2) offset += level*level*4;
    const size_t mip = size_t(side)*side*4, slice = offset + mip;
    if (slice > (4u << 20)/out.layers)
        throw gpu::Error{"scoped_copy_plane_limit", shader.dispatch_offset, 0,
                         slice * out.layers, "dcc_target_color"};
    const unsigned max_mip = std::bit_width(side)-1;
    auto planes = [&](const auto& d, uint32_t layers) {
        const uint64_t color = (uint64_t(d[0]) << 8) | (uint64_t(d[1] & 255) << 40);
        const uint64_t keys = (uint64_t(d[7]) << 16) | (uint64_t(d[6] >> 24) << 8);
        // No pipe XOR, custom pitch or base mip. PERF_MOD is a hint.
        if (!color || color % 65536 || !keys || keys % 4096 ||
            (d[1] & ~0xdff000ffu) || (d[3] & 0x0fffffff) != 0x01b003ac ||
            (d[5] & ~0x700000u) != max_mip << 4 || (d[6] & 0xffffff) != 0x6b0000)
            throw std::runtime_error("unsupported_scoped_copy_dcc_layout");
        // DccMetadata.cpp DccKeyCount for mipmapped texture resources.
        const size_t bytes = slice*layers;
        if (color > (1ull << 48)-bytes || keys > (1ull << 48)-bytes/256)
            throw std::runtime_error("invalid_scoped_copy_dcc_range");
        return ScopedDccCopy::Planes{{color,bytes},{keys,bytes/256}};
    };
    const auto input = planes(shader.source, 1), output = planes(dst, out.layers);
    const std::array ranges{input.color, input.keys, output.color, output.keys,
        gpu::BufferRange{shader.constants,48}, gpu::BufferRange{shader.destination,32}};
    for (size_t i = 0; i < ranges.size(); ++i)
        for (size_t j = i+1; j < ranges.size(); ++j) {
            // A packed T# may begin in the final unused scalar lane.
            if (i == 4 && shader.destination == shader.constants+44) continue;
            const auto [a,n] = ranges[i];
            const auto [b,m] = ranges[j];
            if (a < b ? b-a < n : a-b < m)
                throw std::runtime_error("invalid_scoped_copy_overlap");
        }
    return {input,output,layer,offset,mip,slice};
}

// Validate both metadata planes before touching the private target.
// DccMetadata.cpp ExpandSingleBlocks takes one packed texel per block.
inline void apply_dcc_copy(const ScopedDccCopy& op, std::span<const uint8_t> source,
        std::span<const uint8_t> source_keys, std::span<uint8_t> target,
        std::span<uint8_t> target_keys) {
    if (!op.slice_bytes || !op.mip_bytes || op.mip_bytes % 65536 ||
        source.size() != op.slice_bytes || op.mip_offset > source.size() ||
        op.mip_bytes != source.size()-op.mip_offset || target.size() % op.slice_bytes ||
        op.layer >= target.size()/op.slice_bytes)
        throw std::runtime_error("invalid_scoped_copy_storage");
    auto code = [](ScopedDccCopy::Planes planes, size_t bytes, std::span<const uint8_t> keys) {
        if (bytes != planes.color.bytes || keys.empty() || keys.size() != planes.keys.bytes)
            throw std::runtime_error("invalid_scoped_copy_storage");
        const auto k = keys.front();
        if ((k != 0 && k != 0x10 && k != 0xff) ||
            !std::ranges::all_of(keys,[=](auto v){ return v == k; }))
            throw std::runtime_error("unsupported_scoped_copy_dcc_keys");
        return k;
    };
    const auto in = code(op.source, source.size(), source_keys);
    const auto prior = code(op.target, target.size(), target_keys);
    auto resolve = [](uint8_t k, const uint8_t* src, uint8_t* dst) {
        if (k == 0xff) std::memcpy(dst,src,256);
        else if (!k) std::memset(dst,0,256);
        else {
            if (src != dst) std::memcpy(dst,src,4);
            for (size_t n = 4; n < 256; n *= 2) std::memcpy(dst+n,dst,n);
        }
    };
    // Resolve untouched layers and mips before marking all keys uncompressed.
    if (prior != 0xff)
        for (size_t i = 0; i < target.size(); i += 256)
            resolve(prior, target.data()+i, target.data()+i);

    // TextureSwizzleEquations.hpp {27,4}. XY cancels between identical
    // layouts. Only reversed Z bits in address bits 8..11 differ.
    const auto z = op.layer;
    const auto mask = ((z&1)<<11) | ((z&2)<<9) | ((z&4)<<7) | ((z&8)<<5);
    auto* output = target.data()+z*op.slice_bytes+op.mip_offset;
    for (size_t i = 0; i < op.mip_bytes; i += 256)
        resolve(in, source.data()+op.mip_offset+i, output+(i^mask));
    std::ranges::fill(target_keys,0xff);
}
}
