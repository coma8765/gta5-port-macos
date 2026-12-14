#include "macos/guest_window.hpp"

#include <array>
#include <limits>
#include <string_view>

using namespace ps5::macos;

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void rejects(std::string_view reason, auto call) {
    try {
        call();
    } catch (const std::runtime_error& error) {
        if (error.what() == reason) return;
        throw;
    }
    throw std::runtime_error("invalid frame accepted");
}
}

int main() {
    using enum PixelFormat;
    require(!window_detail::presented(0), "credited dropped drawable");
    require(window_detail::presented(1.25), "lost confirmed drawable");
    for (auto time : {-2.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()})
        rejects("frame_not_presented", [&] { window_detail::presented(time); });
    require(frame_extent(3840, 2160, 15360, rgba8) == 33177600, "maximum dimensions");
    require(frame_extent(3840, 2160, 16384, bgra8) == 2159 * 16384 + 15360, "padded width");
    require(frame_extent(1, 1, 16384, bgra8) == 4, "last row padding");
    for (auto width : std::array<uint32_t, 3>{0, 3841, UINT32_MAX})
        rejects("unsupported_frame_dimensions", [&] { frame_extent(width, 1, 16384, bgra8); });
    for (auto height : std::array<uint32_t, 3>{0, 2161, UINT32_MAX})
        rejects("unsupported_frame_dimensions", [&] { frame_extent(1, height, 4, rgba8); });
    for (auto pitch : std::array<uint32_t, 5>{0, 4, 9, 16388, UINT32_MAX})
        rejects("unsupported_frame_pitch", [&] { frame_extent(2, 2, pitch, rgba8); });
    rejects("unsupported_frame_format", [] { frame_extent(1, 1, 4, static_cast<PixelFormat>(2)); });

    constexpr std::array<uint8_t, 20> source{
        1, 2, 3, 4, 5, 6, 7, 8, 0xee, 0xee, 0xee, 0xee,
        9, 10, 11, 12, 13, 14, 15, 16
    };
    LinearFrame frame{2, 2, 12, rgba8, source};
    // Stop checks precede creating any AppKit or Metal resources.
    GuestWindow window;
    std::stop_source stop;
    stop.request_stop();
    using Clock = std::chrono::steady_clock;
    rejects("cancelled", [&] { window.present(frame, Clock::time_point::max(), stop.get_token()); });
    rejects("presentation_timeout", [&] { window.present(frame, Clock::now()); });
    require(packed_size(frame) == 16, "incorrect packed length");
    std::array<uint8_t, 18> storage{};
    storage.fill(0x5a);
    auto out = std::span(storage).subspan(1, 16);
    const auto untouched = storage;
    auto short_frame = frame;
    short_frame.pixels = short_frame.pixels.first(19);
    rejects("truncated_frame", [&] { copy_bgra(short_frame, out); });
    rejects("short_frame_buffer", [&] { copy_bgra(frame, out.first(15)); });
    require(storage == untouched, "rejected copy changed destination");

    copy_bgra(frame, out);
    require(storage == std::array<uint8_t, 18>{
        0x5a, 3, 2, 1, 4, 7, 6, 5, 8, 11, 10, 9, 12, 15, 14, 13, 16, 0x5a
    }, "RGBA channels or stride");
    frame.format = bgra8;
    copy_bgra(frame, out);
    require(storage == std::array<uint8_t, 18>{
        0x5a, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 0x5a
    }, "BGRA channels or stride");
}
