#include "guest.hpp"
#include "macos/presenter.hpp"
#include "readback.hpp"

#include <iostream>
#include <string_view>

static int run(const std::filesystem::path& directory, const Present& present) {
    unsigned flips = 0;
    for (char variant : {'A', 'B'}) {
        const bool first = variant == 'A';
        DisplayFrame frame{variant};
        auto submit = [&](const ps5::gpu::Triangle& state, const ps5::gpu::ShaderPair& pair) {
            const auto gain = pair.gain;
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
        ps5::runtime::PresentFrame display;
        if (present) display = [&](unsigned fence) {
            return fence == frame.fence ? present(frame) : 1;
        };
        if (int rc = ps5::runtime::DrawGuest(directory, variant).run(submit, flip, display)) return rc;
    }
    return flips == 2 ? 0 : 1;
}

int main(int argc, char** argv) try {
    if (argc < 2 || argc > 3 || (argc == 3 && std::string_view(argv[2]) != "--present")) {
        std::cerr << "usage: gpu_frames DRAW_DIRECTORY [--present]\n";
        return 2;
    }
    if (argc == 2) return run(argv[1], {});
    return with_window([&](const Present& present) { return run(argv[1], present); });
} catch (const ps5::gpu::Error& error) {
    std::cerr << error.reason << " offset=" << error.offset << " address=" << error.address << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
