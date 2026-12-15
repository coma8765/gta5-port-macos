#pragma once
#include "gpu/shader/primitive.hpp"

#include <cmath>
#include <cstring>
#include <numbers>

namespace ps5::gpu {
// The same float4 XYUV occupies the first 16 bytes of each fetched record
// and of each packed upload. The caller supplies only the active slice.
enum class CoordinateUse { finite_only, modulated, sampled, graph };

struct VertexBounds {
    double max_v;
    std::array<float,2> max_abs_uv;
};

inline VertexBounds vertex_bounds(std::span<const uint8_t> vertices, size_t stride,
                                  std::array<float,2> viewport, std::array<int32_t,2> dimensions,
                                  PrimitiveRoute route, CoordinateUse use, size_t offset) {
    if (stride < 4*sizeof(float) || vertices.empty() || vertices.size()%stride)
        throw Error{"invalid_batch_vertices", offset};
    // PARAM0 routes UNORM color.xy. PARAM1 uses normalized UVs without
    // clamping to the sampled image before the modulation arithmetic.
    const bool unorm = route == PrimitiveRoute::modulation_param0;
    VertexBounds result{unorm ? 1.0 : 0.0, {}};
    for (size_t pos = 0; pos < vertices.size(); pos += stride) {
        float input[4];
        std::memcpy(input, vertices.data()+pos, sizeof(input));
        for (unsigned j : {0u,1u}) {
            if (!std::isfinite(2 * (input[j] / viewport[j])) || !std::isfinite(input[j+2]))
                throw Error{"invalid_primitive_vertex", offset};
            if (unorm || use == CoordinateUse::finite_only) continue;
            const auto magnitude = std::abs(double(input[j+2])) / dimensions[j];
            if (magnitude > 16)
                throw Error{use == CoordinateUse::modulated ? "invalid_modulation_uv" : "invalid_batch_uv", offset};
            if (use == CoordinateUse::graph) {
                // Mirror the vertex stage's reciprocal then multiply.
                const float uv = input[j+2] * (1.0f / float(dimensions[j]));
                result.max_abs_uv[j] = std::max(result.max_abs_uv[j], std::abs(uv));
            }
            if (j == 1) result.max_v = std::max(result.max_v, magnitude);
        }
    }
    return result;
}

namespace modulation_inputs {
inline constexpr double angle_limit = 256 * 2 * std::numbers::pi;

// Keep each descriptor independently diagnosable when another is missing.
inline void validate_pair(std::array<float,2> pair, size_t offset) {
    const auto [amplitude,frequency] = pair;
    // Leave exponent headroom for 2*A and (u + 2*A - 1)/(2*A).
    if (!(amplitude >= 0x1p-120f && amplitude <= 0x1p120f) || !std::isfinite(frequency))
        throw Error{"invalid_modulation_parameters", offset};
}

inline void validate_phase(float phase, size_t offset) {
    if (!(std::abs(double(phase)) <= angle_limit))
        throw Error{"invalid_modulation_parameters", offset};
}

// Only the actual active V bound determines how large frequency can be.
// Keep the multiply and sum in double even for finite float extremes.
inline void validate_angle(float frequency, float phase, double max_v, size_t offset) {
    if (!(std::abs(double(frequency))*max_v + std::abs(double(phase)) <= angle_limit))
        throw Error{"invalid_modulation_parameters", offset};
}
}
}
