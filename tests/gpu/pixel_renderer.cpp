#include "pixel_renderer.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <string_view>
#include <iostream>
#include <stdexcept>

using namespace ps5::gpu;
using Pixel = std::array<uint8_t, 4>;

static void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

static int guest_attributes(std::span<const Word> pixel, const ImageView& texture,
                            const ImageView& target, const RasterState& six,
                            std::span<const Word> xyuv, std::span<const uint8_t> rectangle,
                            const std::vector<uint8_t>& expected) {
    Word typed[]{
        0xe00c2000, 0x80000100, // position via s[0:3]
        0xe00c2000, 0x80010500, // normalized RGBA via s[4:7]
        0xbf8c3f70, 0xf80008cf, 0x04030201,
        0xf8000203, 0x00000605, 0xbf810000
    };
    struct Record {
        std::array<float, 4> position;
        Pixel rgba;
    };
    static_assert(sizeof(Record) == 20);
    // W=2. Dividing clip XY by W restores the corners of the XYUV control.
    const Record tl{{-2, 2, 0, 2}, {0, 0, 255, 255}};
    const Record tr{{ 2, 2, 0, 2}, {255, 0, 0, 255}};
    const Record bl{{-2,-2, 0, 2}, {0, 255, 255, 0}};
    const Record br{{ 2,-2, 0, 2}, {255, 255, 0, 0}};
    std::array records{tl, tr, bl, tr, br, bl};
    auto packed = [&] { return std::bit_cast<std::array<uint8_t, 120>>(records); };
    PixelRenderer renderer;
    std::vector<uint8_t> out;
    auto render = [&](unsigned variants) {
        if (int rc = renderer.draw(pixel, texture, target, six, out, typed, packed())) return rc;
        check(renderer.translations() == variants && renderer.pipelines() == variants,
              "incorrect typed vertex cache key");
        return 0;
    };
    auto uniform = [&](Pixel color) {
        auto result = std::vector<uint8_t>(target.bytes.begin(), target.bytes.end());
        for (Word y = 0; y < target.height; ++y)
            for (Word x = 0; x < target.width; ++x)
                std::ranges::copy(color, result.begin() + y * target.row_bytes + 4 * x);
        check(result == out, "typed vertex sampling mismatch");
    };

    if (int rc = render(1)) return rc;
    check(out == expected, "typed rectangle differs from XYUV");
    // Draw the same rectangle once after eighteen degenerate vertices.
    // Only the upload size changes, so the existing pipeline must be reused.
    auto stream = six;
    stream.vertex_count = 24;
    std::array<Record, 24> batch;
    batch.fill(tl);
    std::ranges::copy(records, batch.end() - 6);
    auto upload = std::bit_cast<std::array<uint8_t, 480>>(batch);
    if (int rc = renderer.draw(pixel, texture, target, stream, out, typed, upload)) return rc;
    check(out == expected && renderer.translations() == 1 && renderer.pipelines() == 1,
          "streamed draw lost last records or rebuilt pipeline");

    // UNORM8 values immediately below and above the nearest-sample boundary.
    for (auto& record : records) record.rgba = {127,128,128,127};
    if (int rc = render(1)) return rc;
    uniform({10,20,110,128});
    typed[8] = 0x00000807; // export BA instead of RG
    if (int rc = render(2)) return rc;
    uniform({10,120,30,128});
    for (auto& record : records) record.rgba = {255,0,255,255};
    if (int rc = render(2)) return rc;
    uniform({127,127,127,128});

    // Switch to the untyped four-dword load and return to the typed input.
    if (int rc = renderer.draw(pixel, texture, target, six, out, xyuv, rectangle)) return rc;
    check(renderer.translations() == 3 && out == expected, "mixed vertex fetch ABIs");
    typed[8] = 0x00000605;
    if (int rc = render(3)) return rc;
    uniform({10,120,30,128});

    const auto before = out;
    auto reject = [&](Word count, std::span<const Word> program, std::span<const uint8_t> data,
                      std::string_view stage) {
        auto state = six;
        state.vertex_count = count;
        try {
            renderer.draw(pixel, texture, target, state, out, program, data);
        } catch (const Error& e) {
            check(e.stage && e.stage == stage && out == before &&
                  renderer.translations() == 3 && renderer.pipelines() == 3,
                  "bad typed request changed output or cache");
            return;
        }
        throw std::runtime_error("accepted invalid attribute stream");
    };
    const auto data = packed();
    reject(24, typed, std::span(upload).first(479), "resource");
    reject(24, typed, std::array<uint8_t, 481>{}, "resource");
    reject(24, xyuv, std::array<uint8_t, 384>{}, "resource");
    reject(6, typed, upload, "resource");
    reject(6, typed, std::span(data).first(119), "resource");
    reject(6, typed, std::array<uint8_t, 121>{}, "resource");
    reject(6, typed, rectangle, "resource");
    reject(6, xyuv, data, "resource");
    reject(3, typed, std::span(data).first(60), "resource");
    reject(3, typed, data, "resource");
    reject(6, std::span(typed).first(9), data, "vertex");
    // A second load from the position descriptor must not hit the valid pair.
    typed[3] = typed[1];
    reject(6, typed, data, "vertex");
    return 0;
}

