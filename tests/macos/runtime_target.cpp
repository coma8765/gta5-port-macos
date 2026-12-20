#include "RuntimeTarget.hpp"
#include "observed_fixture.hpp"
#include <stdexcept>
#include <string_view>

static void registered_targets() {
    using namespace ps5;
    auto capture = observed_fixture();
    capture.origin = gpu::Origin::live;
    auto& words = capture.commands.words;
    words[3] = 19;
    words[4] = 2;
    const auto last = words.size() - 3;
    words.insert(words.end(), {0xc0021018, 19, 1, 0});
    constexpr uint64_t generation = 7;
    constexpr gpu::Address target = 0x200300000;
    const macos::DisplayRegistration current{generation, capture.queue_id, capture.sequence,
                                              19, 320, 180, 1280, {0x210000000, 0x210100000, target}};
    auto registration = current;
    auto verify = [&] {
        return macos::verify_display_target(capture, registration, generation, false);
    };
    auto reject = [&](std::string_view reason) {
        try { verify(); }
        catch (const gpu::Error& e) {
            if (reason != e.reason || e.offset != 2) throw;
            registration = current;
            return;
        }
        throw std::runtime_error("accepted invalid display registration");
    };
    const auto selected = verify();
    if (selected.surface != gpu::rgba_tiles(target, 320, 180) ||
        selected.draw_offset != last || !selected.final_attachment)
        throw std::runtime_error("wrong registered writer");

    registration = {};
    reject("runtime_stale_registration");
    registration.addresses.clear();
    reject("runtime_flip_target");
    registration.addresses.resize(2);
    reject("runtime_flip_target");
    registration.handle = 1;
    reject("runtime_flip_target");
    registration.addresses[2] = 0x220000000;
    reject("runtime_flip_target");
    registration.addresses[1] = target + 65536;
    reject("runtime_flip_alias");
    registration.height = 181;
    reject("runtime_video_extent");
    for (auto pitch : {0u, 1279u, 1284u, UINT32_MAX}) {
        registration.row_bytes = pitch;
        reject("runtime_video_pitch");
    }
    registration.generation--;
    reject("runtime_stale_registration");
    registration.queue_id++;
    reject("runtime_stale_registration");
    capture.sequence++;
    reject("runtime_stale_registration");
    capture.sequence--;
    words[words.size() - 2] = 3;
    reject("runtime_flip_target");
    words[words.size() - 2] = 1;
    words[words.size() - 3] = 1;
    reject("runtime_flip_target");
    words[words.size() - 3] = 19;

    // The second draw writes the requested buffer, then a third draws offscreen.
    registration.addresses[2] = 0x200200000;
    const auto earlier = macos::registered_display_writer(capture, registration, generation);
    if (earlier.final_attachment || earlier.draw_offset >= last ||
        earlier.surface.address != registration.addresses[2])
        throw std::runtime_error("lost selected writer before offscreen draw");
    reject("runtime_flip_target");
    verify();
}

int main() {
    registered_targets();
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
    // Unversioned transport supplies no dimensions, pitch or generation.
    // Exercise the same worker publication and app checks as RuntimeDisplay.
    auto channel = std::make_shared<macos::RuntimeChannel>();
    runtime::Limits limits;
    macos::bind_runtime(limits, channel, gpu::Origin::live);
    capture.origin = gpu::Origin::live;
    for (gpu::Word slot : {2u, 1u}) {
        capture.commands.words[4] = slot;
        limits.observe_submission(capture, addresses);
        macos::RuntimeChannel::Addresses received{};
        auto taken = channel->take(received);
        if (!taken || received != addresses) return 5;
        try {
            macos::verify_display_target(*taken, received, false);
            return 6;
        } catch (const gpu::Error& e) {
            if (std::string_view(e.reason) != (slot == 2 ? "unsupported_frame_flip" : "runtime_video_extent"))
                return 7;
        }
        if (!channel->retire(capture.sequence, false)) return 8;
        ++capture.sequence;
    }
    channel = std::make_shared<macos::RuntimeChannel>();
    macos::bind_runtime(limits, channel, gpu::Origin::live);
    limits.observe_submission(observed_fixture(), addresses);
    if (channel->submitted() || !channel->cancelled()) return 4;
}
