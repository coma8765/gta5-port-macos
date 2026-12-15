#pragma once

#include "guest_keyboard.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <span>
#include <stdexcept>
#include <stop_token>

namespace ps5::macos {
enum class PixelFormat { rgba8, bgra8 };

struct LinearFrame {
    uint32_t width, height, pitch_bytes;
    PixelFormat format;
    std::span<const uint8_t> pixels;
};

// Validate before allocating or reading guest bytes. Accept whole-pixel
// strides up to a padded 4096-pixel row. The final padding is never read.
inline size_t frame_extent(uint32_t width, uint32_t height, uint32_t pitch_bytes, PixelFormat format) {
    if (format != PixelFormat::rgba8 && format != PixelFormat::bgra8)
        throw std::runtime_error("unsupported_frame_format");
    if (!width || !height || width > 3840 || height > 2160)
        throw std::runtime_error("unsupported_frame_dimensions");
    if (pitch_bytes < 4 * width || pitch_bytes % 4 || pitch_bytes > 4096 * 4)
        throw std::runtime_error("unsupported_frame_pitch");
    return size_t(height - 1) * pitch_bytes + 4 * width;
}

inline size_t packed_size(const LinearFrame& frame) {
    const auto extent = frame_extent(frame.width, frame.height, frame.pitch_bytes, frame.format);
    if (frame.pixels.size() < extent) throw std::runtime_error("truncated_frame");
    return size_t(frame.width) * frame.height * 4;
}

// The destination is a separate, tightly packed Metal staging buffer.
inline void copy_bgra(const LinearFrame& frame, std::span<uint8_t> destination) {
    if (destination.size() < packed_size(frame)) throw std::runtime_error("short_frame_buffer");
    const size_t row_bytes = frame.width * 4;
    for (size_t y = 0; y < frame.height; ++y) {
        const auto row = frame.pixels.subspan(y * frame.pitch_bytes, row_bytes);
        auto out = destination.subspan(y * row_bytes, row_bytes);
        std::copy(row.begin(), row.end(), out.begin());
        if (frame.format == PixelFormat::rgba8)
            for (size_t x = 0; x < row_bytes; x += 4) std::swap(out[x], out[x + 2]);
    }
}

namespace window_detail {
// Called only after command completion and delivery of the drawable callback.
inline bool presented(double time) {
    if (time == 0) return false;
    if (time < 0 || !std::isfinite(time)) throw std::runtime_error("frame_not_presented");
    return true;
}
}

// All window operations and destruction run on the AppKit main thread.
// Only the returned keyboard may be sampled by a guest worker.
class GuestWindow {
    friend class MetalStream;
    struct Impl;
    std::unique_ptr<Impl> impl_;

public:
    GuestWindow();
    ~GuestWindow();
    std::shared_ptr<GuestKeyboard> keyboard() const;
    bool poll();
    // Returns the drawable's actual host presentation time in seconds.
    double present(const LinearFrame&, std::chrono::steady_clock::time_point deadline,
                   std::stop_token cancel = {});
};
}
