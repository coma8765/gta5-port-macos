#import "macos/controller.h"
#include "macos/pad_channel.hpp"

using namespace ps5;

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 120> bytes{};
    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        return cpu::CopyResult::protected_access;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> data) override {
        if (address != 1 || data.size() != bytes.size()) return cpu::CopyResult::unmapped;
        std::copy(data.begin(), data.end(), bytes.begin());
        return cpu::CopyResult::ok;
    }
};

int main() {
    @autoreleasepool {
        auto keyboard = std::make_shared<macos::GuestKeyboard>();
        macos::PadChannel channel;
        keyboard->observe([&](auto state, bool reset, bool motion) { channel.publish(state, reset, motion); });
        services::Pad pad;
        macos::PadChannel::Cursor consumed{};
        uint64_t time = 0;
        pad.bind([&] { return channel.sample(consumed, ++time); });
        pad.initialize();
        auto handle = pad.open(1, 0, 0, 0);
        auto expect = [&](uint32_t buttons, uint8_t x = 128, uint8_t y = 128,
                          uint8_t rx = 128, uint8_t ry = 128, uint8_t l2 = 0, uint8_t r2 = 0) {
            Memory out;
            pad.read(out, handle, 1, 1);
            uint32_t actual;
            std::memcpy(&actual, out.bytes.data(), 4);
            if (actual != buttons || out.bytes[4] != x || out.bytes[5] != y ||
                out.bytes[6] != rx || out.bytes[7] != ry || out.bytes[8] != l2 ||
                out.bytes[9] != r2 || out.bytes[80] != time)
                throw std::runtime_error("controller snapshot missing from guest PadData");
        };
        PS5ControllerInput *input = [[PS5ControllerInput alloc] initWithKeyboard:keyboard];
        GCController *first = GCController.controllerWithExtendedGamepad;
        auto profile = first.extendedGamepad;
        [input selectFrom:@[first]];
        [profile.buttonA setValue:1];
        auto changed = profile.valueChangedHandler;
        if (!changed) return 1;
        changed(profile, profile.buttonA);
        expect(0x4000);
        // Both pause and resume reset the same keyboard. An unrelated
        // axis callback still includes the held A button in its profile.
        keyboard->reset();
        keyboard->reset();
        expect(0);
        [profile.rightThumbstick setValueForXAxis:1 yAxis:0];
        changed(profile, profile.rightThumbstick);
        expect(0, 128, 128, 255);
        [profile.buttonA setValue:0];
        changed(profile, profile.buttonA);
        expect(0, 128, 128, 255);
        [profile.rightThumbstick setValueForXAxis:0 yAxis:0];
        changed(profile, profile.rightThumbstick);
        expect(0);
        // A trigger pressed while paused also needs a release. A new
        // button pressed on the first post-resume event is independent.
        keyboard->reset();
        [profile.leftTrigger setValue:1];
        changed(profile, profile.leftTrigger);
        keyboard->reset();
        [profile.buttonA setValue:1];
        changed(profile, profile.buttonA);
        expect(0x4000);
        [profile.leftTrigger setValue:0];
        changed(profile, profile.leftTrigger);
        expect(0x4000);
        [profile.leftTrigger setValue:1];
        changed(profile, profile.leftTrigger);
        expect(0x4100, 128, 128, 128, 128, 255);
        [profile.leftTrigger setValue:0];
        changed(profile, profile.leftTrigger);
        expect(0x4000);
        // Disconnect while Cross is sampled down. Reconnect and tap again
        // before the next guest read. The two presses need a release between them.
        [input selectFrom:@[]];
        [profile.buttonA setValue:0];
        [input selectFrom:@[first]];
        changed = profile.valueChangedHandler;
        if (!changed) return 1;
        [profile.buttonA setValue:1];
        changed(profile, profile.buttonA);
        [profile.buttonA setValue:0];
        changed(profile, profile.buttonA);
        for (int i = 1; i <= 100; ++i) {
            [profile.leftThumbstick setValueForXAxis:i / 100.f yAxis:0];
            changed(profile, profile.leftThumbstick);
        }
        expect(0);
        expect(0x4000);
        expect(0);
        expect(0, 255);
        [profile.leftThumbstick setValueForXAxis:0 yAxis:0];
        [profile.buttonMenu setValue:1];
        [profile.dpad setValueForXAxis:0 yAxis:1];
        changed(profile, profile.dpad);
        expect(0x18);
        [profile.leftThumbstick setValueForXAxis:1 yAxis:1];
        [profile.rightThumbstick setValueForXAxis:-1 yAxis:-1];
        [profile.leftTrigger setValue:1];
        [profile.rightTrigger setValue:1];
        changed(profile, profile.leftTrigger);
        expect(0x318, 255, 0, 0, 255, 255, 255);
        keyboard->key(0, true);   // A overrides X only.
        expect(0x318, 0, 0, 0, 255, 255, 255);
        keyboard->key(125, true); // Down cancels physical Up.
        expect(0x308, 0, 0, 0, 255, 255, 255);
        [input selectFrom:@[]];  // Disconnect preserves held keyboard keys.
        expect(0x40, 0);
        if (profile.valueChangedHandler) return 1;
        keyboard->reset();
        expect(0);
        [input selectFrom:@[first]];
        changed(profile, profile.leftTrigger); // Retired handler on the same profile.
        expect(0);
        auto reconnected = profile.valueChangedHandler;
        [profile.leftThumbstick setValueForXAxis:0 yAxis:0];
        [profile.rightThumbstick setValueForXAxis:0 yAxis:0];
        reconnected(profile, profile.leftThumbstick);
        expect(0); // Held menu, D-pad and triggers suppressed after refocus.
        [profile.buttonMenu setValue:0];
        [profile.dpad setValueForXAxis:0 yAxis:0];
        [profile.leftTrigger setValue:0];
        [profile.rightTrigger setValue:0];
        reconnected(profile, profile.leftTrigger);
        // High-rate motion must not bury a quick action in the edge queue.
        [profile.buttonX setValue:1];
        reconnected(profile, profile.buttonX);
        for (int i = 1; i <= 100; ++i) {
            [profile.leftThumbstick setValueForXAxis:i / 100.f yAxis:0];
            reconnected(profile, profile.leftThumbstick);
        }
        [profile.buttonX setValue:0];
        reconnected(profile, profile.buttonX);
        expect(0x8000);
        expect(0x8000, 255);
        expect(0, 255);
        input = nil;
        reconnected(profile, profile.leftThumbstick);
        expect(0);
    }
}
