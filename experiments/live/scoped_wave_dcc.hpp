#pragma once
#include "gpu/submission.hpp"
#include "scoped_wave_image.hpp"

namespace ps5::runtime::live_profile {

struct ScopedWaveDcc {
    std::array<uint32_t,8> descriptor;
    ScopedWaveImage image;
    gpu::BufferRange keys;
};

// AnyPS5 7251c7a8 GuestTextureResource.cpp. Only single-level R64KBX
// RGBA16_FLOAT volumes with zero pipe XOR, pipe-aligned DCC, alpha MSB,
// no write compression and no color transform. Keep all view checks,
// physical padding and the 4 MiB color limit in ScopedWaveImage.
inline ScopedWaveDcc plan_wave_dcc(std::span<const uint32_t,8> d, bool store, uint32_t dmask) {
    if (!store || (d[0] & 255) || ((d[1] >> 20) & 511) != 71 ||
        ((d[3] >> 20) & 31) != 0x1b || (d[6] & 0xffffff) != 0x6b0000)
        throw std::runtime_error("unsupported_scoped_wave_dcc_layout");
    const uint64_t base = (uint64_t(d[7]) << 16) | (uint64_t(d[6] >> 24) << 8);
    std::array<uint32_t,8> expanded{};
    std::copy_n(d.begin(),6,expanded.begin());
    const ScopedWaveImage image(expanded,store,dmask);
    // DccMetadata.cpp DccKeyCount. One byte per physical 256-byte
    // block. The extra metadata rounding for 2D 32-bpp views is absent.
    const size_t count = image.bytes/256;
    if (!base || base % 4096 || base > (uint64_t{1} << 48)-count ||
        (base < image.address + image.bytes && image.address < base + count))
        throw std::runtime_error("invalid_scoped_wave_dcc_range");
    return {expanded,image,{base,count}};
}

inline bool expandable_wave_keys(std::span<const uint8_t> keys) {
    if (keys.empty()) return false;
    const auto k = keys.front();
    // A clear-register key requires separately verified register state.
    return (k == 0xff || k == 0x10 || !(k & 0x3f)) &&
           std::ranges::all_of(keys,[=](uint8_t value) { return value == k; });
}

// Operate only on a private color snapshot. The caller must commit all
// expanded bytes together with uncompressed keys after successful stores.
inline void expand_wave_dcc(const ScopedWaveDcc& plan, std::span<uint8_t> color,
                            std::span<const uint8_t> keys) {
    const auto a = reinterpret_cast<uintptr_t>(color.data());
    const auto b = reinterpret_cast<uintptr_t>(keys.data());
    if (color.empty() || color.size() != plan.image.bytes || color.size() % 256 ||
        keys.size() != plan.keys.bytes || keys.size() != color.size()/256 ||
        (a <= b ? b-a < color.size() : a-b < keys.size()))
        throw std::runtime_error("invalid_scoped_wave_dcc_storage");
    const auto k = keys.front();
    if (!expandable_wave_keys(keys))
        throw std::runtime_error("unsupported_scoped_wave_dcc_keys");
    if (k == 0xff) return;

    // DccMetadata.cpp ExpandSingleBlocks and FillDccClear. A ClearSingle
    // texel is local to its physical block, including in padded regions.
    const uint16_t rgb = (k & 0x80) ? 0x3c00 : 0;
    const uint16_t alpha = (k & 0x40) ? 0x3c00 : 0;
    const std::array<uint16_t,4> clear{rgb,rgb,rgb,alpha};
    for (size_t offset = 0; offset < color.size(); offset += 256) {
        auto* block = color.data()+offset;
        if (k != 0x10) std::memcpy(block,clear.data(),8);
        for (size_t n = 8; n < 256; n *= 2) std::memcpy(block+n,block,n);
    }
}
}
