#pragma once

#include "gpu/compiled_sampling.hpp"
#include "gpu/guest_surface_write.hpp"
#include "gpu/shader/program_sections.hpp"
#include "gpu/scalar_views.hpp"
#include "scoped_texel.hpp"
#include <cstring>
#include <optional>
#include <vector>
#include <algorithm>
#include <cmath>
#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// The copy replaces a complete allocation. Padded targets need a separate
// version for the untouched bytes and cannot use this dense operation.
inline void validate_feedback_image(gpu::TiledSurface surface, size_t bytes) {
    if (surface.format != gpu::TiledPixelFormat::rg16_float || !surface.address ||
        surface.address % 65536 || surface.size != bytes || bytes > (4u << 20) ||
        surface != gpu::color_tiles(surface.address, surface.width, surface.height, surface.format) ||
        bytes != size_t(surface.row_bytes()) * surface.height)
        throw std::runtime_error("unsupported_feedback_inputs");
}

struct FeedbackBindings {
    gpu::TiledSurface base;
    struct Mask { uint64_t address; size_t bytes; };
    std::array<Mask,2> masks;
    uint64_t addends;
};

// Caller authenticates the registered pixel program and resolves all ranges
// from the same paused submission, including the indirect sampler table.
inline FeedbackBindings validate_constant_descriptors(std::span<const uint32_t> user30,
                                                       std::span<const uint32_t> table12) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_constant_pixel_binding");
    };
    require(user30.size() == 30 && table12.size() == 12);
    const auto base = gpu::tiled_image_geometry(user30.first<8>(), gpu::TiledFormatPolicy::compiled);
    validate_feedback_image(base, base.size);
    // Nearest sampling at pixel centers needs either the origin of a
    // single-texel view or the same R_X byte offset as the base image.
    auto mask = [&](std::span<const uint32_t,8> image) -> FeedbackBindings::Mask {
        if (image[3] == 0x90100fac) {
            const uint64_t address = (uint64_t(image[0]) << 8) | (uint64_t(image[1] & 255) << 40);
            require(address && (image[1] & ~255u) == (56u << 20) && !image[2] && !image[4] &&
                    image[5] == 0x700000 && !image[6] && !image[7]);
            gpu::check_resource_range(address, 4);
            return {address,4};
        }
        require(image[3] == 0x91b00fac);
        const auto view = gpu::tiled_image_geometry(image);
        require(view.width == base.width && view.height == base.height);
        return {view.address,view.size};
    };
    const std::array masks{mask(user30.subspan<8,8>()), mask(user30.subspan<16,8>())};
    // AnyPS5 7251c7a8 GuestSamplerResource.cpp maps clamp mode 2 to
    // clamp-to-edge. Neither border color nor other mip levels contribute.
    for (auto sampler : {user30.subspan<24,4>(), table12.first<4>(), table12.subspan<4,4>()})
        require(gpu::decode_compiled_sampler(sampler) == gpu::CompiledSampler::nearest_clamp);
    const uint64_t address = user30[28] | (uint64_t(user30[29]) << 32);
    require(address && !(address & 3));
    gpu::check_resource_range(address, 48);
    const gpu::Float4Buffer uniform(table12.last<4>(), 1);
    return {base, masks, uniform.load_address<2>(0)};
}

// Read the float mode from the same relocated, registered header that
// authenticated the pixel program. Reject duplicate or missing RSRC1.
inline uint32_t feedback_float_mode(const gpu::Resource& header) {
    auto fail = [] { throw std::runtime_error("invalid_feedback_float_mode"); };
    const auto size = header.bytes.size();
    if (size < 96 || header.bytes[90] != 1) fail();
    const auto pointer = gpu::program_detail::read_field(header, 32, 8);
    if (pointer < header.address) fail();
    const auto base = pointer - header.address;
    const auto count = header.bytes[92];
    if (base < 96 || base % 4 || base > size || count > (size - base) / 8) fail();
    std::optional<uint32_t> result;
    for (size_t i = 0; i < count; ++i) {
        const auto pos = base + i * 8;
        if (gpu::program_detail::read_field(header, pos, 4) != 0xa) continue;
        if (result) fail();
        result = uint32_t(gpu::program_detail::read_field(header, pos + 4, 4));
    }
    if (!result) fail();
    return *result;
}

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
    return scoped_detail::texel_half_rtz(std::bit_cast<uint32_t>(sum));
}

inline std::vector<uint8_t> feedback_pixels(gpu::TiledSurface surface, std::span<const uint8_t> tiled,
        std::span<const uint8_t> mask1, std::span<const uint8_t> mask2,
        std::array<float,2> addends, uint32_t ps_resource1) {
    validate_feedback_image(surface, tiled.size());
    auto valid_mask = [&](std::span<const uint8_t> bytes) {
        return bytes.size() == 4 || bytes.size() == 256 || bytes.size() == surface.size;
    };
    if (!(ps_resource1 & (1u << 21)) ||
        !valid_mask(mask1) || !valid_mask(mask2) ||
        !std::isfinite(addends[0]) || !std::isfinite(addends[1]))
        throw std::runtime_error("unsupported_feedback_inputs");
    const std::array masks{mask1,mask2};
    std::vector<uint8_t> linear(surface.size);
    // The verified quad negates clip Y. Negative viewport scale then maps
    // nearest UV sample (x+0.5,y+0.5) to the same framebuffer pixel.
    for (uint32_t y = 0; y < surface.height; ++y)
        for (uint32_t x = 0; x < surface.width; ++x) {
            const auto at = gpu::guest_surface_offset(surface, x, y);
            std::array<uint16_t,2> rg{};
            std::memcpy(rg.data(), tiled.data() + at, sizeof(rg));
            for (unsigned i = 0; i < 2; ++i) {
                const auto red = masks[i][masks[i].size() == surface.size ? at : 0];
                rg[i] = feedback_channel(rg[i], red >= 128 ? addends[i] : 0.f);
            }
            std::memcpy(linear.data() + y * surface.row_bytes() + x * 4, rg.data(), sizeof(rg));
        }
    return linear;
}

// Swizzle only at the copy dispatch, using the journal's latest linear version.
inline std::vector<uint8_t> feedback_tile(gpu::TiledSurface surface, std::span<const uint8_t> linear) {
    validate_feedback_image(surface, linear.size());
    std::vector<uint8_t> tiled(surface.size);
    gpu::write_guest_surface(surface, linear, tiled);
    return tiled;
}
}
