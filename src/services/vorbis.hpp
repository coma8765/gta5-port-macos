#pragma once

#include <chrono>
#include <cstdint>
#include <span>
#include <stop_token>

namespace ps5::services {
bool vorbis_available();

// Destination is caller-owned scratch. Publish it to checked guest memory
// only after successful completion. A cancelled decode may leave a prefix.
void decode_vorbis(std::span<const uint8_t> source, std::span<int16_t> destination,
                   unsigned channels, unsigned rate, std::stop_token cancel,
                   std::chrono::steady_clock::time_point deadline);
}