static int guest_triangle(std::span<const Word> pixel, const ImageView& texture,
                          const ImageView& target, const RasterState& state,
                          const std::vector<uint8_t>& control) {
    Word vertex[]{
        0xe0382000, 0x80000100, 0xbf8c3f70, // load xyuv and wait
        0x7e0a0280, 0x7e0c02f2,             // z = 0, w = 1
        0xf80008cf, 0x06050201,             // position
        0xf8000203, 0x00000403, 0xbf810000  // parameter 0 = uv
    };
    using Records = std::array<float, 12>;
    using Bytes = std::array<uint8_t, 48>;
    auto bytes = std::bit_cast<Bytes>(Records{-1,1,0,0, 1,1,1,0, -1,-1,0,1});
    PixelRenderer renderer;
    std::vector<uint8_t> out;
    auto render = [&](unsigned variants) {
        if (int rc = renderer.draw(pixel, texture, target, state, out, vertex, bytes)) return rc;
        check(renderer.translations() == variants && renderer.pipelines() == variants,
              "incorrect vertex program cache key");
        return 0;
    };
    auto at = [&](Word x, Word y, Pixel expected) {
        const auto offset = target.row_bytes * y + x * 4;
        check(out.size() == target.bytes.size() &&
              std::equal(expected.begin(), expected.end(), out.begin() + offset),
              "unexpected vertex program output");
    };
    if (int rc = renderer.draw(pixel, texture, target, state, out)) return rc;
    if (int rc = render(2)) return rc;
    check(out == control, "guest triangle differs from control");
    at(10, 1, {10,120,30,128});
    at(1, 10, {10,20,110,128});

    // Both triangles use the same stage pair. Count and record data are
    // runtime inputs, so changing either must preserve the cached pipeline.
    auto six = state;
    six.vertex_count = 6;
    const auto rectangle = std::bit_cast<std::array<uint8_t, 96>>(std::array<float, 24>{
        -1,1,0,0, 1,1,1,0, -1,-1,0,1,
        1,1,1,0, 1,-1,1,1, -1,-1,0,1});
    if (int rc = renderer.draw(pixel, texture, target, six, out, vertex, rectangle)) return rc;
    check(renderer.translations() == 2 && renderer.pipelines() == 2, "count rebuilt the pipeline");
    for (Word y = 0; y < 16; ++y)
        for (Word x = 0; x < 16; ++x)
            at(x, y, y < 8 ? (x < 8 ? Pixel{110,20,30,128} : Pixel{10,120,30,128})
                           : (x < 8 ? Pixel{10,20,110,128} : Pixel{127,127,127,128}));
    if (int rc = guest_attributes(pixel, texture, target, six, vertex, rectangle, out)) return rc;
    const auto full = out;
    auto line_state = six;
    line_state.topology = PrimitiveTopology::line_list;
    // Clip Y values project onto centers of rows 2, 7 and 14.
    const auto lines = std::bit_cast<std::array<uint8_t, 96>>(std::array<float, 24>{
        -1, 11.f/16,0,0, 1, 11.f/16,0,0,
        -1,  1.f/16,0,0, 1,  1.f/16,0,0,
        -1,-13.f/16,0,0, 1,-13.f/16,0,0});
    if (int rc = renderer.draw(pixel, texture, target, line_state, out, vertex, lines)) return rc;
    for (Word y = 0; y < 16; ++y)
        for (Word x = 0; x < 16; ++x)
            at(x, y, y == 2 || y == 7 || y == 14 ? Pixel{110,20,30,128} : Pixel{20,40,60,255});
    if (int rc = renderer.draw(pixel, texture, target, six, out, vertex, rectangle)) return rc;
    check(out == full && renderer.pipelines() == 2 && renderer.translations() == 2,
          "returning to triangles changed pixels or rebuilt the pipeline");
    auto invalid = [&](Word count, std::span<const Word> program, std::span<const uint8_t> data) {
        auto bad = state;
        bad.vertex_count = count;
        try {
            renderer.draw(pixel, texture, target, bad, out, program, data);
        } catch (const Error&) {
            check(out == full && renderer.pipelines() == 2, "invalid count published output");
            return;
        }
        throw std::runtime_error("accepted invalid vertex count or extent");
    };
    invalid(6, {}, {});
    invalid(24, {}, {});
    invalid(6, vertex, bytes);
    invalid(6, vertex, std::span(rectangle).first(95));
    invalid(3, vertex, rectangle);
    invalid(4, vertex, std::span(rectangle).first(64));

    // Move the triangle to the opposite half with identical shader code.
    // Uncovered pixels retain the value loaded from the target.
    bytes = std::bit_cast<Bytes>(Records{1,-1,0,0, -1,-1,1,0, 1,1,0,1});
    if (int rc = render(2)) return rc;
    at(1, 1, {20,40,60,255});
    at(14, 14, {110,20,30,128});

    // Same shader words, new UV data at the same host address.
    bytes = std::bit_cast<Bytes>(Records{-1,1,0,0, 1,1,0,1, -1,-1,1,0});
    if (int rc = render(2)) return rc;
    at(10, 1, {10,20,110,128});
    at(1, 10, {10,120,30,128});
    const auto swapped = out;
    // A changed parameter export restores the original UV order.
    vertex[8] = 0x00000304;
    if (int rc = render(3)) return rc;
    check(out == control, "ignored parameter routing");
    vertex[8] = 0x00000403;
    if (int rc = render(3)) return rc;
    check(out == swapped, "lost owned vertex code");

    auto reject = [&](std::span<const Word> program, std::span<const uint8_t> data,
                      std::string_view stage) {
        try {
            renderer.draw(pixel, texture, target, state, out, program, data);
        } catch (const Error& e) {
            check(e.stage && e.stage == stage && out == swapped &&
                  renderer.translations() == 3 && renderer.pipelines() == 3,
                  "invalid vertex request changed output or cache");
            return;
        }
        throw std::runtime_error("accepted invalid vertex request");
    };
    reject({}, bytes, "resource");
    reject(vertex, {}, "resource");
    reject(vertex, std::span(bytes).first(47), "resource");
    reject(vertex, std::array<uint8_t, 49>{}, "resource");
    reject(std::span(vertex).first(9), bytes, "vertex");

    // Revisit the control. It has no implicit binding to the last buffer.
    if (int rc = renderer.draw(pixel, texture, target, state, out)) return rc;
    check(out == control && renderer.translations() == 3 && renderer.pipelines() == 3,
          "guest program contaminated the control");
    return 0;
}

