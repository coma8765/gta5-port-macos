#pragma once
#include "runtime/bounded.hpp"
#include "progression_input.hpp"

#include <filesystem>

namespace ps5::runtime::live_profile {
// The path is a new private run directory. The headless consumer holds
// at most one flip reservation and retires it after verified readback and
// guest-visible effects. It never claims a native presentation.
class LiveProgression {
    std::filesystem::path directory;
    std::optional<services::VideoBuffers::Registration> registration;
    struct Slot {
        uint64_t issued{}, retired{};
    };
    std::array<Slot, 2> slots{};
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
struct RealtimeFrameTiming;
class RealtimeGameplay {
    static constexpr gpu::Word menu_sequence = 963;
    std::filesystem::path directory;
    std::filesystem::path cross_frame;
    CrossPulse cross_pulse{};
    std::string last_color;
    bool menu_seen{};
    std::string intro_digest;
    bool compact{};
    bool benchmark_advance{}, benchmark_record{};
    RightHold right;
    unsigned right_samples{};
public:
    bool finish{};
    size_t nonblack_pixels{};
    explicit RealtimeGameplay(std::filesystem::path, bool compact_readbacks, bool advance, bool record);
    bool can_defer(gpu::Word sequence) const {
        return menu_seen ? benchmark_advance && !benchmark_record : sequence < menu_sequence;
    }
    void retired(const Result&, cpu::Engine&, std::stop_token, const RealtimeFrameTiming&,
                 std::span<const uint8_t>);
    void failed(const Result&, std::string_view);
    services::Pad::Input sample_pad();
};
std::string record_live_submission(const std::filesystem::path&, const Result&);
std::string registration_receipt(const Result&, std::span<const uint8_t>);
}
