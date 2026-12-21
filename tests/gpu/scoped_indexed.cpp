#include "scoped_indexed.hpp"
#include "scoped_mip.hpp"

#include <array>
#include <bit>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
struct Vertex {
    std::array<float, 4> uv{0, 0, 1, 1};
    std::array<float, 2> auxiliary{};
    float x, y;
    uint32_t color = UINT32_MAX;
    uint32_t padding{};
};
static_assert(sizeof(Vertex) == 40);

auto bytes(const auto& value) {
    return std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
}
}

int main() try {
    constexpr std::array<uint8_t, 8> flat{0, 188, 255, 255, 0, 188, 255, 0};
    if (indexed_rgb_varies(flat) || indexed_rgb_varies({}) || indexed_rgb_varies(std::span(flat).first(7)))
        throw std::runtime_error("flat flip classified as varied");
    constexpr uint32_t width = 32, height = 16;
    const std::array<uint32_t, 6> indices{0, 1, 2, 2, 1, 3};
    const auto vertices = bytes(std::array{
        Vertex{.x=-1, .y=-1}, Vertex{.x=1, .y=-1},
        Vertex{.x=-1, .y=1}, Vertex{.x=1, .y=1}});
    const auto identity = bytes(std::array<float, 16>{
        1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1});
    const auto right = bytes(std::array<float, 16>{
        0.5f,0,0,0, 0,1,0,0, 0,0,1,0, 0.5f,0,0,1});
    const auto controls = bytes(std::array<float, 4>{1, 1, 0, 1});
    const std::array<uint8_t, 4> red{255, 0, 0, 255}, blue{0, 0, 255, 255};
    const std::array draws{
        ScopedIndexedDraw{indices, vertices, identity, controls, red},
        ScopedIndexedDraw{indices, vertices, right, controls, blue}};
    auto reject_translucent = [&](ScopedIndexedDraw first) {
        const std::array candidate{first, draws[1]};
        try {
            (void)render_scoped_indexed(width, height, candidate);
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "nonopaque_indexed_first_draw") return;
            throw;
        }
        throw std::runtime_error("accepted_translucent_first_draw");
    };
    // 1 - 2^-11 is representable in binary16 but rounds to 255 in BGRA8.
    const auto near_opaque = bytes(std::array<float, 4>{1, 1, 0x1p-11f, 1});
    reject_translucent({indices, vertices, identity, near_opaque, red});
    auto faded = red;
    faded[3] = 254;
    reject_translucent({indices, vertices, identity, controls, faded});
    auto tinted = vertices;
    tinted[3 * sizeof(Vertex) + 35] = 254;
    reject_translucent({indices, tinted, identity, controls, red});

    const auto pixels = render_scoped_indexed(width, height, draws);
    if (!indexed_rgb_varies(pixels)) throw std::runtime_error("missed two-color flip");
    if (pixels.size() != width * height * 4) throw std::runtime_error("indexed_extent");
    for (size_t i = 0; i < width * height; ++i) {
        const auto& rgba = i % width < width / 2 ? red : blue;
        if (pixels[i*4] != rgba[2] || pixels[i*4+1] != rgba[1] ||
            pixels[i*4+2] != rgba[0] || pixels[i*4+3] != 255)
            throw std::runtime_error("indexed_bgra_composite");
    }
    // Green tint over opaque red. Only the stored BGRA red channel is
    // nonzero, including in the mip tail. Sampling sRGB 128 gives ~0.216.
    std::vector<uint8_t> mask(scoped_mip_bytes);
    for (size_t i = 2; i < mask.size(); i += 4) mask[i] = 128;
    constexpr uint32_t green = 0xff00ff00;
    const auto quad = bytes(std::array{
        Vertex{.uv={0,2,1,0.5f}, .x=-1, .y=-1, .color=green},
        Vertex{.uv={1,2,1,0.5f}, .x= 1, .y=-1, .color=green},
        Vertex{.uv={0,0,1,0.5f}, .x=-1, .y= 1, .color=green},
        Vertex{.uv={1,0,1,0.5f}, .x= 1, .y= 1, .color=green}});
    const auto coverage = bytes(std::array<float, 16>{0, 0, 0.5f, 0.5f, 0, 0.5f});
    auto settings = bytes(std::array<float, 8>{1, 1, 0, 1});
    const std::array masked{draws[0], ScopedIndexedDraw{indices, quad, identity, settings, mask, coverage}};
    const auto blended = render_scoped_indexed(width, height, masked);
    if (blended.size() != pixels.size()) throw std::runtime_error("indexed_mask_extent");
    for (size_t i = 0; i < width * height; ++i) {
        // Scaled UV.y <= 0.5 selects the sample. The other branch adds
        // 0.25 before blending. Allow two codes for filtering and rounding.
        const int alpha = i / width < height / 2 ? 55 : 119;
        if (blended[i*4] > 2 || std::abs(blended[i*4+1] - alpha) > 2 ||
            std::abs(blended[i*4+2] - (255 - alpha)) > 2 || blended[i*4+3] != 255)
            throw std::runtime_error("indexed_mask_coverage");
    }
    settings = bytes(std::array<float, 8>{1, 1, 0, 1, 1});
    bool rejected = false;
    try {
        (void)render_scoped_indexed(width, height, masked);
    } catch (const std::runtime_error& e) {
        rejected = std::string_view(e.what()) == "unsupported_indexed_effect";
    }
    if (!rejected) throw std::runtime_error("accepted_indexed_mask_effect");

    try {
        (void)render_scoped_indexed(width, height, std::span(draws).last(1));
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()) == "incomplete_indexed_coverage") return 0;
        throw;
    }
    throw std::runtime_error("accepted_incomplete_first_draw");
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "indexed_uma_unavailable" ? 77 : 1;
}
