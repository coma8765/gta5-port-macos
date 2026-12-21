#include "macos/audio.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

using namespace ps5::macos;

void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

// Opt-in only. Confirm the system pulled PCM by observing an underrun after
// the prefilled silence. This does not verify audible output or guest audio.
void device_probe() {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    for (unsigned session = 0; session < 2; ++session) {
        AudioOutput output;
        std::array<int16_t, 256> silence{};
        require(output.submit(silence, 2, 48000) == 128, "prefill failed");
        output.pause(true);
        output.start();
        output.start();
        output.pause(false);
        auto deadline = Clock::now() + 2s;
        while (!output.underrun_frames() && Clock::now() < deadline) std::this_thread::sleep_for(5ms);
        require(output.underrun_frames(), "no render callback");
    }
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--device") {
        device_probe();
        return 0;
    }
    if (argc != 1) return 1;

    PcmQueue queue;
    constexpr std::array<int16_t, 4> stereo{123, -456, 789, -321};
    require(queue.submit(stereo, 2, 48000) == 2, "stereo frame count");
    std::array<int16_t, 4> out{};
    queue.render(out);
    require(queue.consumed_frames() == 2, "consumed frame count");
    require(out == stereo, "submitted stereo PCM was not rendered in order");

    require(!queue.submit(stereo, 2, 44100) && !queue.submit(stereo, 0, 48000) &&
            !queue.submit(stereo, 4, 48000) && !queue.submit(std::span(stereo).first(3), 2, 48000),
            "unsupported PCM");
    queue.render(out);
    require(queue.consumed_frames() == 2, "underrun counted as played PCM");
    require(out == decltype(out){} && queue.underrun_frames() == 2, "silence on empty queue");

    std::array<int16_t, 1> mono{-32768};
    require(queue.submit(mono, 1, 48000) == 1, "mono frame count");
    mono.fill(0);
    queue.pause(true);
    out.fill(1);
    queue.render(out);
    require(out == decltype(out){} && queue.underrun_frames() == 2, "pause must not underrun");
    queue.pause(false);
    queue.render(out);
    require(out == decltype(out){-32768, -32768, 0, 0} && queue.underrun_frames() == 3,
            "mono duplication or partial underrun");

    // Start three frames past the ring boundary. Force split reads and writes.
    std::array<int16_t, PcmQueue::capacity + 1> source;
    for (size_t i = 0; i < source.size(); ++i) source[i] = int16_t(i);
    require(queue.submit(source, 1, 48000) == PcmQueue::capacity, "bounded acceptance");
    require(!queue.submit(stereo, 2, 48000), "overwrote queued frames");
    queue.render(out);
    require(out == decltype(out){0, 0, 1, 1}, "queue head");
    require(queue.submit(stereo, 2, 48000) == 2, "refill");
    std::array<int16_t, PcmQueue::capacity * 2> full;
    queue.render(full);
    for (size_t i = 0; i < full.size() - stereo.size(); ++i)
        require(full[i] == source[i / 2 + 2], "out of order after wrap");
    require(std::ranges::equal(stereo, std::span(full).last(4)), "lost refill");

    require(queue.submit(stereo, 2, 48000) == 2, "old session submission");
    PcmQueue restarted;
    restarted.render(out);
    require(out == decltype(out){} && restarted.underrun_frames() == 2, "stale session PCM");
}
catch (const std::runtime_error& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "audio_device_unavailable" ? 77 : 1;
}
