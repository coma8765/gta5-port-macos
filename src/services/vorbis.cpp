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

namespace {
using Deadline = std::chrono::steady_clock::time_point;

void check(std::stop_token cancel, Deadline deadline) {
    if (cancel.stop_requested()) throw std::runtime_error("cancelled");
    if (deadline != Deadline::max() && std::chrono::steady_clock::now() >= deadline)
        throw std::runtime_error("deadline");
}

#ifdef PS5_STB_VORBIS_INCLUDE
constexpr uint32_t max_frames = 8 * 1024 * 1024;

struct Stream {
    // The arena must outlive the decoder, including on constructor failure.
    std::unique_ptr<char[]> storage;
    std::unique_ptr<stb_vorbis, decltype(&stb_vorbis_close)> decoder{nullptr, stb_vorbis_close};
    VorbisInfo info{};

    Stream(std::span<const uint8_t> source, std::stop_token cancel, Deadline deadline) {
        if (source.empty() || source.size() > 32 * 1024 * 1024)
            throw std::runtime_error("unsupported_vorbis_profile");

        constexpr int capacity = 2 * 1024 * 1024;
        storage = std::make_unique_for_overwrite<char[]>(capacity);
        const stb_vorbis_alloc arena{storage.get(), capacity};
        decoder.reset(stb_vorbis_open_memory(source.data(), int(source.size()), nullptr, &arena));
        check(cancel, deadline);
        if (!decoder || stb_vorbis_get_error(decoder.get()))
            throw std::runtime_error("invalid_vorbis_stream");
        const auto format = stb_vorbis_get_info(decoder.get());
        if ((format.channels != 1 && format.channels != 2) || format.sample_rate != 48000)
            throw std::runtime_error("unsupported_vorbis_profile");
        const auto frames = stb_vorbis_stream_length_in_samples64(decoder.get());
        check(cancel, deadline);
        if (stb_vorbis_get_error(decoder.get()) || frames <= 0 || frames > max_frames)
            throw std::runtime_error("vorbis_length_mismatch");
        info.words = {format.sample_rate, uint32_t(format.channels), format.setup_memory_required,
                      format.setup_temp_memory_required, format.temp_memory_required,
                      uint32_t(format.max_frame_size)};
        info.frames = uint32_t(frames);
    }
};
#endif
}

VorbisInfo inspect_vorbis(std::span<const uint8_t> source, std::stop_token cancel, Deadline deadline) {
    check(cancel, deadline);
#ifdef PS5_STB_VORBIS_INCLUDE
    return Stream(source, cancel, deadline).info;
#else
    throw std::runtime_error("vorbis_unavailable");
#endif
}

void decode_vorbis(std::span<const uint8_t> source, std::span<int16_t> destination,
                   unsigned channels, unsigned rate, std::stop_token cancel, Deadline deadline) {
    check(cancel, deadline);
#ifndef PS5_STB_VORBIS_INCLUDE
    throw std::runtime_error("vorbis_unavailable");
#else
    if ((channels != 1 && channels != 2) || rate != 48000 || destination.empty() ||
        destination.size() > max_frames * channels || destination.size() % channels)
        throw std::runtime_error("unsupported_vorbis_profile");

    Stream stream(source, cancel, deadline);
    if (stream.info.words[0] != rate || stream.info.words[1] != channels)
        throw std::runtime_error("vorbis_format_mismatch");
    if (stream.info.frames != destination.size() / channels)
        throw std::runtime_error("vorbis_length_mismatch");

    while (!destination.empty()) {
        const auto count = std::min<size_t>(destination.size(), 4096 * channels);
        const auto decoded = stb_vorbis_get_samples_short_interleaved(
            stream.decoder.get(), int(channels), destination.data(), int(count));
        check(cancel, deadline);
        if (decoded != int(count / channels) || stb_vorbis_get_error(stream.decoder.get()))
            throw std::runtime_error("vorbis_decode_failed");
        destination = destination.subspan(count);
    }
#endif
}
}
