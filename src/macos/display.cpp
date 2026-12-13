#include "macos/display.hpp"

namespace ps5::macos {
int present_next(services::Display& display, const Present& present) {
    if (!present) return display.present_front({});
    return display.present_front([&](const services::DisplayFlip& flip) {
        // Give the viewport an owned copy of the queued pixels.
        return present(DisplayFrame{'V', flip.fence, 1.f, flip.rgba});
    });
}
}
