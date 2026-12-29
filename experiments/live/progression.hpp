#pragma once
#include "runtime/bounded.hpp"
#include "gameplay_benchmark.hpp"
#include "rgb_count.hpp"
#include "queue_completion.hpp"

#include <filesystem>

namespace ps5::runtime::live_profile {
// The path is a new private run directory. The headless consumer holds
// at most one flip reservation and retires it after verified readback and
// guest-visible effects. It never claims a native presentation.
class LiveProgression {
    std::filesystem::path directory;
    std::optional<services::VideoBuffers::Registration> registration;
    QueueCompletion completions{gpu::video_slot_count};
    gpu::Word last_sequence{};
    bool controlled{};
    bool controlling{};
    std::filesystem::path cross_frame;
    CrossPulse cross_pulse{};
public:
    explicit LiveProgression(std::filesystem::path run_directory, bool step_input = false)
        : directory(std::move(run_directory)), controlled(step_input) {}
    void record(const Result&);
    SubmissionDisposition submit(const Result&, cpu::Engine&, std::stop_token);
    services::Pad::Input sample_pad();
};
class RealtimeGameplay {
    std::filesystem::path directory;
    std::filesystem::path cross_frame;
    CrossPulse cross_pulse{};
    std::string last_color;
    std::optional<GameplayBenchmark> benchmark;
    services::Pad::Source source;
    std::stop_token stop;
    bool compact{};
    uint32_t manual_buttons{};
    PadHold hold;
    unsigned hold_samples{};
public:
    bool finish{};
    size_t nonblack_pixels{};
    // A fresh session has no script, capture directory or pending input.
    explicit RealtimeGameplay(services::Pad::Source input = {}, std::stop_token cancel = {})
        : source(std::move(input)), stop(cancel) {}

    // The legacy scripted source is bound to this session's pulse state.
    RealtimeGameplay(const RealtimeGameplay&) = delete;
    RealtimeGameplay& operator=(const RealtimeGameplay&) = delete;

    // Legacy --realtime-gameplay benchmark entry point.
    explicit RealtimeGameplay(std::filesystem::path, bool compact_readbacks, bool advance, bool record);
    bool digest_enabled(gpu::Word sequence) const { return benchmark && benchmark->digest_enabled(sequence); }
    bool can_defer(gpu::Word sequence) const {
        return !benchmark || benchmark->can_defer(sequence, compact);
    }
    // True only when the benchmark needs further processing of this frame.
    bool observe(const RealtimeFrameTiming& timing, std::span<const uint8_t> rgba, auto digest) {
        nonblack_pixels = count_rgb(rgba);
        return benchmark && benchmark->observe(timing, nonblack_pixels, digest, compact);
    }
    void retired(const Result&, cpu::Engine&, std::stop_token, const RealtimeFrameTiming&,
                 std::span<const uint8_t>);
    void failed(const Result&, std::string_view);
    services::Pad::Input sample_pad() {
        return source && !stop.stop_requested() ? source() : services::Pad::Input{};
    }
private:
    services::Pad::Input sample_script();
};
std::string record_live_submission(const std::filesystem::path&, const Result&,
                                   std::vector<uint8_t>* retained = nullptr);
std::string registration_receipt(const Result&, std::span<const uint8_t>);
}
