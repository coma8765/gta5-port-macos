#pragma once

#include "macos/guest_tiles.hpp"
#include "macos/guest_window.hpp"
#include "ps5/cpu.hpp"

#include <vector>

namespace ps5::macos {
// For a completed render target only. Buffer registration and flip
// ordering remain the caller's responsibility. Capture while the guest is
// paused so no live guest pointer crosses into AppKit or Metal.
class GuestSurface {
    uint32_t width_, height_;
    PixelFormat format_;
    std::vector<uint8_t> pixels_;

public:
    GuestSurface(cpu::Engine& engine, uint64_t address, uint32_t width,
                 uint32_t height, uint32_t stride, PixelFormat format)
        : width_(width), height_(height), format_(format) {
        const auto extent = frame_extent(width, height, stride, format);
        if (!address || address > UINT64_MAX - extent || !engine.gpu_readable(address, extent))
            throw std::runtime_error("unavailable_guest_surface");
        const size_t row = size_t(width) * 4;
        pixels_.resize(row * height);
        for (size_t y = 0; y < height; ++y) {
            if (engine.memory().read(address + y * stride, std::span(pixels_).subspan(y * row, row))
                != cpu::CopyResult::ok)
                throw std::runtime_error("guest_surface_read_denied");
        }
    }

    // A tiled snapshot must include all physical tiles, even the rows
    // outside the visible region. Present only the decoded visible rows.
    explicit GuestSurface(const TiledFrame& frame)
        : width_(frame.width), height_(frame.height), format_(PixelFormat::rgba8),
          pixels_(detile_rgba8(frame)) {}

    LinearFrame frame() const & { return {width_, height_, width_ * 4, format_, pixels_}; }
    LinearFrame frame() const && = delete;
    double present(GuestWindow& window, std::chrono::steady_clock::time_point deadline,
                   std::stop_token cancel = {}) const {
        return window.present(frame(), deadline, cancel);
    }
};
}
