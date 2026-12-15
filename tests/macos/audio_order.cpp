#include "macos/audio.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

namespace {
using ps5::macos::PcmQueue;
using Clock = std::chrono::steady_clock;
constexpr size_t frames = PcmQueue::capacity * 128 + 73;
constexpr size_t batch = PcmQueue::capacity + 17;

// Encode the frame number across both channels. Both vary on every frame.
// Silence can only occur in the unused tail of a render request.
constexpr int16_t left(size_t i) { return 1 + i % 8192; }
constexpr int16_t right(size_t i) { return -int(left(i)) - int(i / 8192); }

struct Stream {
    PcmQueue queue;
    std::atomic<bool> full{};
    Clock::time_point deadline = Clock::now() + std::chrono::seconds(5);

    bool produce(std::stop_token stop) {
        std::array<int16_t, batch * 2> pcm;
        for (size_t start = 0; start < frames; start += batch) {
            const auto count = std::min(batch, frames - start);
            for (size_t i = 0; i < count; ++i) {
                pcm[2 * i] = left(start + i);
                pcm[2 * i + 1] = right(start + i);
            }

            auto pending = std::span(pcm).first(count * 2);
            while (!pending.empty()) {
                if (stop.stop_requested() || Clock::now() >= deadline) return false;
                auto accepted = queue.submit(pending, 2, PcmQueue::rate);
                if (accepted > pending.size() / 2) return false;
                pending = pending.subspan(2 * accepted);
                if (!full.load()) {
                    // Hold the consumer until a partial write and a full
                    // rejection have both occurred, independent of scheduling.
                    if (accepted != PcmQueue::capacity || pending.size() != 2 * (batch - PcmQueue::capacity) ||
                        queue.submit(pending, 2, PcmQueue::rate) != 0) return false;
                    full.store(true);
                }
                if (!accepted) std::this_thread::yield();
            }
        }
        return true;
    }

    bool consume() {
        while (!full.load()) {
            if (Clock::now() >= deadline) return false;
            std::this_thread::yield();
        }

        // No further handshakes. Render sizes cross both ring and batch
        // boundaries. Validate every frame before requesting another chunk.
        constexpr size_t chunks[]{1, 127, 512, 31, 257, 19, 509};
        std::array<int16_t, 512 * 2> output;
        size_t next = 0, calls = 0;
        uint64_t silence = 0;
        while (next < frames) {
            if (Clock::now() >= deadline) return false;
            const size_t count = chunks[calls++ % std::size(chunks)];
            auto stereo = std::span(output).first(count * 2);
            std::fill(stereo.begin(), stereo.end(), -1);
            queue.render(stereo);
            bool padding = false;
            for (size_t i = 0; i < count; ++i) {
                auto l = stereo[2 * i], r = stereo[2 * i + 1];
                if (!l && !r) {
                    padding = true;
                    ++silence;
                    continue;
                }
                if (padding || next >= frames || l != left(next) || r != right(next)) {
                    std::fprintf(stderr, "frame %zu expected (%d,%d), got (%d,%d)\n",
                                 next, left(next), right(next), l, r);
                    return false;
                }
                ++next;
            }
            if (queue.underrun_frames() != silence) return false;
            if (padding) std::this_thread::yield();
        }
        return true;
    }
};
}

int main() {
    Stream stream;
    bool submitted = false;
    std::jthread producer([&](std::stop_token stop) { submitted = stream.produce(stop); });
    if (!stream.consume()) return 1;
    producer.join();
    if (!submitted) return 1;

    // Detect duplicates queued beyond the last expected frame.
    std::array<int16_t, 2> tail{1, -1};
    stream.queue.render(tail);
    return tail != decltype(tail){};
}
