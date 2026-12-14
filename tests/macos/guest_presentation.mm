#import "macos/guest_input.h"
#include "macos/guest_window.hpp"
#include <iostream>
#include <string_view>
#include <vector>

namespace {
void check_input_and_close(ps5::macos::GuestWindow& window, std::chrono::steady_clock::time_point deadline) {
    auto keyboard = window.keyboard();
    for (NSWindow *candidate in NSApp.windows) {
        if (![candidate.contentView isKindOfClass:PS5GuestInputView.class]) continue;
        auto view = (PS5GuestInputView *)candidate.contentView;
        if ([view keyboard] != keyboard) continue;
        // The opt-in probe needs key-window focus for application dispatch.
        if (!NSApp.active) [NSApp activateIgnoringOtherApps:YES];
        [candidate makeKeyAndOrderFront:nil];
        while ((!NSApp.active || !candidate.isKeyWindow) && std::chrono::steady_clock::now() < deadline) {
            if (!window.poll()) throw std::runtime_error("early_close");
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
        if (!NSApp.active || !candidate.isKeyWindow || candidate.firstResponder != view)
            throw std::runtime_error("guest_input_not_focused");
        auto send = [&](NSEventType type, uint16_t code, NSString *text, NSEventModifierFlags flags = 0) {
            auto event = [NSEvent keyEventWithType:type location:NSZeroPoint modifierFlags:flags
                timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:candidate.windowNumber
                context:nil characters:text charactersIgnoringModifiers:text isARepeat:NO keyCode:code];
            [NSApp sendEvent:event];
        };
        send(NSEventTypeKeyDown, 49, @" ");
        constexpr NSEventModifierFlags releases[] = {0, NSEventModifierFlagCommand};
        for (auto flags : releases) {
            send(NSEventTypeKeyDown, 13, @"w");
            if (keyboard->sample(1).left_y != 0) throw std::runtime_error("missing_w_press");
            send(NSEventTypeKeyUp, 13, @"w", flags);
            if (keyboard->sample(2).left_y != 128)
                throw std::runtime_error(flags ? "stuck_command_w_release" : "stuck_w_release");
            if (keyboard->sample(2).buttons != 0x4000) throw std::runtime_error("lost_held_space");
        }
        send(NSEventTypeKeyUp, 49, @" ");
        if (keyboard->sample(3).buttons) throw std::runtime_error("stuck_space_release");
        auto press = [&] {
            keyboard->key(49, true);
            if (!keyboard->sample(1).buttons) throw std::runtime_error("missing_input");
        };
        auto released = [&] {
            if (keyboard->sample(2).buttons) throw std::runtime_error("stuck_input");
        };
        press();
        [NSNotificationCenter.defaultCenter postNotificationName:NSApplicationDidResignActiveNotification
                                                          object:NSApp];
        released();
        press();
        [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidResignKeyNotification
                                                          object:candidate];
        released();
        press();
        [candidate makeFirstResponder:nil];
        released();
        [candidate makeFirstResponder:view];
        send(NSEventTypeKeyDown, 49, @" ");
        send(NSEventTypeKeyDown, 13, @"w");
        if (!keyboard->sample(4).buttons || keyboard->sample(4).left_y != 0)
            throw std::runtime_error("missing_input_before_cancel");
        std::stop_source stop;
        stop.request_stop();
        try {
            window.present({}, deadline, stop.get_token());
            throw std::runtime_error("ignored_cancellation");
        } catch (const std::runtime_error& error) {
            if (std::string_view(error.what()) != "cancelled") throw;
        }
        const auto after = keyboard->sample(5);
        if (after.buttons || after.left_y != 128) throw std::runtime_error("held_input_after_cancel");
        press();
        [candidate close];
        released();
        if (window.poll()) throw std::runtime_error("lost_close");
        return;
    }
    throw std::runtime_error("missing_guest_view");
}
}

int main() try {
    @autoreleasepool {
        using namespace ps5::macos;
        using namespace std::chrono;
        GuestWindow window;
        constexpr unsigned width = 640, height = 360, pitch = 4 * width + 128;
        std::vector<uint8_t> pixels(pitch * height);
        for (unsigned y = 0; y < height; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                auto offset = pitch * y + 4 * x;
                pixels[offset] = x * 255 / width;
                pixels[offset + 1] = y * 255 / height;
                pixels[offset + 2] = 128;
                pixels[offset + 3] = 255;
            }
        }
        auto deadline = steady_clock::now() + seconds(5);
        auto first = window.present({width, height, pitch, PixelFormat::rgba8, pixels}, deadline);
        if (!window.poll()) return 1;
        auto second = window.present({width, height, pitch, PixelFormat::bgra8, pixels}, deadline);
        if (!(second > first && first > 0)) return 1;
        check_input_and_close(window, deadline);
        GuestWindow reopened;
        auto third = reopened.present({width, height, pitch, PixelFormat::rgba8, pixels}, deadline);
        if (!(third > second) || reopened.keyboard() == window.keyboard() ||
            reopened.keyboard()->sample(3).buttons) return 1;
        std::cout << "Three generated frames presented in order across two windows\n";
    }
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