struct InterpolatedVertex {
    std::array<float, 4> position;
    std::array<float, 2> uv;
    Pixel rgba;
};
static_assert(sizeof(InterpolatedVertex) == 28);

// The 16x16 target and the 2x2 nearest-filtered texture are shared with
// interpolated(). Each texel has a distinct RGB value and the same alpha.
// Keep vertex RGB white to isolate UV routing. Vary only vertex alpha so
// a correct texture lookup cannot hide an affine color interpolation.
static int perspective(std::span<const Word> code, const ImageView& texture,
                       const ImageView& target, const RasterState& state) {
    check(texture.width == 2 && texture.height == 2 &&
          target.width == 16 && target.height == 16 && state.vertex_count == 3,
          "perspective oracle requires a 2x2 texture and 16x16 triangle");
    using Weights = std::array<float, 3>;
    constexpr Weights affine{1, 1, 1};
    auto triangle = [](Weights w) {
        // Scale XY with W to leave all three projected corners unchanged.
        return std::array{
            InterpolatedVertex{{-w[0],  w[0], 0, w[0]}, {0,0}, {255,255,255,255}},
            InterpolatedVertex{{ w[1],  w[1], 0, w[1]}, {1,0}, {255,255,255,  0}},
            InterpolatedVertex{{-w[2], -w[2], 0, w[2]}, {0,1}, {255,255,255,  0}}
        };
    };

    // Binary16 truncation via the spacing of the binade, independently
    // of the emitted bit operations. Alpha is positive inside the triangle.
    auto alpha_byte = [](double alpha) {
        const int shift = 10 - std::ilogb(alpha);
        const double truncated = std::ldexp(std::floor(std::ldexp(alpha, shift)), -shift);
        return static_cast<uint8_t>(std::lround(truncated * 255));
    };
    auto expected = [&](Word x, Word y, Weights w) {
        // Screen barycentrics at the pixel center, divided by clip W.
        const double right = (x + 0.5) / target.width;
        const double bottom = (y + 0.5) / target.height;
        const double a = (1 - right - bottom) / w[0];
        const double b = right / w[1];
        const double c = bottom / w[2];
        const double denominator = a + b + c;
        const double u = b / denominator, v = c / denominator;
        check(u != 0.5 && v != 0.5, "ambiguous nearest texel in perspective fixture");
        const size_t offset = (v > 0.5 ? texture.row_bytes : 0) + (u > 0.5 ? 4 : 0);
        const auto texel = texture.bytes.subspan(offset, 4);
        const double alpha = (texel[3] / 255.0) * (a / denominator);
        return Pixel{texel[0], texel[1], texel[2], alpha_byte(alpha)};
    };

    PixelRenderer renderer;
    std::vector<uint8_t> out;
    auto draw = [&](Weights w) {
        const auto data = std::bit_cast<std::array<uint8_t, 84>>(triangle(w));
        if (int rc = renderer.draw_interpolated(code, texture, target, state, out, data))
            return rc;
        check(renderer.translations() == 1 && renderer.pipelines() == 1,
              "clip W rebuilt the interpolation pipeline");
        check(out.size() == target.bytes.size(), "wrong perspective readback extent");
        unsigned changed_uv = 0, changed_alpha = 0;
        for (Word y = 0; y < target.height; ++y) {
            const auto row = y * target.row_bytes;
            for (Word x = 0; x < target.width; ++x) {
                const auto offset = row + 4 * x;
                const auto actual = out.begin() + offset;
                // The diagonal is the excluded bottom-right edge. All
                // covered pixels have alpha <= 128, the prior target 255.
                if (x + y + 1 >= target.width) {
                    check(std::equal(actual, actual + 4, target.bytes.begin() + offset),
                          "clip W expanded triangle coverage");
                    continue;
                }
                check(actual[3] != 255, "clip W shrank triangle coverage");
                const auto pixel = expected(x, y, w);
                const auto linear = expected(x, y, affine);
                changed_uv += !std::equal(pixel.begin(), pixel.begin() + 3, linear.begin());
                changed_alpha += pixel[3] != linear[3];
                check(std::equal(pixel.begin(), pixel.begin() + 3, actual),
                      "perspective UV selected the wrong texel");
                check(actual[3] == pixel[3], "incorrect perspective vertex alpha");
            }
            const auto end = row + target.width * 4;
            check(std::equal(out.begin() + end, out.begin() + row + target.row_bytes,
                             target.bytes.begin() + end), "perspective draw changed padding");
        }
        if (w != affine) {
            check(changed_uv != 0, "UV oracle cannot distinguish affine interpolation");
            check(changed_alpha != 0, "color oracle cannot distinguish affine interpolation");
        }
        return 0;
    };

    // Exchange the right and bottom W values to probe both UV axes.
    // Restore uniform W after drawing with the same cached pipeline.
    if (int rc = draw(affine)) return rc;
    if (int rc = draw({1, 2, 4})) return rc;
    if (int rc = draw({1, 4, 2})) return rc;
    return draw(affine);
}

