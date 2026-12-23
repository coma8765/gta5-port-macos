#pragma once

#include "gpu/compiled_sampling.hpp"
#include "gpu/guest_surface_write.hpp"
#include "gpu/shader/program_sections.hpp"
#include <optional>
#include <vector>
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

// Read the float mode from the same relocated, registered header that
// authenticated the pixel program. Reject duplicate or missing RSRC1.
inline uint32_t feedback_float_mode(const gpu::Resource& header) {
    auto fail = [] { throw std::runtime_error("invalid_feedback_float_mode"); };
    const auto size = header.bytes.size();
    if (size < 96 || header.bytes[90] != 1) fail();
    const auto base = gpu::program_detail::read_field(header,32,8) - header.address;
    const auto count = header.bytes[92];
    if (base < 96 || base % 4 || base > size || count > (size-base)/8) fail();
    std::optional<uint32_t> result;
    for (size_t i = 0; i < count; ++i) {
        const auto pos = base + i*8;
        if (gpu::program_detail::read_field(header,pos,4) != 0xa) continue;
        if (result) fail();
        result = uint32_t(gpu::program_detail::read_field(header,pos+4,4));
    }
    if (!result) fail();
    return *result;
}

struct FeedbackPixels {
    std::vector<uint8_t> linear, tiled;
};

// IMAGE_SAMPLE_LZ followed by V_ADD_F32_SDWA clamp and V_CVT_PKRTZ_F16_F32.
// The selected addend must be finite. AnyPS5 7251c7a8 OperandAccess.cpp
// applyF32ResultModifiers and SpirvAluEmitterMath.cpp EmitFPSaturate32
// map NaN to +0 only with DX10_CLAMP. Evaluate the exceptional lanes after
// accounting for the add, so a NaN plus a positive bias stays NaN until clamp.
inline uint16_t feedback_channel(uint16_t bits, float bias) {
    const int exp = (bits >> 10) & 31;
    if (exp == 31) return bits == 0x7c00 ? 0x3c00 : 0;
    const int sig = (bits & 1023) + (exp ? 1024 : 0);
    const float sample = std::ldexp(float(bits & 0x8000 ? -sig : sig), std::max(1, exp) - 25);
    const float sum = sample + bias;
    if (sum <= 0) return 0;
    if (sum >= 1) return 0x3c00;
    const uint32_t raw = std::bit_cast<uint32_t>(sum);
    const auto e = raw >> 23;
    if (e < 103) return 0;
    if (e < 113) return ((raw & 0x7fffff) | 0x800000) >> (126 - e);
    return ((e - 112) << 10) | ((raw >> 13) & 1023);
}

inline bool feedback_mask(std::span<const uint8_t> data) {
    return data.size() == 4 || data.size() == 256;
}

inline FeedbackPixels feedback_pixels(gpu::TiledSurface surface, std::span<const uint8_t> tiled,
        std::span<const uint8_t> mask1, std::span<const uint8_t> mask2,
        std::array<float,2> addends, uint32_t ps_resource1) {
    if (!(ps_resource1 & (1u << 21)) || surface.width != 128 || surface.height != 128 ||
        surface.format != gpu::TiledPixelFormat::rg16_float || surface.size != 65536 ||
        !surface.address || surface.address % 65536 || tiled.size() != surface.size ||
        !feedback_mask(mask1) || !feedback_mask(mask2) ||
        !std::isfinite(addends[0]) || !std::isfinite(addends[1]))
        throw std::runtime_error("unsupported_feedback_inputs");
    if (mask1.front() < 128) addends[0] = 0;
    if (mask2.front() < 128) addends[1] = 0;
    FeedbackPixels result;
    result.linear.resize(surface.size);
    result.tiled.resize(surface.size);
    // The verified quad negates clip Y. Negative viewport scale then maps
    // nearest UV sample (x+0.5,y+0.5) to the same framebuffer pixel.
    for (uint32_t y = 0; y < surface.height; ++y)
        for (uint32_t x = 0; x < surface.width; ++x) {
            const auto at = gpu::guest_surface_offset(surface,x,y);
            std::array<uint16_t,2> rg{};
            std::memcpy(rg.data(), tiled.data()+at, sizeof(rg));
            for (unsigned i = 0; i < 2; ++i) rg[i] = feedback_channel(rg[i], addends[i]);
            std::memcpy(result.linear.data() + y*surface.row_bytes() + x*4, rg.data(), sizeof(rg));
        }
    gpu::write_guest_surface(surface,result.linear,result.tiled);
    return result;
}

// Strict uniform query for callers without a verified float mode.
inline std::array<uint8_t,4> constant_pixel(std::span<const uint8_t> base,
        std::span<const uint8_t> mask1, std::span<const uint8_t> mask2, std::array<float,2> c) {
    if (base.size() != 65536 || !feedback_mask(mask1) || !feedback_mask(mask2) ||
        !std::ranges::equal(base.first(base.size()-4), base.subspan(4)))
        throw std::runtime_error("unsupported_constant_pixel_inputs");
    auto channel = [&](size_t i, uint8_t mask) -> uint16_t {
        const uint16_t bits = base[i*2] | (uint16_t(base[i*2+1]) << 8);
        if ((bits & 0x7c00) == 0x7c00 || !std::isfinite(c[i]))
            throw std::runtime_error("unsupported_constant_pixel_inputs");
        return feedback_channel(bits, mask >= 128 ? c[i] : 0.0f);
    };
    return std::bit_cast<std::array<uint8_t,4>>(std::array{channel(0,mask1.front()), channel(1,mask2.front())});
}
}
