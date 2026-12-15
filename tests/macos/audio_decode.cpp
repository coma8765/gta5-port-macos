#include "macos/audio.hpp"
#include "services/vorbis.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <vector>

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    std::ifstream file(argv[1], std::ios::binary);
    std::vector<uint8_t> source(std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{});
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    const auto info = ps5::services::inspect_vorbis(source, {}, deadline);
    const auto rate = info.words[0], channels = info.words[1];
    if (info.frames != 12288 || channels != 2 || rate != 48000) return 1;
    std::vector<int16_t> pcm(info.frames * channels);
    ps5::services::decode_vorbis(source, pcm, channels, rate, {}, deadline);
    if (std::ranges::max(pcm) < 100) return 1;

    // Feed the existing synthetic tone through multiple wraps of the host queue.
    ps5::macos::PcmQueue queue;
    std::vector<int16_t> result(pcm.size());
    size_t submitted = 0;
    for (size_t frame = 0; frame < info.frames; frame += 256) {
        submitted += queue.submit(std::span(pcm).subspan(submitted * channels), channels, rate);
        queue.render(std::span(result).subspan(frame * channels, 256 * channels));
    }
    return result != pcm || submitted != info.frames;
}