static int interpolated(std::span<const Word> control, const ImageView& texture,
                        const ImageView& target, RasterState state) {
    // gfx1030 tests/gpu/interpolation.s, including the two RTZ packs.
    Word code[]{
        0xbfa00001, 0xbefc030c, 0xbeea047e, 0xbefe0a7e,
        0xc8200400, 0xc8240500, 0xc8300200, 0xc8280000, 0xc8250501, 0xc8210401,
        0xf0800f08, 0x00400408,
        0xc82c0100, 0xc8000300, 0xc8290001, 0xc8310201, 0xc82d0101, 0xc8010301,
        0xbf8c3f70, 0x1008090a, 0x100a1705, 0x100c1906, 0x100e0f00,
        0x5e120f06, 0x5e100b04, 0xbefe046a, 0xf8001c0f, 0x00000908, 0xbf810000
    };
    if (int rc = perspective(code, texture, target, state)) return rc;
    using Record = InterpolatedVertex;
    constexpr Pixel magenta{255,0,255,255};
    const Record tl{{-2, 2,0,2}, {0,0}, magenta}, tr{{2, 2,0,2}, {1,0}, magenta};
    const Record bl{{-2,-2,0,2}, {0,1}, magenta}, br{{2,-2,0,2}, {1,1}, magenta};
    std::array records{tl, tr, bl, tr, br, bl};
    PixelRenderer renderer;
    std::vector<uint8_t> out;
    auto render = [&](unsigned variants) {
        auto data = std::bit_cast<std::array<uint8_t, 168>>(records);
        if (int rc = renderer.draw_interpolated(code, texture, target, state, out,
                                                std::span(data).first(state.vertex_count * 28)))
            return rc;
        check(renderer.translations() == variants && renderer.pipelines() == variants,
              "incorrect interpolation cache key");
        return 0;
    };
    auto at = [&](Word x, Word y, Pixel color) {
        check(out.size() == target.bytes.size() &&
              std::equal(color.begin(), color.end(), out.begin() + y * target.row_bytes + 4 * x),
              "incorrect interpolated color");
    };
    if (int rc = render(1)) return rc;
    at(1, 1, {220,0,60,128});
    at(1, 10, {20,0,220,128});
    at(14, 14, {20,40,60,255}); // outside the first triangle
    // Change only the vertex colors. At pixel center (1.5,1.5), the
    // top-left weight is 13/16. The other two corners supply no red.
    records[1].rgba = records[2].rgba = {0,0,255,255};
    if (int rc = render(1)) return rc;
    at(1, 1, {179,0,60,128});
    state.vertex_count = 6;
    for (auto& record : records) record.rgba = {128,255,0,128};
    if (int rc = render(1)) return rc;
    at(1, 1, {110,40,0,64});
    at(10, 1, {10,240,0,64});
    at(14, 14, {127,254,0,64});
    code[24] = 0x5e100905; // pack v5,v4 into v8
    if (int rc = render(2)) return rc;
    at(1, 1, {40,110,0,64});
    at(10, 1, {240,10,0,64});
    code[24] = 0x5e100b04;
    if (int rc = render(2)) return rc;
    at(1, 1, {110,40,0,64});

    // Cache both modes before attempting to use either program with the
    // other mode. Both would otherwise have an empty guest vertex key.
    state.vertex_count = 3;
    if (int rc = renderer.draw(control, texture, target, state, out)) return rc;
    const auto before = out;
    auto reject = [&](auto draw) {
        try {
            draw();
        } catch (const Error&) {
            check(renderer.translations() == 3 && renderer.pipelines() == 3 && out == before,
                  "failed interpolation changed cache or output");
            return;
        }
        throw std::runtime_error("invalid interpolation accepted");
    };
    auto data = std::bit_cast<std::array<uint8_t, 168>>(records);
    auto invalid = [&](std::span<const Word> shader, size_t size) {
        reject([&] {
            renderer.draw_interpolated(shader, texture, target, state, out, std::span(data).first(size));
        });
    };
    reject([&] { renderer.draw(code, texture, target, state, out); });
    reject([&] {
        auto streamed = state;
        streamed.vertex_count = 24;
        std::array<uint8_t, 24 * 28> full{};
        renderer.draw_interpolated(code, texture, target, streamed, out, full);
    });
    invalid(control, 84);
    for (auto size : {0, 83, 85, 168}) invalid(code, size);
    invalid(std::span(code).first(28), 84);
    code[1] = 0xbefc030d; // m0 from s13
    invalid(code, 84);
    code[1] = 0xbefc030c;
    code[11] = 0x00440408; // image s[16:23]
    invalid(code, 84);
    code[11] = 0x00800408; // sampler s[16:19]
    invalid(code, 84);
    return 0;
}

