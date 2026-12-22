#pragma once

#include "gpu/compiled_sampling.hpp"
#include "gpu/scalar_views.hpp"
#include <algorithm>
#include <cmath>
#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
inline constexpr std::string_view constant_pixel_hash =
    "57d81f2d9c5a058bc30f6f183b38b197b9ec0a978a61cdb8f74103e4f1ce2473";

// Caller authenticates the registered pixel program and resolves all ranges
// from the same paused submission, including the indirect sampler table.
inline void validate_constant_descriptors(std::span<const uint32_t> user30,
                                          std::span<const uint32_t> table12) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_constant_pixel_binding");
    };
    require(user30.size() == 30 && table12.size() == 12);
    const auto base = gpu::tiled_image_geometry(user30.first<8>(), gpu::TiledFormatPolicy::compiled);
    require(base.format == gpu::TiledPixelFormat::rg16_float && base.width == 128 && base.height == 128);
    // Both 1x1 RGBA8 UNORM views select red and have no other mip levels.
    constexpr std::array<uint32_t,7> mask{0x03800000, 0, 0x90100fac, 0, 0x700000, 0, 0};
    for (size_t i : {8u,16u})
        require(user30[i] && std::ranges::equal(user30.subspan(i + 1, 7), mask));
    // AnyPS5 7251c7a8 GuestSamplerResource.cpp maps clamp mode 2 to
    // clamp-to-edge. Neither border color nor other mip levels contribute.
    for (auto sampler : {user30.subspan<24,4>(), table12.first<4>(), table12.subspan<4,4>()})
        require(gpu::decode_compiled_sampler(sampler) == gpu::CompiledSampler::nearest_clamp);
    const uint64_t address = user30[28] | (uint64_t(user30[29]) << 32);
    require(address && !(address & 3));
    gpu::check_resource_range(address, 48);
    const gpu::Float4Buffer uniform(table12.last<4>(), 1);
    (void)uniform.load_address<2>(0);
}

// IMAGE_SAMPLE_LZ supplies RG. Each IMAGE_SAMPLE red channel selects
// its scalar addend at >= 0.5. Saturate before V_CVT_PKRTZ_F16_F32.
// Nearest sampling of a uniform source and two 1x1 masks is invariant
// across the quad. Refuse nonuniform sources until tiled sampling is available.
inline std::array<uint8_t,4> constant_pixel(std::span<const uint8_t> base,
                                           std::span<const uint8_t> mask1,
                                           std::span<const uint8_t> mask2,
                                           std::array<float,2> c) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_constant_pixel_inputs");
    };
    require(base.size() == 65536 && (mask1.size() == 4 || mask1.size() == 256) &&
            (mask2.size() == 4 || mask2.size() == 256));
    require(std::ranges::equal(base.first(base.size()-4), base.subspan(4)));
    auto channel = [&](size_t i, uint8_t mask) -> uint16_t {
        const uint16_t bits = base[i*2] | (uint16_t(base[i*2+1]) << 8);
        const int exp = (bits >> 10) & 31;
        require(exp != 31 && std::isfinite(c[i]));
        const int sig = (bits & 1023) + (exp ? 1024 : 0);
        const float sample = std::ldexp(float(bits & 0x8000 ? -sig : sig), std::max(1, exp) - 25);
        const float sum = sample + (mask >= 128 ? c[i] : 0.0f);
        if (sum <= 0) return 0;
        if (sum >= 1) return 0x3c00;
        // Round toward zero at the fixed binary16 subnormal spacing or
        // truncate the normal fraction to ten bits, as in guest_half_rtz.
        const uint32_t raw = std::bit_cast<uint32_t>(sum);
        const auto e = raw >> 23;
        if (e < 103) return 0;
        if (e < 113) return ((raw & 0x7fffff) | 0x800000) >> (126 - e);
        return ((e - 112) << 10) | ((raw >> 13) & 1023);
    };
    return std::bit_cast<std::array<uint8_t,4>>(std::array{channel(0,mask1.front()), channel(1,mask2.front())});
}
}
