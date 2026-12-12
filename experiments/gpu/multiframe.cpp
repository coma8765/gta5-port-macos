#include "guest.hpp"
#include "macos/presenter.hpp"
#include "readback.hpp"

#include <iostream>
#include <string_view>

using ps5::gpu::ColorOp;

namespace {
struct Expected {
    unsigned fence;
    ColorOp op;
    Pixel top_left, top_right, bottom_left;
    unsigned uploads;
};

// Independent reference values after source-over blending with (20, 40, 60).
constexpr Expected sequence[]{
    {7, ColorOp::identity, {120, 40, 60, 255}, {20, 140, 60, 255}, {20, 40, 140, 255}, 1},
    {8, ColorOp::swap_rb, {40, 40, 140, 255}, {40, 140, 40, 255}, {120, 40, 40, 255}, 1},
    {9, ColorOp::invert, {88, 48, 128, 255}, {128, 27, 128, 255}, {128, 128, 47, 255}, 2},
};

int run(const std::filesystem::path& directory, const Present& present) {
    ps5::runtime::DrawGuest guest(directory, 'M');
    MetalRenderer renderer;
    for (const auto& expected : sequence) {
        DisplayFrame frame{'M'};
        auto submit = [&](const ps5::gpu::Triangle& draw, const ps5::gpu::ShaderPair& pair) {
            if (draw.fence != expected.fence || pair.color_op != expected.op || pair.gain != 1) {
                std::cerr << "unexpected_submission fence=" << draw.fence << '\n';
                return 1;
            }
            frame.fence = draw.fence;
            frame.gain = pair.gain;
            return renderer.check_draw(draw, pair, expected.top_left, expected.top_right,
                                       expected.bottom_left, frame.rgba);
        };
        auto flip = [&](unsigned fence) {
            if (fence != frame.fence || renderer.uploads() != expected.uploads ||
                renderer.pipelines() != 1) {
                std::cerr << "unexpected_frame_resources fence=" << fence << '\n';
                return 1;
            }
            std::cout << "flip guest=M fence=" << fence << " uploads=" << renderer.uploads()
                      << " pipelines=" << renderer.pipelines() << '\n';
            return 0;
        };
        ps5::runtime::PresentFrame display;
        if (present) display = [&](unsigned fence) {
            return fence == frame.fence ? present(frame) : 1;
        };
        if (int rc = guest.run(submit, flip, display)) return rc;
    }
    return 0;
}
}

int main(int argc, char** argv) try {
    if (argc == 2) return run(argv[1], {});
    if (argc == 3 && std::string_view(argv[2]) == "--present")
        return with_window([&](const Present& present) { return run(argv[1], present); });
    std::cerr << "usage: gpu_multiframe DRAW_DIRECTORY [--present]\n";
    return 2;
} catch (const ps5::gpu::Error& error) {
    std::cerr << error.reason << " offset=" << error.offset << " address=" << error.address << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
