#import "macos/guest_input.h"
#include "macos/guest_window.hpp"
#include <iostream>
#include <vector>

namespace {
void check_input_and_close(ps5::macos::GuestWindow& window) {
    auto keyboard = window.keyboard();
    for (NSWindow *candidate in NSApp.windows) {
        if (![candidate.contentView isKindOfClass:PS5GuestInputView.class]) continue;
        auto view = (PS5GuestInputView *)candidate.contentView;
        if ([view keyboard] != keyboard) continue;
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
        check_input_and_close(window);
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
