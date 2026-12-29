#include "services/vorbis.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::services;
using Clock = std::chrono::steady_clock;

void reject(std::string_view reason, auto invoke) {
    try {
        invoke();
    } catch (const std::runtime_error& e) {
        if (e.what() == reason) return;
        throw;
    }
    throw std::runtime_error("unexpected Vorbis success");
}

int main(int argc, char** argv) {
    const auto limit = Clock::now() + std::chrono::seconds(5);
    const std::array<uint8_t, 32> invalid{};
    std::array<int16_t, 4> scratch{};
    std::stop_source stop;
    stop.request_stop();
    reject("cancelled", [&] { decode_vorbis(invalid, scratch, 2, 48000, stop.get_token(), limit); });
    reject("deadline", [&] { decode_vorbis(invalid, scratch, 2, 48000, {}, Clock::now()); });
    reject("cancelled", [&] { inspect_vorbis(invalid, stop.get_token(), limit); });
    reject("deadline", [&] { inspect_vorbis(invalid, {}, Clock::now()); });
    auto inspect_invalid = [&] { inspect_vorbis(invalid, {}, limit); };
    auto malformed = [&] { decode_vorbis(invalid, scratch, 2, 48000, {}, limit); };
    if (!vorbis_available()) {
        reject("vorbis_unavailable", malformed);
        reject("vorbis_unavailable", inspect_invalid);
        return argc == 1 ? 0 : 1;
    }
    reject("invalid_vorbis_stream", malformed);
    reject("invalid_vorbis_stream", inspect_invalid);
    reject("unsupported_vorbis_profile", [&] { inspect_vorbis({}, {}, limit); });
    reject("unsupported_vorbis_profile", [&] { decode_vorbis(invalid, scratch, 0, 48000, {}, limit); });
    reject("unsupported_vorbis_profile", [&] { decode_vorbis(invalid, scratch, 2, 44100, {}, limit); });
    if (argc == 1) return 0;

    // FFmpeg generates 256 ms of stereo 48 kHz sine, spanning three chunks.
    std::ifstream file(argv[1], std::ios::binary);
    std::vector<uint8_t> stream(std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{});
    if (stream.size() < 4) return 1;
    const auto info = inspect_vorbis(stream, {}, limit);
    const auto [rate, channels, setup, setup_temp, temp, frame_size] = info.words;
    if (info.frames != 12288 || rate != 48000 || channels != 2 || !setup || !setup_temp ||
        !temp || !frame_size || frame_size > 4096) return 1;
    if (argc == 3 && std::string_view(argv[2]) == "--inspect") return 0;
    reject("invalid_vorbis_stream", [&] { inspect_vorbis(std::span(stream).first(4), {}, limit); });
    std::vector<int16_t> samples(12288 * 2 + 2, 12345);
    auto output = std::span(samples).subspan(1, samples.size() - 2);
    reject("vorbis_format_mismatch", [&] { decode_vorbis(stream, output, 1, 48000, {}, limit); });
    reject("vorbis_length_mismatch", [&] { decode_vorbis(stream, output.first(8), 2, 48000, {}, limit); });
    if (!std::ranges::all_of(samples, [](int16_t sample) { return sample == 12345; })) return 1;
    decode_vorbis(stream, output, 2, 48000, {}, limit);
    if (samples.front() != 12345 || samples.back() != 12345) return 1;
    for (size_t i = 0; i < output.size(); i += 8192) {
        const auto [lo, hi] = std::ranges::minmax(output.subspan(i, 8192));
        if (lo >= -100 || hi <= 100) return 1;
    }
}
