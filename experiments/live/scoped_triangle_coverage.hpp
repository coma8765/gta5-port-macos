#pragma once

#include "gpu/tiled.hpp"
#include "scoped_chain_shader.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <stdexcept>

namespace ps5::runtime::live_profile {
inline void validate_scoped_triangle(const ScopedChainTriangle& triangle) {
    for (const auto& p : triangle.position)
        if (!(p[3] == 1 && p[2] >= 0 && p[2] <= 1 && std::abs(p[0]) <= 16 && std::abs(p[1]) <= 16))
            throw std::runtime_error("unsupported_scoped_triangle_clip");
}

namespace scoped_detail {
// Shared by flat and interpolated draws after clip and viewport validation.
// Snap the screen coordinates once to 8 fractional bits.
struct TriangleCoverage {
    struct Span { uint32_t left, right; };

    TriangleCoverage(const ScopedChainTriangle& triangle, const gpu::TiledSurface& surface)
        : scissor(triangle.scissor) {
        scissor[2] = std::min(scissor[2],surface.width);
        scissor[3] = std::min(scissor[3],surface.height);
        const auto& [ox,oy,w,h] = triangle.viewport;
        const auto width = w ? w : surface.width, height = h ? h : surface.height;
        for (unsigned i = 0; i < 3; ++i) {
            const auto& p = triangle.position[i];
            v[i] = {std::llround(ox * 256 + (1.0 + p[0]) * width * 128),
                    std::llround(oy * 256 + (1.0 - p[1]) * height * 128)};
        }
        area = edge(v[0], v[1], v[2]);
        if (area < 0) std::swap(v[1], v[2]);
    }

    bool degenerate() const { return area == 0; }

    struct Bounds { uint32_t top{}, bottom{}; uint64_t bytes{65536}; };

    Bounds bounds() const {
        if (degenerate()) return {};
        // Every covered center lies between the snapped vertex extrema.
        // Clip first, then solve lo <= 256*i+128 <= hi for [first,last).
        // Both divisions have nonnegative, surface-bounded numerators.
        auto clip = [](int64_t a, int64_t b, int64_t c, uint32_t first, uint32_t last)
                -> std::array<uint32_t,2> {
            const auto lo = std::max(std::min({a,b,c}), int64_t(first)*256+128);
            const auto hi = std::min(std::max({a,b,c}), int64_t(last)*256-128);
            if (lo > hi) return {};
            return {uint32_t((lo+127)/256),uint32_t((hi+128)/256)};
        };
        const auto [left,right] = clip(v[0].x,v[1].x,v[2].x,scissor[0],scissor[2]);
        const auto [top,bottom] = clip(v[0].y,v[1].y,v[2].y,scissor[1],scissor[3]);
        if (left >= right || top >= bottom) return {};
        const auto columns = (right-1)/128 - left/128 + 1;
        const auto rows = (bottom-1)/128 - top/128 + 1;
        return {top,bottom,uint64_t{65536} * columns * rows};
    }

    // Solve each inclusive half-plane once per scanline. Subtract one
    // on excluded edges for exact top-left coverage of shared boundaries.
    Span scan(uint32_t y) const {
        const auto& [left,top,right,bottom] = scissor;
        if (degenerate() || y < top || y >= bottom || left >= right) return {};
        Span row{left, right};
        for (unsigned i = 0; i < 3; ++i) {
            const auto a = v[i], b = v[(i + 1) % 3];
            const bool inclusive = b.y < a.y || (b.y == a.y && b.x > a.x);
            const int64_t start = edge(a, b, {128, 256ll * y + 128}) - !inclusive;
            const int64_t step = 256 * (a.y - b.y);
            if (start < 0) {
                if (step <= 0) return Span{};
                const auto left = 1 + (-start - 1) / step;
                if (left >= row.right) return Span{};
                row.left = std::max(row.left, uint32_t(left));
            } else if (step < 0) {
                const auto right = 1 + start / -step;
                if (right <= row.left) return Span{};
                if (right < row.right) row.right = uint32_t(right);
            }
        }
        return row;
    }

    // Interpolate at a covered pixel center without the top-left bias.
    // Undo the winding change so each weight matches its original vertex.
    std::array<double,3> weights(uint32_t x, uint32_t y) const {
        const Point p{256ll * x + 128, 256ll * y + 128};
        const double total = std::abs(area);
        std::array<double,3> result{edge(v[1],v[2],p) / total,
                                    edge(v[2],v[0],p) / total,
                                    edge(v[0],v[1],p) / total};
        if (area < 0) std::swap(result[1], result[2]);
        return result;
    }

private:
    struct Point { int64_t x, y; };
    static int64_t edge(Point a, Point b, Point p) {
        return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
    }
    Point v[3];
    int64_t area;
    std::array<uint32_t,4> scissor;
};
}
}
