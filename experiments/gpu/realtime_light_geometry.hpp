#pragma once
#include "gpu/primitive_views.hpp"
#include "gpu/raster.hpp"

#include <cmath>
#include <cstring>
#include <map>

namespace ps5::gpu {
enum class LightCoverage { tiles, full };

// checked_vertices has already sliced the active vertex range. The decoded
// primitive shader divides XY by viewport and UV by dimensions, with W=1.
inline bool light_coverage(LightCoverage required, const RasterState& raster, Word width, Word height,
                           std::array<float, 2> viewport, std::array<int32_t, 2> dimensions,
                           const BufferView& vertices) {
    if (!width || !height || width > 16384 || height > 16384 || dimensions[0] <= 0 || dimensions[1] <= 0 ||
        raster.topology != PrimitiveTopology::triangle_list || raster.x || raster.y ||
        raster.width != width || raster.height != height || raster.left || raster.top ||
        raster.scissor_width != width || raster.scissor_height != height ||
        viewport[0] != width || viewport[1] != height || vertices.records != raster.vertex_count ||
        !vertices.records || vertices.records % 3 || vertices.stride != 32 ||
        vertices.bytes.size() != size_t(vertices.records) * vertices.stride) return false;

    // For a full pass, accept a conforming mesh on the attachment's integer
    // grid. Raster validation bounds each dimension to 16384. Orient triangles
    // consistently (no culling) and cancel shared edges. With no interior
    // boundary the winding is constant, so area proves multiplicity one.
    using Point = std::pair<int64_t, int64_t>;
    std::map<std::pair<Point, Point>, int64_t> edges;
    int64_t remaining = 2LL * width * height;
    for (size_t i = 0; i < vertices.records; i += 3) {
        Point triangle[3];
        for (size_t j = 0; j < 3; ++j) {
            std::array<float, 4> attr;
            std::memcpy(attr.data(), vertices.bytes.data() + (i + j) * vertices.stride, sizeof(attr));
            const auto [x, y, u, v] = attr;
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(u) || !std::isfinite(v))
                return false;
            // Tile coverage is measured by the destination alpha on Metal.
            if (required == LightCoverage::tiles) continue;
            if (x < 0 || x > width || y < 0 || y > height || x != std::trunc(x) || y != std::trunc(y) ||
                double(u) * width != double(x) * dimensions[0] ||
                double(v) * height != double(y) * dimensions[1]) return false;
            triangle[j] = {int64_t(x), int64_t(y)};
        }
        if (required == LightCoverage::tiles) continue;
        const auto [a, b, c] = triangle;
        const auto area = (b.first - a.first) * (c.second - a.second) -
                          (b.second - a.second) * (c.first - a.first);
        if (!area || std::abs(area) > remaining) return false;
        remaining -= std::abs(area);
        if (area < 0) std::swap(triangle[1], triangle[2]);
        for (size_t j = 0; j < 3; ++j) {
            const auto p = triangle[j], q = triangle[(j + 1) % 3];
            if ((p.first == q.first && (!p.first || p.first == width)) ||
                (p.second == q.second && (!p.second || p.second == height))) continue;
            const auto edge = std::minmax(p, q);
            auto& count = edges[edge];
            count += p < q ? 1 : -1;
            if (!count) edges.erase(edge);
        }
    }
    return required == LightCoverage::tiles || (!remaining && edges.empty());
}
}
