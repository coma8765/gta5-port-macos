#pragma once
#include "fill_renderer.hpp"
#include "gpu/raster.hpp"
#include "gpu/shader/primitive.hpp"

// Each opaque, nonzero ID names one RGBA8Unorm texture for the entire
// batch. Initialize once from rows or a uniform full overwrite. The caller
// verifies the original allocation size and ownership before assigning IDs.
struct BatchImage {
    ps5::gpu::Address id;
    ps5::gpu::Word width, height, row_bytes;
    std::span<const uint8_t> bytes;
    ps5::gpu::Address fill = 0;
};

struct BatchDraw {
    ps5::gpu::Address source, target;
    std::span<const ps5::gpu::Word> vertex, fragment;
    // Exactly the active records after first_vertex selection, packed
    // as float4 XYUV followed by RGBA8. Metal vertex_id starts at zero.
    std::span<const uint8_t> vertices;
    ps5::gpu::RasterState raster;
    ps5::gpu::PrimitiveRoute route;
    std::array<float, 2> viewport;
    std::array<int32_t, 2> texture_dimensions;
    std::array<float, 3> modulation{}; // amplitude, angular frequency, phase
};

// One serial device session. Spans are borrowed through completion. Only
// the final target is published, tightly packed, after a successful wait.
class BatchRenderer {
    struct Resources;
    std::unique_ptr<Resources> resources;
public:
    BatchRenderer();
    ~BatchRenderer();
    int run(std::span<const BatchImage> images, std::span<const BatchDraw> draws,
            ps5::gpu::Address final_target, std::vector<uint8_t>& out,
            const FillBatch* fills = nullptr);
    unsigned translations() const;
    unsigned pipelines() const;
    unsigned allocations() const;
    uint64_t completion_us() const;
};
