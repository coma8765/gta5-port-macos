#pragma once

#include "gpu/compiled_sampling.hpp"
#include "indexed_dispatch_audit.hpp"
#include "gpu/shader/program_sections.hpp"
#include "gpu/scalar_views.hpp"
#include "scoped_feedback_layout.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace ps5::runtime::live_profile {
using FeedbackExtent = std::array<uint32_t,2>;

struct FeedbackBindings {
    gpu::TiledSurface base;
    struct Mask { uint64_t address; size_t bytes; FeedbackExtent extent; };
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
    const auto base = feedback_surface(user30.first<8>());
    // Each normalized sample uses its own T# dimensions. Even equal-sized
    // allocations may have different pitches and active rectangles.
    auto mask = [&](std::span<const uint32_t,8> image) -> FeedbackBindings::Mask {
        if (image[3] == 0x90100fac) {
            const uint64_t address = (uint64_t(image[0]) << 8) | (uint64_t(image[1] & 255) << 40);
            require(address && (image[1] & ~255u) == (56u << 20) && !image[2] && !image[4] &&
                    image[5] == 0x700000 && !image[6] && !image[7]);
            gpu::check_resource_range(address, 4);
            return {address,4,{1,1}};
        }
        require(image[3] == 0x91b00fac);
        const auto view = gpu::tiled_image_geometry(image);
        require(view.size <= feedback_max_bytes);
        return {view.address,view.size,{view.width,view.height}};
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

struct FeedbackMaskView {
    std::span<const uint8_t> data;
    FeedbackExtent extent;
};

// The prepared run borrows this single validated draw until synchronous
// completion. Keep the provider visible before append for route auditing.
struct FeedbackDraw {
    gpu::TiledSurface surface;
    std::span<const uint8_t> tiled;
    FeedbackMaskView first, second;
    std::array<float,2> addends;
    uint32_t ps_resource1;
};

std::unique_ptr<gpu::metal::OrderedRuns> prepare_feedback_runs(const FeedbackDraw& draw);

inline std::vector<uint8_t> execute_feedback_run(gpu::metal::OrderedRuns& runs, IndexedDispatchAudit* audit) {
    if (audit) audit->require_shared(runs);
    runs.append(1);
    auto rows = runs.finish();
    // This pass can complete before a subsequent copy or display failure.
    if (audit) ++audit->shared_feedback_draws;
    return rows;
}

inline std::vector<uint8_t> feedback_pixels(const FeedbackDraw& draw, IndexedDispatchAudit* audit = nullptr) {
    auto runs = prepare_feedback_runs(draw);
    return execute_feedback_run(*runs, audit);
}

// Convenience for callers with scalar or output-sized masks.
inline std::vector<uint8_t> feedback_pixels(gpu::TiledSurface surface, std::span<const uint8_t> tiled,
        std::span<const uint8_t> mask1, std::span<const uint8_t> mask2,
        std::array<float,2> addends, uint32_t ps_resource1, IndexedDispatchAudit* audit = nullptr) {
    auto mask = [&](std::span<const uint8_t> bytes) -> FeedbackMaskView {
        return {bytes, bytes.size() == 4 || bytes.size() == 256 ? FeedbackExtent{1,1} :
                                                               FeedbackExtent{surface.width,surface.height}};
    };
    return feedback_pixels({surface,tiled,mask(mask1),mask(mask2),addends,ps_resource1}, audit);
}

std::vector<uint8_t> feedback_tile(gpu::TiledSurface surface, std::span<const uint8_t> linear);
}