static int masked(const ImageView& target, RasterState state) {
    // tests/gpu/masked.s assembled by llvm-mc-19 for GFX10.3 wave64.
    constexpr std::array<Word, 43> cyan_key{
        0xbfa00002, 0xbefc030c, 0xbe90047e, 0xbefe0a7e,
        0xc8200400, 0xc8240500, 0xc8210401, 0xc8250501,
        0xf0800f08, 0x00400408, 0xbf8c3f70, 0x7c0408f9,
        0x06869280, 0x7c040cf2, 0x7c040af9, 0x068694f2,
        0x87ea126a, 0x87ea6a14, 0x8a906a10, 0xbf840013,
        0xbefe0a10, 0xc8280000, 0xc82c0100, 0xc8300200,
        0xc8340300, 0xc8290001, 0xc82d0101, 0xc8310201,
        0xc8350301, 0x10081504, 0x100a1705, 0x100c1906,
        0x100e1b07, 0x5e100b04, 0x5e120f06, 0xbefe0410,
        0xf8001c0f, 0x00000908, 0xbf810000, 0xbefe0480,
        0xf8001c00, 0x00000000, 0xbf810000
    };
    auto code = cyan_key;
    state.vertex_count = 6;
    struct Vertex {
        std::array<float, 4> clip;
        std::array<float, 2> uv;
        Pixel color;
    };
    constexpr Pixel white{255,255,255,255};
    const Vertex tl{{-1,1,0,1}, {0,0}, white}, tr{{1,1,0,1}, {1,0}, white};
    const Vertex bl{{-1,-1,0,1}, {0,1}, white}, br{{1,-1,0,1}, {1,1}, white};
    std::array vertices{tl, tr, bl, tr, br, bl};
    auto packed = [&] { return std::bit_cast<std::array<uint8_t, 168>>(vertices); };

    constexpr Pixel cyan{0,255,255,255}, transparent{0,255,255,0}, near{1,255,255,255};
    std::array texels{cyan, white, near, transparent};
    auto pixels = std::bit_cast<std::array<uint8_t, 16>>(texels);
    ImageView texture{0x1000, 2, 2, 8, pixels};
    PixelRenderer renderer;
    std::vector<uint8_t> out;
    auto render = [&](unsigned variants, std::array<Pixel, 4> colors) {
        if (int rc = renderer.draw_interpolated(code, texture, target, state, out, packed()))
            return rc;
        check(renderer.translations() == variants && renderer.pipelines() == variants,
              "incorrect masked shader cache hit or miss");
        // Compare every covered and discarded pixel plus the row padding.
        auto expected = std::vector<uint8_t>(target.bytes.begin(), target.bytes.end());
        for (Word y = 0; y < target.height; ++y)
            for (Word x = 0; x < target.width; ++x) {
                const auto index = (y >= target.height/2) * 2 + (x >= target.width/2);
                std::ranges::copy(colors[index], expected.begin() + target.row_bytes*y + 4*x);
            }
        check(out == expected, "incorrect masked renderer output");
        return 0;
    };
    constexpr Pixel prior{20,40,60,255};
    if (int rc = render(1, {prior, white, near, prior})) return rc;
    // Exchange two texels at the same address, then change only vertex data.
    std::swap(texels[0], texels[1]);
    pixels = std::bit_cast<decltype(pixels)>(texels);
    if (int rc = render(1, {white, prior, near, prior})) return rc;
    // A white sample now produces cyan after modulation and must survive.
    for (auto& v : vertices) v.color = cyan;
    if (int rc = render(1, {cyan, prior, cyan, prior})) return rc;
    code[12] = 0x068692f2; // compare red against one, making white the key
    if (int rc = render(2, {prior, cyan, cyan, transparent})) return rc;
    code = cyan_key;
    if (int rc = render(2, {cyan, prior, cyan, prior})) return rc;

    const auto before = out;
    auto reject = [&](std::span<const Word> program, std::string_view reason) {
        try {
            renderer.draw_interpolated(program, texture, target, state, out, packed());
        } catch (const Error& e) {
            check(e.stage && std::string_view(e.stage) == "fragment" && e.reason == reason,
                  "incorrect masked fragment diagnostic");
            check(renderer.translations() == 2 && renderer.pipelines() == 2 && out == before,
                  "invalid mask changed cache or output");
            return;
        }
        throw std::runtime_error("accepted invalid masked fragment");
    };
    reject(std::span(code).first(39), "truncated_shader"); // missing empty-wave path
    auto bad = [&](size_t index, Word word, std::string_view reason) {
        auto invalid = code;
        invalid[index] = word;
        reject(invalid, reason);
    };
    bad(19, 0xbf840012, "invalid_mask_branch");
    bad(40, 0xf8001c0f, "invalid_empty_export");
    bad(13, 0x7c040cf0, "invalid_mask_constant");
    bad(1, 0xbefc030d, "unsupported_interpolation_bindings");
    bad(9, 0x00480408, "unsupported_interpolation_bindings");
    bad(9, 0x01000408, "unsupported_interpolation_bindings");
    return render(2, {cyan, prior, cyan, prior});
}

