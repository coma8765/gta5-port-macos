#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <span>
#include <stop_token>

namespace ps5::services {
bool vorbis_available();

struct VorbisInfo {
    std::array<uint32_t, 6> words;
    uint32_t frames;
};

VorbisInfo inspect_vorbis(std::span<const uint8_t> source, std::stop_token cancel,
                          std::chrono::steady_clock::time_point deadline);

// Destination is caller-owned scratch. Publish it to checked guest memory
// only after successful completion. A cancelled decode may leave a prefix.
void decode_vorbis(std::span<const uint8_t> source, std::span<int16_t> destination,
                   unsigned channels, unsigned rate, std::stop_token cancel,
                   std::chrono::steady_clock::time_point deadline);
}
