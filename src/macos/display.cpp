#include "macos/display.hpp"

namespace ps5::macos {
int present_next(services::Display& display, const Present& present) {
    using services::FlipResult;
    const auto& flip = display.front();
    const auto fence = flip.fence;
    if (!present) {
        display.finish(fence, FlipResult::headless);
        return 0;
    }

    // The viewport may pump AppKit events. Pass it an owned copy, never a
    // guest pointer or a reference into the pending queue.
    DisplayFrame frame{'V', fence, 1.f, flip.rgba};
    int status;
    try {
        status = present(frame);
    } catch (...) {
        display.finish(fence, FlipResult::failed);
        throw;
    }
    display.finish(fence, status ? FlipResult::failed : FlipResult::presented);
    return status;
}
}
