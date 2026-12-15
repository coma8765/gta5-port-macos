#include "RuntimeTarget.hpp"
#include "observed_fixture.hpp"
#include <string_view>

int main() {
    using namespace ps5;
    auto capture = observed_fixture();
    gpu::FlipRequest flip{};
    auto address = macos::final_draw_target(capture, flip).address;
    std::array<uint64_t,2> addresses{address, 0};
    auto rejected = [&](std::string_view reason, bool generated = true) {
        try { macos::verify_display_target(capture, addresses, generated); }
        catch (const gpu::Error& e) { return reason == e.reason; }
        return false;
    };
    macos::verify_display_target(capture, addresses, true);
    if (!rejected("runtime_origin", false)) return 1;
    capture.commands.words[4] = 1;
    if (!rejected("runtime_flip_target")) return 2;
    std::swap(addresses[0], addresses[1]);
    macos::verify_display_target(capture, addresses, true);
    capture.commands.words[4] = 2;
    if (!rejected("unsupported_frame_flip")) return 3;
    auto channel = std::make_shared<macos::RuntimeChannel>();
    runtime::Limits limits;
    macos::bind_runtime(limits, channel, gpu::Origin::live);
    limits.observe_submission(observed_fixture(), addresses);
    if (channel->submitted() || !channel->cancelled()) return 4;
}