static int blend_modes(std::span<const Word> code, const ImageView& src, ImageView dst,
                       RasterState state) {
    // At these pixels the source has RGBA 110,20,30,128. Alternate target
    // alpha on either side of 128 to distinguish MAX, ADD and replacement.
    std::vector<uint8_t> prior(dst.bytes.begin(), dst.bytes.end()), out;
    for (unsigned y = 0; y < dst.height; ++y)
        for (unsigned x = 0; x < dst.width; ++x)
            prior[y*dst.row_bytes + 4*x + 3] = x % 2 ? 64 : 192;
    dst.bytes = prior;
    state.scissor_width = state.scissor_height = 5;

    PixelRenderer renderer;
    auto draw = [&](BlendMode blend, unsigned pipelines, Pixel even, Pixel odd) {
        state.blend = blend;
        if (int rc = renderer.draw(code, src, dst, state, out)) return rc;
        auto expected = prior;
        for (unsigned y = 0; y < state.scissor_height; ++y)
            for (unsigned x = 0; x < state.scissor_width; ++x)
                std::ranges::copy(x % 2 ? odd : even, expected.begin() + dst.row_bytes*y + 4*x);
        check(out == expected, "blend mode changed RGB, alpha or untouched bytes");
        check(renderer.translations() == 1 && renderer.pipelines() == pipelines,
              "blend pipeline cache mismatch");
        return 0;
    };
    using enum BlendMode;
    if (int rc = draw(max_alpha, 1, {65,30,45,192}, {65,30,45,128})) return rc;
    if (int rc = draw(source_over, 2, {65,30,45,224}, {65,30,45,160})) return rc;
    if (int rc = draw(disabled, 3, {110,20,30,128}, {110,20,30,128})) return rc;
    if (int rc = draw(max_alpha, 3, {65,30,45,192}, {65,30,45,128})) return rc;
    if (int rc = draw(source_over, 3, {65,30,45,224}, {65,30,45,160})) return rc;

    const auto before = out;
    state.blend = static_cast<BlendMode>(blend_mode_count);
    try {
        renderer.draw(code, src, dst, state, out);
        throw std::runtime_error("accepted invalid pipeline index");
    } catch (const Error& e) {
        check(std::string_view(e.reason) == "unsupported_blend" && out == before &&
              renderer.pipelines() == 3, "invalid blend changed cache or published pixels");
    }
    return 0;
}

