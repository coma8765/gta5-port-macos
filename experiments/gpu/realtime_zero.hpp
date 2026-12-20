#pragma once

#include "gpu/primitive_views.hpp"

#include <array>
#include <bit>
#include <cstring>

namespace ps5::gpu::realtime_detail {

// Check exactly the two attributes fetched by the verified vertex shader.
// Bytes 20..31 are stride padding and never contribute to modulation.
inline bool zero_modulation_vertices(const BufferView& vertices, Word count) {
    constexpr Word stride = 32;
    constexpr Address limit = Address{1} << 48;
    if (!count || count > generic_vertex_budget || vertices.records != count ||
        vertices.stride != stride || vertices.bytes.size() != std::size_t(count) * stride ||
        !vertices.address || vertices.address % 4 || vertices.address >= limit ||
        vertices.bytes.size() > limit - vertices.address)
        return false;

    // Magnitude bits in IEEE binary32 order exclude infinities and NaNs too.
    constexpr Word max_xy = std::bit_cast<Word>(0x1p33f);
    for (std::size_t pos = 0; pos < vertices.bytes.size(); pos += stride) {
        std::array<Word, 5> attr;
        std::memcpy(attr.data(), vertices.bytes.data() + pos, sizeof(attr));
        if ((attr[0] & 0x7fffffffu) > max_xy || (attr[1] & 0x7fffffffu) > max_xy ||
            attr[2] || attr[3] || attr[4])
            return false;
    }
    return true;
}

// Caller verifies the exact linked programs, sampled image, blend and target,
// and passes the selected range from views.checked_vertices().
inline bool zero_modulation(const BufferView& vertices, Word count, const PrimitiveViews& views) {
    if (!zero_modulation_vertices(vertices, count)) return false;
    try {
        // Bound both reciprocal inputs so XY and UV transforms stay finite.
        for (float v : views.viewport())
            if (!(v >= 1.0f && v <= 16384.0f)) return false;
        for (auto v : views.dimensions())
            if (v < 1 || v > 16384) return false;
        return true;
    } catch (const Error&) {
        return false;
    }
}

}
