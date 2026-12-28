#include "scoped_indexed.hpp"
#include "scoped_mip.hpp"

#include <array>
#include <bit>
#include <cstdlib>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace ps5::gpu {
static auto render_scoped_indexed(uint32_t width, uint32_t height, std::span<const ScopedIndexedDraw> draws) {
    auto runs = prepare_indexed_runs(width, height, draws, std::nullopt);
    runs->append(draws.size());
    return runs->finish();
}
#ifdef PS5_INDEXED_PARITY
decltype(render_scoped_indexed) reference_scoped_indexed;
#endif
}

using namespace ps5::gpu;
namespace {
// Optional differential build links the pre-migration renderer as a test oracle.
auto render(uint32_t width, uint32_t height, std::span<const ScopedIndexedDraw> draws) {
    auto pixels = render_scoped_indexed(width, height, draws);
#ifdef PS5_INDEXED_PARITY
    if (pixels != reference_scoped_indexed(width, height, draws))
        throw std::runtime_error("indexed_reference_mismatch");
    std::cout << "matched draws=" << draws.size() << " bytes=" << pixels.size() << '\n';
#endif
    return pixels;
}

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
    const auto near_opaque = bytes(std::array<float, 4>{1, 1, 0x1p-11f, 1});
    auto tinted = vertices;
    tinted[3 * sizeof(Vertex) + 35] = 254;

    // A half-alpha red draw touches only the right half. With source-over
    // blending the prior blue and its alpha both contribute to the result.
    const std::array<uint8_t,4> faded{255,0,0,128};
    const std::array partial{ScopedIndexedDraw{indices,vertices,right,controls,faded}};
    std::vector<uint8_t> previous(width * height * 4);
    for (size_t i = 0; i < previous.size(); i += 4) {
        previous[i] = 255;
        previous[i+3] = 64;
    }
    for (bool load : {false,true}) {
        metal::InitialColor8 initial;
        if (load) initial = previous;
        auto batch = prepare_indexed_runs(width,height,partial,initial);
        batch->append(1);
        const auto result = batch->finish();
        for (size_t i = 0; i < width*height; ++i) {
            const bool drawn = i % width >= width/2;
            const int blue = load ? (drawn ? 127 : 255) : 0;
            const int alpha = drawn ? (load ? 160 : 128) : (load ? 64 : 0);
            const int tolerance = drawn ? 1 : 0;
            if (std::abs(result[i*4] - blue) > tolerance || result[i*4+1] ||
                std::abs(result[i*4+2] - (drawn ? 128 : 0)) > tolerance ||
                std::abs(result[i*4+3] - alpha) > tolerance)
                throw std::runtime_error("indexed_partial_blend");
        }
    }
    auto reject_initial = [&](auto initial, auto candidate, std::string_view expected) {
        try { (void)prepare_indexed_runs(width,height,candidate,initial); }
        catch (const std::runtime_error& e) {
            if (e.what() == expected) return;
            throw;
        }
        throw std::runtime_error("accepted_invalid_initial_state");
    };
    reject_initial(std::span(previous).subspan(1), partial, "invalid_initial_color");
    auto invalid = partial;
    const auto nan_control = bytes(std::array<float,4>{1,1,NAN,1});
    invalid[0].controls = nan_control;
    reject_initial(std::nullopt, invalid, "invalid_indexed_alpha");

    auto reject_overwrite = [&](ScopedIndexedDraw first) {
        try { (void)prepare_indexed_runs(width,height,std::span(&first,1),std::nullopt,true); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "nonopaque_indexed_first_draw") return;
            throw;
        }
        throw std::runtime_error("accepted_destination_dependent_draw");
    };
    // Binary16 alpha can round up to 255 on storage. Require the source
    // proof even if readback alone would pass.
    reject_overwrite({indices, vertices, identity, near_opaque, red});
    reject_overwrite({indices, tinted, identity, controls, red});
    reject_overwrite({indices, vertices, identity, controls, faded});
    reject_overwrite({indices, vertices, identity, controls, faded, {},
                      IndexedVariant::interpolated, true});

    const auto pixels = render(width, height, draws);
    auto runs = prepare_indexed_runs(width, height, draws, std::nullopt);
    runs->append(1);
    runs->append(1);
    if (runs->finish() != pixels) throw std::runtime_error("indexed_split_mismatch");
