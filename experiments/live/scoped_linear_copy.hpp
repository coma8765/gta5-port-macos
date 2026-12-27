#pragma once

#include "gpu/scalar_views.hpp"
#include "scoped_copy_extent.hpp"
#include <stdexcept>

namespace ps5::runtime::live_profile {
// Caller proves copy semantics and 8x8x1 threads, then supplies snapshots
// from the two scalar pointers. This specialization copies an entire linear
// attachment back to its sampled image. The caller applies the guest
// tile layout to the completed linear output before publication.
inline void validate_linear_copy(std::span<const uint32_t> user14,
                                 std::span<const uint32_t> constants12,
                                 std::span<const uint32_t> dst8,
                                 std::span<const uint32_t> grid3,
                                 uint64_t target, uint64_t base_image,
                                 uint32_t width, uint32_t height) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("invalid_scoped_linear_copy");
    };
    require(user14.size() == 14 && constants12.size() == 12 &&
            dst8.size() == 8 && grid3.size() == 3);
    // AnyPS5 7251c7a8 Graphics/src/{GuestTextureResource,TextureTiling}.cpp.
    // R16G16_UINT, XY01, non-array 2D with no metadata. Whole 128x128
    // R64KBX tiles also guarantee an unpadded 256-byte aligned linear pitch.
    require(width && height && width <= 16384 && height <= 16384 &&
            width % 128 == 0 && height % 128 == 0);
    const uint64_t bytes = uint64_t(width) * height * 4;
    require(bytes <= (4u << 20)); // ScopedWriteSet::stage_dense_image
    // Width minus one always has low bits 11 in T# word 1.
    const auto dimensions = ((width - 1) >> 2) | ((height - 1) << 14);
    auto image = [&](std::span<const uint32_t> words, uint64_t address, uint32_t tile) {
        require(address && address % 65536 == 0);
        gpu::check_resource_range(address, bytes);
        require(words[0] == uint32_t(address >> 8) &&
                words[1] == (0xc1b00000u | uint32_t(address >> 40)) &&
                words[2] == dimensions && words[3] == (0x9000022cu | (tile << 20)) &&
                !words[4] && words[5] == 0x700000 && !words[6] && !words[7]);
    };
    image(user14.first(8), target, 0);
    image(dst8, base_image, 0x1b);
    require(target + bytes <= base_image || base_image + bytes <= target);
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
    validate_copy_extent(constants12, grid3, width, height, width, height, 1, false,
                         "invalid_scoped_linear_copy");
    require(constants12[8] == width && constants12[9] == height);
}
}
