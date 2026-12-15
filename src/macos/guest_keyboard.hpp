#pragma once

#include "services/pad.hpp"

#include <atomic>
#include <functional>
#include <utility>

namespace ps5::macos {
// One main-thread writer publishes a complete key state to the guest thread.
// Physical key positions follow HIToolbox/Events.h (kVK_ANSI_* and kVK_*).
class GuestKeyboard {
    enum Key : unsigned {
        a, d, w, s, j, l, i, k, left, right, up, down, one, three, q, e,
        z, space, x, c, v, enter, tab, f, h, count
    };

    static constexpr uint16_t codes[count]{
        0x00, 0x02, 0x0d, 0x01, 0x26, 0x25, 0x22, 0x28, // WASD, IJKL
        0x7b, 0x7c, 0x7e, 0x7d, 0x12, 0x14, 0x0c, 0x0e, // arrows, 1/3, Q/E
        0x06, 0x31, 0x07, 0x08, 0x09, 0x24, 0x30, 0x03, 0x04
    };
    static_assert(count <= 32);
    std::atomic<uint32_t> held_{};

    using Observer = std::function<void(services::Pad::Input, bool)>;
    Observer observer_;

public:
    // Main thread only. Reset invalidates queued edges from the old focus.
    void observe(Observer observer) { observer_ = std::move(observer); }

    // Ignore repeats, including those delivered after refocusing the window.
    // Keep aliases distinct so releasing Space while holding Z retains Cross.
    bool key(uint16_t code, bool pressed, bool repeat = false) {
        for (unsigned index = 0; index < count; ++index) {
            if (codes[index] != code) continue;
            const uint32_t mask = 1u << index;
            const auto before = held_.load();
            if (!pressed) held_.fetch_and(~mask);
            else if (!repeat) held_.fetch_or(mask);
            if (observer_ && held_.load() != before) observer_(sample(0), false);
            return true;
        }
        return false;
    }

    void reset() {
        held_.store(0);
        if (observer_) observer_(sample(0), true);
    }

    services::Pad::Input sample(uint64_t timestamp_us) const {
        // Button bits, stick center, Y direction and trigger ranges:
        // https://github.com/sub0x00001/octet/blob/9ba8d57d42abb976e56f8bfa05108b0c6f8b25cf/src/pad.h#L9-L34
        const auto keys = held_.load();
        auto held = [keys](Key key) { return (keys & (1u << key)) != 0; };
        auto axis = [&](Key low, Key high) -> uint8_t {
            if (held(low) == held(high)) return 128;
            return held(low) ? 0 : 255;
        };
        services::Pad::Input input;
        input.timestamp = timestamp_us;
        input.left_x = axis(a, d);
        input.left_y = axis(w, s);
        input.right_x = axis(j, l);
        input.right_y = axis(i, k);
        input.l2 = held(one) ? 255 : 0;
        input.r2 = held(three) ? 255 : 0;
        if (held(f)) input.buttons |= 0x0002; // L3
        if (held(h)) input.buttons |= 0x0004; // R3
        if (held(enter)) input.buttons |= 0x0008;
        if (held(up) != held(down)) input.buttons |= held(up) ? 0x0010 : 0x0040;
        if (held(left) != held(right)) input.buttons |= held(left) ? 0x0080 : 0x0020;
        if (held(one)) input.buttons |= 0x0100;
        if (held(three)) input.buttons |= 0x0200;
        if (held(q)) input.buttons |= 0x0400;
        if (held(e)) input.buttons |= 0x0800;
        if (held(v)) input.buttons |= 0x1000; // Triangle
        if (held(x)) input.buttons |= 0x2000; // Circle
        if (held(z) || held(space)) input.buttons |= 0x4000; // Cross
        if (held(c)) input.buttons |= 0x8000; // Square
        if (held(tab)) input.buttons |= 0x00100000; // Touch pad click
        return input;
    }
};
}