int main() try {
    PixelRenderer renderer;
    Word code[]{0xf0800f08, 0x00400200, 0xbf8c3f70,
                0x100404f0, 0x100606f0, 0x100808f0,
                0xf800180f, 0x05040302, 0xbf810000};
    constexpr Word pitch = 256;
    std::vector<uint8_t> pixels(pitch * 2, 0xcd), prior(pitch * 16, 0xa5), out;
    auto set = [](auto& bytes, Word i, Pixel pixel) {
        std::ranges::copy(pixel, bytes.begin() + i);
    };
    set(pixels, 0, {220,40,60,128});
    set(pixels, 4, {20,240,60,128});
    set(pixels, pitch, {20,40,220,128});
    set(pixels, pitch + 4, {254,254,254,128});
    constexpr Pixel clear{20,40,60,255};
    for (Word y = 0; y < 16; ++y)
        for (Word x = 0; x < 16; ++x) set(prior, pitch * y + x * 4, clear);
    ImageView src{0x1000, 2, 2, pitch, pixels}, dst{0x2000, 16, 16, pitch, prior};
    RasterState raster{0,0,16,16, 0,0,16,16, BlendMode::disabled};
    auto at = [&](Word x, Word y, Pixel expected) {
        check(out.size() == prior.size() &&
              std::equal(expected.begin(), expected.end(), out.begin() + pitch * y + x * 4),
              "unexpected target pixel");
    };
    auto draw = [&](unsigned translated, unsigned pipelines) {
        const int rc = renderer.draw(code, src, dst, raster, out);
        if (rc) return rc;
        check(renderer.translations() == translated && renderer.pipelines() == pipelines,
              "unexpected cache miss or reuse");
        check(out.size() == prior.size(), "wrong readback size");
        for (Word y = 0; y < 16; ++y)
            check(std::equal(prior.begin() + pitch*y + 64, prior.begin() + pitch*(y+1),
                             out.begin() + pitch*y + 64), "changed row padding");
        return 0;
    };
    if (int rc = draw(1, 1)) return rc;
    at(1, 1, {110,20,30,128});
    at(10, 1, {10,120,30,128});
    at(1, 10, {10,20,110,128});
    at(15, 15, clear);
    if (int rc = guest_triangle(code, src, dst, raster, out)) return rc;
    if (int rc = interpolated(code, src, dst, raster)) return rc;
    if (int rc = masked(dst, raster)) return rc;
    if (int rc = blend_modes(code, src, dst, raster)) return rc;
    raster.blend = BlendMode::source_over;
    if (int rc = draw(1, 2)) return rc;
    at(1, 1, {65,30,45,255});
    raster = {2,2,8,8, 3,2,2,2, BlendMode::disabled};
    set(pixels, 0, {100,40,60,128});
    src.address = 0x4000;
    if (int rc = draw(1, 2)) return rc;
    at(2, 2, clear);
    at(3, 2, {50,20,30,128});
    at(5, 2, clear);
    raster = {4,4,8,8, 0,0,16,16, BlendMode::disabled};
    code[3] = 0x100404f2; // red * 1.0
    if (int rc = draw(2, 3)) return rc;
    at(3, 2, clear);
    at(5, 5, {100,20,30,128});
    at(9, 4, {20,120,30,128});

    const auto before = out;
    auto reject = [&] {
        try {
            renderer.draw(code, src, dst, raster, out);
        } catch (const Error&) {
            check(out == before && renderer.pipelines() == 3, "published failed draw");
            return;
        }
        throw std::runtime_error("accepted invalid draw");
    };
    src.row_bytes = 4;
    reject();
    src.row_bytes = pitch;
    raster.scissor_width = 17;
    reject();
    raster.scissor_width = 16;
    code[1] = 0x00600200;
    reject();

    // Fill and wrap the four-library cache, then rebuild a shader whose
    // original code storage has been overwritten repeatedly.
    code[1] = 0x00400200;
    code[4] = 0x100606f2;
    if (int rc = draw(3, 4)) return rc;
    code[5] = 0x100808f2;
    if (int rc = draw(4, 5)) return rc;
    at(5, 5, {100,40,60,128});
    code[3] = 0x100404f0;
    if (int rc = draw(5, 6)) return rc;
    code[4] = 0x100606f0;
    code[5] = 0x100808f0;
    if (int rc = draw(6, 7)) return rc;
    at(5, 5, {50,20,30,128});
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
