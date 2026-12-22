#pragma once

#include "gpu/scalar_views.hpp"

namespace ps5::runtime::live_profile {
// Caller proves shader identity and 8x8x1 threads, then supplies snapshots
// from the two scalar pointers. This specialization copies an entire linear
// attachment back to its sampled image. Only uniform bit patterns are
// invariant under tiling; the caller must separately prove uniformity.
inline void validate_linear_copy(std::span<const uint32_t> user14,
                                 std::span<const uint32_t> constants12,
                                 std::span<const uint32_t> dst8,
                                 std::span<const uint32_t> grid3,
                                 uint64_t target, uint64_t base_image) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("invalid_scoped_linear_copy");
    };
    require(user14.size() == 14 && constants12.size() == 12 &&
            dst8.size() == 8 && grid3.size() == 3);
    // AnyPS5 7251c7a8 Graphics/src/{GuestTextureResource,TextureTiling}.cpp.
    // R16G16_UINT, XY01, non-array 2D with no metadata. The 512-byte
    // linear pitch is unpadded. One R64KBX tile holds all 128x128 texels.
    constexpr uint64_t bytes = 128 * 128 * 4;
    auto image = [&](std::span<const uint32_t> words, uint64_t address, uint32_t tile) {
        require(address && address % bytes == 0);
        gpu::check_resource_range(address, bytes);
        require(words[0] == uint32_t(address >> 8) &&
                words[1] == (0xc1b00000u | uint32_t(address >> 40)) &&
                words[2] == 0x001fc01f && words[3] == (0x9000022cu | (tile << 20)) &&
                !words[4] && words[5] == 0x700000 && !words[6] && !words[7]);
    };
    image(user14.first(8), target, 0);
    image(dst8, base_image, 0x1b);
    require(target != base_image);
    auto scalar = [&](uint64_t address, uint64_t length) {
        require(address && !(address & 3));
        gpu::check_resource_range(address, length);
        for (auto base : {target, base_image})
            require(address + length <= base || address >= base + bytes);
    };
    const gpu::Float4Buffer constants(user14.subspan(8, 4), 3);
    scalar(constants.address(), constants.size_bytes());
    scalar(user14[12] | (uint64_t(user14[13]) << 32), 32);

    // Only these origin and extent lanes feed the 2D shader. In particular
    // the final dword of the 48-byte scalar load is unconstrained.
    require(!constants12[0] && !constants12[1] && !constants12[4] && !constants12[5] &&
            constants12[8] == 128 && constants12[9] == 128 && constants12[10] == 1 &&
            grid3[0] == 16 && grid3[1] == 16 && grid3[2] == 1);
}
}
