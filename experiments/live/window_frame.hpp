#pragma once
#include "window.hpp"
#include <span>

namespace ps5::runtime::live_profile {
// Snapshot before the guest can reuse the scanout slot.
DisplayFrame make_window_frame(uint32_t width, uint32_t height, std::span<const uint8_t> rgba);
}
