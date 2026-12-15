#include "Tone.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <pthread.h>
#include <semaphore>
#include <stdexcept>
#include <string_view>

using namespace ps5::macos;
using namespace std::chrono_literals;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// Test-only barrier. The application never waits for device work.
void drain() {
    dispatch_sync_f(tone_detail::control(), nullptr, [](void*) {});
}

struct Record {
    PcmQueue queue;
    std::binary_semaphore entered{0}, proceed{0};
    bool block{}, fail{}, started{}, destroyed{};
    Record* predecessor{};
    ~Record() { drain(); } // Keep records alive on assertion failures too.
};

struct Probe {
    Record& record;
    explicit Probe(Record& r) : record(r) {}

    void start() {
        record.started = !pthread_main_np() && (!record.predecessor || record.predecessor->destroyed);
        if (record.block) {
            record.entered.release();
            if (!record.proceed.try_acquire_for(3s)) throw std::runtime_error("startup timeout");
        }
        if (record.fail) throw std::runtime_error("simulated device failure");
    }

    ~Probe() { record.destroyed = !pthread_main_np(); }
    void pause(bool value) { record.queue.pause(value); }
    size_t submit(std::span<const int16_t> pcm, unsigned channels, unsigned rate) {
        return record.queue.submit(pcm, channels, rate);
    }
    uint64_t underrun_frames() const { return record.queue.underrun_frames(); }
};

using Session = tone_detail::Session<Probe>;
using Buffer = std::array<int16_t, PcmQueue::capacity * 2>;

void response() {
    Record record;
    Session tone(record);
    Buffer out{};
    tone.trigger();
    for (int i = 0; i < 100; ++i) tone.trigger();
    drain();
    require(record.started && !tone.failed(), "off-main startup");
    record.queue.render(out);
    require(std::ranges::max(out) > 500 && std::ranges::min(out) < -500,
            "action produced no chime");
    constexpr size_t length = 1920;
    require(record.queue.underrun_frames() == PcmQueue::capacity - length, "trigger backlog");
    for (size_t i = 0; i < out.size(); i += 2)
        require(out[i] == out[i + 1] && std::abs(int(out[i])) <= 1400, "channel or level");
    require(!out.front() && !out[2 * (length - 1)], "abrupt edge");

    tone.pause(true);
    tone.trigger();
    tone.pause(false);
    Buffer other{};
    record.queue.render(other);
    require(other == Buffer{}, "paused trigger replayed");
    tone.trigger();
    tone.pause(true);
    record.queue.render(other);
    require(other == Buffer{}, "paused PCM was audible");
    tone.pause(false);
    record.queue.render(other);
    require(other == out, "resume changed PCM");
    tone.stop();
    tone.stop();
    tone.pause(false);
    tone.trigger();
    drain();
    require(record.destroyed, "off-main shutdown");
}

void restart() {
    Record a, skipped, b;
    a.block = true;
    b.predecessor = &a;
    Session first(a);
    require(a.entered.try_acquire_for(2s), "device failed to start");
    first.trigger();
    first.stop();
    {
        Session cancelled(skipped);
        cancelled.trigger();
    }
    Session second(b);
    a.proceed.release();
    drain();
    require(a.destroyed && skipped.destroyed && !skipped.started && b.started,
            "stale device opened or teardown reordered");
    Buffer out{};
    a.queue.render(out);
    require(out == Buffer{}, "stopped callback emitted PCM");
    b.queue.render(out);
    require(out == Buffer{}, "new session inherited PCM");
    second.trigger();
    b.queue.render(out);
    require(out != Buffer{}, "new session lost its own trigger");
    second.stop();
    drain();
}

void failure() {
    Record record;
    record.fail = true;
    Session session(record);
    drain();
    require(session.failed(), "device failure hidden");
    session.trigger();
    Buffer out{};
    record.queue.render(out);
    require(out == Buffer{}, "submitted to failed device");
    session.stop();
    drain();
    require(session.failed() && record.destroyed, "failed device teardown");
}
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--device") {
        // Opt-in only. Verify device startup and teardown without playing sound.
        Tone tone;
        drain();
        tone.stop();
        drain();
        return tone.failed() ? 1 : 0;
    }
    if (argc != 1) return 2;
    response();
    restart();
    failure();
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
