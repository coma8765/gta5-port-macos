#include "pixel_renderer.hpp"

#include <algorithm>
#include <bit>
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
    RasterState raster{0,0,16,16, 0,0,16,16, false};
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
    raster.source_over = true;
    if (int rc = draw(1, 2)) return rc;
    at(1, 1, {65,30,45,255});
    raster = {2,2,8,8, 3,2,2,2, false};
    set(pixels, 0, {100,40,60,128});
    src.address = 0x4000;
    if (int rc = draw(1, 2)) return rc;
    at(2, 2, clear);
    at(3, 2, {50,20,30,128});
    at(5, 2, clear);
    raster = {4,4,8,8, 0,0,16,16, false};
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
