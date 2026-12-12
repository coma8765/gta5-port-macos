#pragma once
#include <array>
#include <cstdint>
#include <span>

struct DisplayFrame {
    char variant;
    unsigned fence;
    float gain;
    std::array<uint8_t, 4096> rgba;
};

// Main thread only. Returns 77 if the host lacks a display or Metal device.
int present_frames(std::span<const DisplayFrame> frames);