#ifndef PS5_INDEXED_PARITY
    // The clip-space program ignores the matrix, vertex colors and controls.
    const std::array direct{ScopedIndexedDraw{indices, tinted, right, near_opaque, red, {},
                                              IndexedVariant::interpolated, true}, draws[1]};
    if (render(width, height, direct) != pixels)
        throw std::runtime_error("indexed_clip_interpolation");
#endif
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
    const std::array masked{draws[0],
        ScopedIndexedDraw{indices, quad, identity, settings, mask, coverage, IndexedVariant::coverage}};
    auto reject_binding = [&](ScopedIndexedDraw draw, std::string_view expected) {
        const std::array candidate{draws[0], draw};
        try {
            (void)render_scoped_indexed(width, height, candidate);
        } catch (const std::runtime_error& e) {
            if (e.what() == expected) return;
            throw;
        }
        throw std::runtime_error("accepted_invalid_indexed_binding");
    };
    reject_overwrite(masked[1]);
    auto bad = masked[1];
    bad.matrix = {};
    reject_binding(bad, "invalid_indexed_matrix_binding");
    bad = masked[1];
    bad.controls = {};
    reject_binding(bad, "invalid_indexed_controls_binding");
    bad = masked[1];
    bad.coverage = {};
    reject_binding(bad, "invalid_indexed_coverage_binding");
    bad = masked[1];
    bad.rgba = {};
    reject_binding(bad, "invalid_indexed_texture_binding");
    const auto blended = render(width, height, masked);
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

    // Rectangular mask uses the same coverage expression at every UV.
    // p=(0.5,0.125,0.375) gives mid=lo=0.25 and denominator 1.
    // Red sample ~0.216 and tint alpha 128 give ~60/255 source alpha.
    std::vector<uint8_t> rect(scoped_rect_mip_bytes);
    for (size_t i = 2; i < rect.size(); i += 4) rect[i] = 128;
    auto translucent = quad;
    for (size_t i = 0; i < translucent.size(); i += sizeof(Vertex)) {
        translucent[i+32] = translucent[i+33] = translucent[i+34] = 255;
        translucent[i+35] = 128;
    }
    const auto shape = bytes(std::array<float, 24>{
        0,0,0,0, -1,0.5f,0.25f,0, 0,0,0.5f,0.125f,0.375f});
    settings = bytes(std::array<float, 8>{1, 1, 0, 2});
    const std::array rectangular{draws[0],
        ScopedIndexedDraw{indices, translucent, identity, settings, rect, shape, IndexedVariant::tint}};
    // All bindings are valid for tint, but cannot select it for a coverage program.
    bad = rectangular[1];
    bad.variant = IndexedVariant::coverage;
    reject_binding(bad, "invalid_indexed_coverage_binding");
    const auto result = render(width, height, rectangular);
    if (result.size() != pixels.size()) throw std::runtime_error("indexed_rect_extent");
    // Contrast 2 about 0.25 produces RGB (0,0.75,0.25) over opaque red.
    for (size_t i = 0; i < result.size(); i += 4)
        if (std::abs(result[i] - 15) > 2 || std::abs(result[i+1] - 45) > 2 ||
            std::abs(result[i+2] - 195) > 2 || result[i+3] != 255)
            throw std::runtime_error("indexed_rect_coverage");
    settings = bytes(std::array<float, 8>{1, 1, 0, 1, 1});
    rejected = false;
    try {
        (void)render_scoped_indexed(width, height, rectangular);
    } catch (const std::runtime_error& e) {
        rejected = std::string_view(e.what()) == "unsupported_indexed_effect";
    }
    if (!rejected) throw std::runtime_error("accepted_indexed_rect_effect");

    // At U=0.25 the phased sine is zero. Squaring its biased value
    // gives 0.25, then a floor of 0.25 raises the scale to 0.4375.
    auto fixed_uv = vertices;
    for (size_t i = 0; i < fixed_uv.size(); i += sizeof(Vertex)) {
        const auto u = bytes(0.25f);
        std::memcpy(fixed_uv.data() + i, u.data(), u.size());
    }
    const auto palette = bytes(std::array<float,36>{
        0,0,0,0, 0,0,0,0, 0,1,0,0, 1,0,0,0, 0,0,0,0, 0,0,1,0, 2,0.25f});
    std::vector<uint8_t> small(scoped_small_mip_bytes);
    settings = bytes(std::array<float, 8>{1, 1, 0, 1});
    const std::array phased{draws[0],
        ScopedIndexedDraw{indices, fixed_uv, identity, settings, small, palette, IndexedVariant::gradient}};
    auto check_palette = [&](uint8_t sample_red, uint8_t sample_green, int green_out, int blue_out) {
        for (size_t i = 0; i < small.size(); i += 4) {
            small[i] = 255;
            small[i+1] = sample_green;
            small[i+2] = sample_red;
        }
        const auto output = render(width, height, phased);
        if (output.size() != pixels.size()) throw std::runtime_error("indexed_palette_extent");
        for (size_t i = 0; i < output.size(); i += 4)
            if (std::abs(output[i] - blue_out) > 2 || std::abs(output[i+1] - green_out) > 2 ||
                std::abs(output[i+2] - 143) > 2 || output[i+3] != 255)
                throw std::runtime_error("indexed_palette_coverage");
    };
    // Blue selects green, then red overrides that result with blue.
    check_palette(0, 255, 112, 0);
    check_palette(255, 0, 0, 112);

    // Distinct uploads on both sides of the 32-overlay command boundary.
    // Draws before the blue right half must leave their green left half intact.
    const std::array<uint8_t, 4> lime{0,255,0,255};
    const auto left = bytes(std::array<float,16>{
        0.5f,0,0,0, 0,1,0,0, 0,0,1,0, -0.5f,0,0,1});
    std::vector<ScopedIndexedDraw> many(32, draws.front());
    many.push_back({indices, vertices, left, controls, lime});
    many.push_back(draws.back());
    const auto split = render(width, height, many);
    for (size_t i = 0; i < width * height; ++i) {
        const auto& expected = i % width < width / 2 ? lime : blue;
        if (split[i*4] != expected[2] || split[i*4+1] != expected[1] ||
            split[i*4+2] != expected[0] || split[i*4+3] != 255)
            throw std::runtime_error("indexed_overlay_boundary");
    }
    // Exercise both vertex upload modes and index-slot reuse. Offset the
    // large stream's quad so reusing stale indices reads a degenerate quad.
    std::vector<uint8_t> padded(128 * sizeof(Vertex));
    padded.insert(padded.end(), vertices.begin(), vertices.end());
    auto offset = indices;
    for (auto& index : offset) index += 128;
    auto large = many;
    for (size_t i = 0; i < large.size(); i += 2) {
        large[i].indices = offset;
        large[i].vertices = padded;
    }
    // In the final command group, replace the first group's index slot
    // with a vertex upload and shift the indices to the next slot.
    large.back().indices = offset;
    large.back().vertices = padded;
    if (render(width, height, large) != split)
        throw std::runtime_error("indexed_stream_reuse");

    const std::array mixed{draws[0], masked[1], rectangular[1], phased[1], draws[1]};
    if (!indexed_rgb_varies(render(width, height, mixed)))
        throw std::runtime_error("indexed_mixed_profiles");

    // The coverage shader uses a separate destination-alpha equation.
    // With transparent black underneath its stored alpha is the coverage.
    const auto mask_first = render_scoped_indexed(width,height,std::span(masked).last(1));
    for (size_t i = 0; i < width*height; ++i) {
        const int alpha = i / width < height / 2 ? 55 : 119;
        if (std::abs(mask_first[i*4+3] - alpha) > 2)
            throw std::runtime_error("indexed_first_mask_alpha");
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "indexed_uma_unavailable" ? 77 : 1;
}
