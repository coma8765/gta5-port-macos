// Synthetic exec target for tools/scoped_pad_tap.cpp. No engine or guest image.
#include "macos/pad_channel.hpp"
#include "services/scoped_pad.hpp"
#include "scoped_live.hpp"

#include <cassert>
#include <sstream>
#include <unistd.h>

using namespace ps5;

struct Output : cpu::GuestMemory {
    uint32_t buttons{};
    std::array<uint8_t,6> axes{};
    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override { return cpu::CopyResult::unmapped; }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
        if (address != 1) return cpu::CopyResult::protected_access;
        assert(bytes.size() == 120);
        std::copy_n(bytes.begin()+4, axes.size(), axes.begin());
        std::memcpy(&buttons, bytes.data(), sizeof(buttons));
        return cpu::CopyResult::ok;
    }
};

int main(int argc, char** argv) {
    runtime::live_profile::Checkpoints options;
    assert(options.parse(argc, argv) && options.pad_stdin && options.load && options.extended_mappings);
    assert(std::string_view(argv[2]) == "--execute-scoped");
    const auto press = std::stoul(options.load);
    std::array<uint32_t,35> expected{};
    std::istringstream masks(argv[1]);
    auto next = press;
    for (std::string mask; std::getline(masks,mask,','); next += 2)
        expected.at(next) = std::stoul(mask);
    const auto release = next - 1;
    assert(options.observe_pad && options.capture_after_pad_poll == release);
    auto source = macos::pad_source(STDIN_FILENO);
    assert(source);
    services::ScopedPad pad;
    Output out;
    cpu::Registers regs{};
    services::Pad::Delivery delivery;
    std::ostringstream trace, expected_trace, silent;
    auto call = [&](std::string_view nid) {
        const auto before = delivery.ordinal;
        auto result = pad.dispatch(nid, out, regs, &delivery);
        options.report_pad_delivery(trace, before, delivery, 7);
        runtime::live_profile::Checkpoints{}.report_pad_delivery(silent, before, delivery, 7);
        return result;
    };
    assert(call(services::pad_init_nid) == 0);
    regs.rdi = services::ScopedUser::initial_user;
    assert(call(services::pad_open_nid) == 1);
    pad.bind(std::move(source));
    const auto state = services::scoped_pad_nids[1];
    regs.rsi = regs.rdx = 1;
    for (unsigned i = 1; i <= 34; ++i) {
        regs.rdi = 2;
        assert(call(state) == 0x80920003 && !out.buttons);
        regs.rdi = 1;
        if (press == 15) {
            regs.rsi = 2;
            assert(call(state) == 0x80920001);
            regs.rsi = 1;
        }
        assert(delivery.ordinal == i - 1);
        if (i % 2) assert(call(services::pad_read_nid) == 1);
        else assert(call(state) == 0);
        assert(out.buttons == expected[i]);
        // Window arrows also deflect the left stick. Releases, Cross, Circle and
        // neutral polls leave both sticks centered and triggers at rest.
        std::array<uint8_t,6> axes{128,128,128,128,0,0};
        if (expected[i] == 128) axes[0] = 0;
        if (expected[i] == 32) axes[0] = 255;
        if (expected[i] == 16) axes[1] = 0;
        if (expected[i] == 64) axes[1] = 255;
        assert(out.axes == axes);
        assert(delivery.ordinal == i && delivery.directions == (out.buttons & 0xf0u));
        assert(delivery.confirm == bool(out.buttons & 0x4000u));
        assert(delivery.cancel == bool(out.buttons & 0x2000u));
        assert(options.pad_capture_ready(delivery) == (i >= release));
        if (i <= 32)
            expected_trace << "pad_delivery=" << i << " directions=" << (out.buttons & 0xf0u)
                           << " indexed_flips=7 confirm=" << unsigned(bool(out.buttons & 0x4000u))
                           << ((out.buttons & 0x2000u) ? " cancel=1" : "") << '\n';
    }
    assert(trace.str() == expected_trace.str() && silent.str().empty());
    pad.bind([] { return services::Pad::Input{.buttons = 0x4040}; });
    assert(call(state) == 0 && out.buttons == 0x4040 && delivery.directions == 0x40 && delivery.confirm);
    assert(!options.pad_capture_ready(delivery));
    pad.bind([] { return services::Pad::Input{.buttons = 0x4000}; });
    assert(call(state) == 0 && !delivery.directions && delivery.confirm && !options.pad_capture_ready(delivery));
    pad.bind([] { return services::Pad::Input{.buttons = 0x2000}; });
    assert(call(state) == 0 && !delivery.confirm && delivery.cancel && !options.pad_capture_ready(delivery));
    pad.bind([] { return services::Pad::Input{}; });
    assert(call(state) == 0 && !delivery.confirm && options.pad_capture_ready(delivery));
    assert(trace.str() == expected_trace.str() && silent.str().empty());
}
