#pragma once
#include "gpu/image_view.hpp"
#include "gpu/raster.hpp"

#include <memory>

// One serial Metal session. The control vertex stage supplies normalized
// UVs for a top-left triangle. Views borrow memory through draw completion.
class PixelRenderer {
    struct Resources;
    std::unique_ptr<Resources> resources;

    enum class Mode { pixel, interpolated };
    int encode(Mode mode, std::span<const ps5::gpu::Word> pixel_code,
               const ps5::gpu::ImageView& texture, const ps5::gpu::ImageView& target,
               const ps5::gpu::RasterState& raster, std::vector<uint8_t>& out,
               std::span<const ps5::gpu::Word> vertex, std::span<const uint8_t> vertices);

public:
    PixelRenderer();
    ~PixelRenderer();
    // Omit both vertex arguments for the control. A raw fetch consumes
    // three or six 16-byte XYUV records. The typed load pair consumes
    // six or 24 records from base zero, or twelve starting at record 24.
    // The caller selects that range and packs each record as float4
    // position and four UNORM8 channels without stride padding.
    // On success replace out with the target readback, preserving row padding.
    int draw(std::span<const ps5::gpu::Word> pixel_code, const ps5::gpu::ImageView& texture,
             const ps5::gpu::ImageView& target, const ps5::gpu::RasterState& raster,
             std::vector<uint8_t>& out, std::span<const ps5::gpu::Word> vertex = {},
             std::span<const uint8_t> vertices = {});
    // Explicit generated vertex stage for straight-line or RGB-keyed
    // interpolated fragments. Keyed samples retain the loaded target.
    // Each of three or six packed 28-byte records supplies float4 clip
    // position, float2 UV and RGBA8 UNORM color. No guest vertex program.
    int draw_interpolated(std::span<const ps5::gpu::Word> pixel_code,
                          const ps5::gpu::ImageView& texture, const ps5::gpu::ImageView& target,
                          const ps5::gpu::RasterState& raster, std::vector<uint8_t>& out,
                          std::span<const uint8_t> vertices);
    unsigned pipelines() const;
    unsigned translations() const;
};
