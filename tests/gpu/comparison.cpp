#include "compare/workload.hpp"
#include <cmath>

using namespace ps5::gpu;

// Evaluate the decoded operations in byte units, independent of the reference table.
static Readback reference(const Workload& test, Readback& clear) {
    Readback frame{};
    constexpr auto side = readback_side;
    for (unsigned y = 0; y < side; ++y) {
        for (unsigned x = 0; x < side; ++x) {
            const auto base = (2 * (y / (side / 2)) + x / (side / 2)) * 4;
            const auto* texel = test.draw.texture.data() + base;
            for (unsigned c = 0; c < 4; ++c) {
                auto i = (y * side + x) * 4 + c;
                frame[i] = clear[i] = (test.draw.clear_rgba >> (8 * c)) & 255;
                if (x + y >= side) continue;
                double source = texel[c];
                if (c < 3) {
                    if (test.shaders.color_op == ColorOp::swap_rb) source = texel[2 - c];
                    if (test.shaders.color_op == ColorOp::invert) source = 255 - source;
                    source *= test.shaders.gain;
                }
                if (test.draw.source_over) {
                    const double alpha = texel[3] / 255.;
                    source = source * (c == 3 ? 1. : alpha) + clear[i] * (1 - alpha);
                }
                frame[i] = std::lround(source);
            }
        }
    }
    return frame;
}

int main() {
    Readback clear{};
    constexpr ColorOp operations[]{ColorOp::identity, ColorOp::identity, ColorOp::invert, ColorOp::swap_rb};
    for (unsigned i = 0; i < 8; ++i) {
        auto test = workload(i);
        if (test.draw.fence != i + 1 || test.draw.count != 3 ||
            test.shaders.color_op != operations[i % 4] || test.draw.source_over != (i % 4 != 2) ||
            test.shaders.gain != (i % 4 ? .5f : 1.f)) return 1;
        auto frame = reference(test, clear);
        if (!validate(test, clear, frame) || !equivalent(frame, frame)) return 1;
    }

    auto test = workload(0);
    auto frame = reference(test, clear);
    auto other = frame;
    constexpr auto diagonal = (readback_side - 1) * 4;
    other[diagonal] = 0;
    ++other[0];
    if (!validate(test, clear, other) || !equivalent(frame, other)) return 1;
    ++other[0];
    if (validate(test, clear, other) || equivalent(frame, other)) return 1;
    other = frame;
    --other.back();
    if (validate(test, clear, other) || equivalent(frame, other)) return 1;
    ++clear[diagonal];
    if (validate(test, clear, frame)) return 1;
}
