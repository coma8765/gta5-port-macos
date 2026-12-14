#include "services/vorbis.hpp"

#include <algorithm>
#include <memory>
#include <stdexcept>

#ifdef PS5_STB_VORBIS_INCLUDE
// Sean Barrett's stb_vorbis, public domain option B. The pinned source
// stays local and retains the original credits and license alternatives.
#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
namespace {
#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PUSHDATA_API
#define STB_VORBIS_NO_COMMENTS
#define STB_VORBIS_MAX_CHANNELS 2
#include PS5_STB_VORBIS_INCLUDE
}
#endif

namespace ps5::services {
bool vorbis_available() {
#ifdef PS5_STB_VORBIS_INCLUDE
    return true;
#else
    return false;
#endif
}

void decode_vorbis(std::span<const uint8_t> source, std::span<int16_t> destination,
                   unsigned channels, unsigned rate, std::stop_token cancel,
                   std::chrono::steady_clock::time_point deadline) {
    auto check = [&] {
        if (cancel.stop_requested()) throw std::runtime_error("cancelled");
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("deadline");
    };
    check();
#ifndef PS5_STB_VORBIS_INCLUDE
    throw std::runtime_error("vorbis_unavailable");
#else
    if ((channels != 1 && channels != 2) || rate != 48000 || source.empty() ||
        source.size() > 32 * 1024 * 1024 || destination.empty() ||
        destination.size() > 64 * 1024 * 1024 || destination.size() % channels)
        throw std::runtime_error("unsupported_vorbis_profile");

    constexpr int capacity = 2 * 1024 * 1024;
    auto storage = std::make_unique_for_overwrite<char[]>(capacity);
    const stb_vorbis_alloc arena{storage.get(), capacity};
    std::unique_ptr<stb_vorbis, decltype(&stb_vorbis_close)> decoder(
        stb_vorbis_open_memory(source.data(), int(source.size()), nullptr, &arena), stb_vorbis_close);
    check();
    if (!decoder || stb_vorbis_get_error(decoder.get()))
        throw std::runtime_error("invalid_vorbis_stream");
    const auto info = stb_vorbis_get_info(decoder.get());
    if (info.channels != int(channels) || info.sample_rate != rate)
        throw std::runtime_error("vorbis_format_mismatch");
    const auto frames = stb_vorbis_stream_length_in_samples64(decoder.get());
    check();
    if (stb_vorbis_get_error(decoder.get()) || frames <= 0 || uint64_t(frames) != destination.size() / channels)
        throw std::runtime_error("vorbis_length_mismatch");

    while (!destination.empty()) {
        const auto count = std::min<size_t>(destination.size(), 4096 * channels);
        const auto decoded = stb_vorbis_get_samples_short_interleaved(
            decoder.get(), int(channels), destination.data(), int(count));
        check();
        if (decoded != int(count / channels) || stb_vorbis_get_error(decoder.get()))
            throw std::runtime_error("vorbis_decode_failed");
        destination = destination.subspan(count);
    }
#endif
}
}
