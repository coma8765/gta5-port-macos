#include "guest.hpp"
#include "samples.hpp"
#include "readback.hpp"

#include <iostream>

int generated_frame(const std::filesystem::path& directory, char variant,
                    DisplayFrame& frame, const Present& present) {
    unsigned flips = 0;
    const bool first = variant == 'A';
    frame.variant = variant;
    auto submit = [&](const ps5::gpu::Triangle& state, const ps5::gpu::ShaderPair& pair) {
        const float gain = pair.gain;
        frame.fence = state.fence;
        frame.gain = gain;
        if (gain != (first ? 1.f : .5f) || state.fence != (first ? 7 : 8)) {
            std::cerr << "unexpected_submission guest=" << variant << '\n';
            return 1;
        }
        // Independent source-over expectations. B changes both texture and gain.
        if (first) return check_draw(state, pair, {120, 40, 60, 255},
            {20, 140, 60, 255}, {20, 40, 140, 255}, frame.rgba);
        return check_draw(state, pair, {35, 70, 45, 255},
            {15, 80, 45, 255}, {15, 30, 85, 255}, frame.rgba);
    };
    auto flip = [&](unsigned fence) {
        if (!fence || fence != frame.fence) return 1;
        ++flips;
        std::cout << "flip guest=" << variant << " fence=" << fence << '\n';
        return 0;
    };
    // The async UI takes the readback without crediting the guest queue.
    ps5::runtime::PresentFrame display;
    if (present) display = [&](unsigned fence) {
        return fence == frame.fence ? present(frame) : 1;
    };
    if (int rc = ps5::runtime::DrawGuest(directory, variant).run(submit, flip, display)) return rc;
    return flips == 1 ? 0 : 1;
}
