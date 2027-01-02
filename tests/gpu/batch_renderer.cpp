#include "batch_renderer.hpp"
#include "batch_shaders.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
using namespace batch_shaders;
using Pixel = std::array<uint8_t, 4>;
constexpr Word width = 64, height = 8, pitch = width*4;
constexpr Address clear_address = 0x30000;
constexpr Pixel cyan{0,255,255,255}, red{200,60,100,128}, prior{40,20,60,100};

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

SubmissionCapture clear_program() {
    constexpr Word pc = 0x10000;
    SubmissionCapture capture{Origin::generated, 1, 1, 0x4000};
    capture.commands = {0x50000, {0xc0001200, 0, 0xc004105c, 1, 0, 1, 0, 0}};
    Resource header{0x20000, std::vector<uint8_t>(304)};
    auto put = [&](size_t offset, auto v) {
        std::memcpy(header.bytes.data() + offset, &v, sizeof(v));
    };
    put(0, 0x34333231u);
    put(4, 0x18u);
    put(8, header.address + 96);
    put(16, Address(pc));
    put(32, header.address + 152);
    put(64, 304u);
    put(68, 240u);
    header.bytes[92] = 2;
    put(152, std::array<Word,4>{0x20c, pc >> 8, 0x20d, 0});
    Resource kernel{pc, std::vector<uint8_t>(240)};
    std::memcpy(kernel.bytes.data(), fill, sizeof(fill));
    capture.resources = {header, kernel};
    return capture;
}

auto rectangle(Pixel color) {
    struct Record {
        float x, y, u, v;
        Pixel color;
    };
    const Record tl{0,0,0,0,color}, tr{width,0,width,0,color};
    const Record bl{0,height,0,height,color}, br{width,height,width,height,color};
    return std::bit_cast<std::array<uint8_t, 120>>(std::array{tl,tr,bl,tr,br,bl});
}

// Three passes load and store one target. The last rectangle overwrites
// only the right end of each line. A stale topology changes covered pixels.
int topology_changes() {
    BatchRenderer renderer;
    std::vector<uint8_t> source(pitch*height, 255), target(pitch*height, 0), out;
    const BatchImage images[]{{1,width,height,pitch,source}, {2,width,height,pitch,target}};
    constexpr Pixel yellow{255,255,0,255}, magenta{255,0,255,255};
    const auto left = rectangle(cyan), right = rectangle(yellow);
    auto lines = rectangle(magenta);
    // Each independent pair runs through pixel centers on a different row.
    constexpr Word rows[]{1, 3, 6};
    for (unsigned i = 0; i < 6; ++i) {
        float xy[]{i % 2 ? float(width) : 0.f, rows[i/2] + 0.5f};
        std::memcpy(lines.data() + i * PrimitiveProgram::record_bytes, xy, sizeof(xy));
    }
    // After the first draw only UC topology and one CX scissor corner
    // change. The remaining registers must survive both transitions.
    auto fp = [](float f) { return std::bit_cast<Word>(f); };
    const Word tables[]{
        0x10f, fp(32), 0x110, fp(32), 0x111, fp(-4), 0x112, fp(4),
        0x113, fp(1), 0x114, 0, 0x1e0, 0, 0x94, 0x80000000, 0x95, 0x80010,
        0x242, 4, 0x95, 0x80040, 0x242, 2, 0x94, 0x80000030
    };
    const Snapshot memory[]{{0x1000, {reinterpret_cast<const uint8_t*>(tables), sizeof(tables)}}};
    const Word commands[]{
        0xc0039f00, 0x1000, 0, 0x80000000, 9, 0xc0036400, 0x1048, 0, 0x80000000, 1,
        0xc0012d00, 6, 2,
        0xc0039f00, 0x1050, 0, 0x80000000, 1, 0xc0036400, 0x1058, 0, 0x80000000, 1,
        0xc0012d00, 6, 2,
        0xc0039f00, 0x1060, 0, 0x80000000, 1, 0xc0036400, 0x1048, 0, 0x80000000, 1,
        0xc0012d00, 6, 2
    };
    const auto events = CommandReducer{}.reduce_ordered({commands, memory}, 0x2000);
    auto draw = [&](size_t i, std::span<const uint8_t> data) {
        auto raster = resolve_raster(std::get<CommandEvent>(events.at(i)), width, height);
        return BatchDraw{1,2,vertex,mask,data,raster,PrimitiveRoute::interpolated,
                         {width,height},{width,height}};
    };
    BatchDraw draws[]{draw(0,left), draw(1,lines), draw(2,right)};
    // Read each prefix independently, then repeat the full batch warm.
    for (size_t count : {1, 2, 3, 3}) {
        if (int rc = renderer.run(images, std::span(draws).first(count), 2, out)) return rc;
        check(out.size() == pitch*height, "invalid topology readback");
        for (Word y = 0; y < height; ++y) {
            const bool covered = y == 1 || y == 3 || y == 6;
            for (Word x = 0; x < width; ++x) {
                const Pixel expected = count == 3 && x >= 48 ? yellow :
                                       count >= 2 && covered ? magenta : x < 16 ? cyan : Pixel{};
                check(std::equal(expected.begin(), expected.end(), out.begin() + pitch*y + 4*x),
                      "wrong triangle/line/triangle coverage");
            }
        }
        check(renderer.translations() == 1 && renderer.pipelines() == 1 && renderer.allocations() == 2,
              "topology change rebuilt resources");
    }
    // Disable red on the line pass only. The final rectangle must restore
    // all channels even though its program is identical to the line pass.
    draws[1].write_mask = 14;
    if (int rc = renderer.run(images, draws, 2, out)) return rc;
    for (Word x = 0; x < width; ++x) {
        const Pixel expected = x >= 48 ? yellow : Pixel{0,0,255,255};
        check(std::equal(expected.begin(), expected.end(), out.begin() + pitch + 4*x),
              "wrong masked line coverage");
    }
    const auto before = out;
    draws[1].raster.vertex_count = 3;
    try {
        renderer.run(images, draws, 2, out);
    } catch (const Error& e) {
        check(e.offset == 1 && std::string_view(e.reason) == "unsupported_draw" && before == out,
              "incomplete line changed output or lost draw index");
        return 0;
    }
    throw std::runtime_error("accepted partial line");
}

// The source encodes each texel's XY, so early clamping in either axis
// cannot hide behind a uniform edge color or a repeated pattern.
int modulation_clamp() {
    BatchRenderer renderer;
    std::vector<uint8_t> source, target(pitch * height, 0xff), out;
    for (Word y = 0; y < height; ++y)
        for (Word x = 0; x < width; ++x)
            source.insert(source.end(), {uint8_t(x), uint8_t(y), uint8_t(x + 64), uint8_t(y + 64)});
    const BatchImage images[]{{1,width,height,pitch,source}, {2,width,height,pitch,target}};
    const RasterState full{0,0,width,height, 0,0,width,height, BlendMode::disabled, 6};
    auto vertices = rectangle({255,255,255,255});
    constexpr float frequency = std::numbers::pi_v<float> / 8;
    BatchDraw draw{1,2,vertex,modulation,vertices,full,PrimitiveRoute::modulation_param1,
                   {width,height},{width,height},{0.125f,frequency,0}};
    auto run = [&] { return renderer.run(images, std::span(&draw, 1), 2, out); };
    auto coordinates = [&](float u, float v) {
        const float uv[]{u * width, v * height};
        for (size_t i = 0; i < vertices.size(); i += PrimitiveProgram::record_bytes)
            std::memcpy(vertices.data() + i + 8, uv, sizeof(uv));
    };
    auto pixel = [&](Word x, Word y, Word column, Word row) {
        auto expected = source.begin() + pitch * row + 4 * column;
        check(out.size() == target.size() &&
              std::equal(expected, expected + 4, out.begin() + pitch * y + 4 * x),
              "incorrect modulation clamp or phase");
    };
    auto sample = [&](float u, float v, Word column, Word row) {
        coordinates(u, v);
        if (int rc = run()) return rc;
        for (Word y = 0; y < height; ++y)
            for (Word x = 0; x < width; ++x)
                pixel(x, y, column, row);
        return 0;
    };

    // A = 1/8 gives an eight-column peak displacement. At V = -12
    // and +12 the angles are -3pi/2 and +3pi/2. Only the final texture
    // lookup clamps V, after the wave shifts U in opposite directions.
    constexpr float middle = 32.5f / width;
    if (int rc = sample(middle, -12, 40, 0)) return rc;
    if (int rc = sample(middle, 12, 24, 7)) return rc;
    if (int rc = sample(-16, 16, 0, 7)) return rc;
    if (int rc = sample(16, -16, 63, 0)) return rc;
    // In range, 32.5 + 8*sin(9*pi/128) lies in column 34.
    if (int rc = sample(middle, 0.5625f, 34, 4)) return rc;

    // Frequency alone exceeds the angle budget, but the active vertices
    // only reach 500 radians. 32.5 + 8*sin(500) lies in column 28.
    draw.modulation = {0.125f, 2000, 0};
    if (int rc = sample(middle, 0.25f, 28, 2)) return rc;
    if (int rc = sample(middle, -0.25f, 36, 0)) return rc;
    if (int rc = sample(middle, 0, 32, 0)) return rc;

    // The top edge has V=1/8 and the bottom edge V=1/4. All row
    // centers stay in texture row one, with distinct wave displacements.
    coordinates(middle, 0.125f);
    const float bottom = 0.25f * height;
    for (unsigned index : {2u, 4u, 5u})
        std::memcpy(vertices.data() + index * PrimitiveProgram::record_bytes + 12,
                    &bottom, sizeof(bottom));
    if (int rc = run()) return rc;
    for (Word y = 0; y < height; ++y) {
        const auto v = (1 + (y + 0.5) / height) / 8;
        const auto column = Word(32.5 + 8 * std::sin(2000 * v));
        for (Word x = 0; x < width; ++x) pixel(x, y, column, 1);
    }

    // Interpolate across both U edges. Clamping the vertex values first
    // would stretch the middle third to the full width of the target.
    vertices = rectangle({255,255,255,255});
    for (size_t i = 0; i < vertices.size(); i += PrimitiveProgram::record_bytes) {
        float u;
        std::memcpy(&u, vertices.data() + i + 8, sizeof(u));
        u = 3 * u - width;
        std::memcpy(vertices.data() + i + 8, &u, sizeof(u));
    }
    draw.modulation[1] = 0;
    if (int rc = run()) return rc;
    for (Word y = 0; y < height; ++y)
        for (Word x = 0; x < width; ++x)
            pixel(x, y, std::clamp(3*int(x) + 1 - int(width), 0, int(width)-1), y);

    const auto before = out;
    auto reject_current = [&](std::string_view reason) {
        try {
            run();
        } catch (const Error& e) {
            check(e.reason == reason && out == before, "wrong rejection or partial output");
            return;
        }
        throw std::runtime_error("accepted unsafe modulation input");
    };
    auto reject = [&](float u, float v, std::array<float, 3> parameters, std::string_view reason) {
        coordinates(u, v);
        draw.modulation = parameters;
        reject_current(reason);
    };
    using F = std::numeric_limits<float>;
    reject(-16.01f, 0, {1,1,0}, "invalid_modulation_uv");
    reject(0, 16.01f, {1,1,0}, "invalid_modulation_uv");
    reject(F::infinity(), 1, {1,1,0}, "invalid_primitive_vertex");
    reject(0, F::quiet_NaN(), {1,1,0}, "invalid_primitive_vertex");
    reject(-16, 1, {F::min(),1,0}, "invalid_modulation_parameters");
    reject(0, -12, {1,150,0}, "invalid_modulation_parameters");
    reject(1, 12, {1,100,500}, "invalid_modulation_parameters");
    reject(1, 16, {1,F::max(),0}, "invalid_modulation_parameters");
    reject(1, 0, {1,F::infinity(),0}, "invalid_modulation_parameters");
    reject(1, 0, {1,F::quiet_NaN(),0}, "invalid_modulation_parameters");
    reject(1, 0, {1,0,F::infinity()}, "invalid_modulation_parameters");
    reject(1, 1, {1,1,F::quiet_NaN()}, "invalid_modulation_parameters");
    // The final vertex alone exceeds the angle budget. A negative
    // frequency and negative V still contribute their full magnitude.
    coordinates(middle, 0.25f);
    const float extreme = -0.875f * height;
    std::memcpy(vertices.data() + 5 * PrimitiveProgram::record_bytes + 12,
                &extreme, sizeof(extreme));
    draw.modulation = {0.125f, -2000, 0};
    reject_current("invalid_modulation_parameters");
    // PARAM0 comes from color.xy. The UV field cannot narrow that range.
    draw.route = PrimitiveRoute::modulation_param0;
    reject(middle, 0, {0.125f,2000,0}, "invalid_modulation_parameters");
    check(renderer.translations() == 1 && renderer.pipelines() == 1, "UVs changed the pipeline key");
    return 0;
}

// The default overwrite includes padding beyond the visible image.
// Draw markers separate groups of dispatches to the same destinations.
constexpr Word a = clear_address, b = a + 0x1000, c = b + 0x1000, unrelated = c + 0x1000;
struct Schedule {
    SubmissionCapture capture = clear_program();

    void write(Word address, Pixel color, bool uniform = true, Word records = 256) {
        const auto value = std::bit_cast<Word>(color);
        auto& words = capture.commands.words;
        words.insert(words.end(), {
            0xc0037600, 0x207, 64, 1, 1, 0xc0027600, 0x20c, 0x100, 0,
            0xc0027600, 0x212, 0x402c0041, 0x90,
            0xc0087600, 0x240, address, 0x100000, records, 0x4bfac,
            value, value, value, uniform ? value : ~value,
            0xc0031500, records, 1, 1, 0x61});
    }
    void draw() {
        auto& words = capture.commands.words;
        words.insert(words.end(), {0xc0012d00, 6, 2});
    }
    FillBatch batch() const { return FillBatch(capture, FillScope::all); }
};

FillBatch clear(Pixel color, bool uniform = true) {
    Schedule s;
    s.write(clear_address, color, uniform);
    s.draw();
    return FillBatch(s.capture);
}

int interleaved() {
    BatchRenderer renderer;
    const std::array images{
        BatchImage{1,width,height,pitch,{},a},
        BatchImage{2,width,height,pitch,{},b},
        BatchImage{3,width,height,pitch,{},c}};
    const auto vertices = rectangle({255,255,255,255});
    auto copy = [&](Address source, Address target, Word left, Word columns) {
        RasterState region{0,0,width,height, left,0,columns,height, BlendMode::disabled, 6};
        return BatchDraw{source,target,vertex,modulation,vertices,region,
                         PrimitiveRoute::modulation_param1,{width,height},{width,height},{0.125f,0,0}};
    };
    const std::array draws{copy(1,2,8,32), copy(2,3,0,48), copy(1,3,48,8)};
    std::vector<uint8_t> out;
    uint64_t retained = 0;
    for (bool warm : {false,true}) {
        const Pixel old_a = warm ? cyan : red;
        const Pixel new_a = warm ? red : cyan;
        const Pixel base = warm ? Pixel{3,4,5,6} : prior;
        const Pixel tail = warm ? Pixel{11,13,17,19} : Pixel{23,29,31,37};
        Schedule s;
        s.write(a, old_a);
        s.write(b, base);
        s.write(c, tail);
        s.draw();
        s.write(a, new_a);
        s.write(unrelated, prior, false); // not a texture, still executed
        s.draw();
        s.draw();
        const auto fills = s.batch();
        if (int rc = renderer.run(images, draws, 3, out, &fills)) return rc;
        check(out.size() == pitch * height, "wrong interleaved extent");
        for (Word y = 0; y < height; ++y)
            for (Word x = 0; x < width; ++x) {
                // B must retain both A's original patch and its own borders.
                // C must also see A's new contents and retain its own tail.
                const auto expected = x < 8 ? base : x < 40 ? old_a :
                                      x < 48 ? base : x < 56 ? new_a : tail;
                check(std::equal(expected.begin(), expected.end(), out.begin() + pitch*y + x*4),
                      "incorrect clear or lost render target contents");
            }
        const auto stats = renderer.stats();
        if (!warm) retained = stats.retained_bytes;
        check(stats.retained_bytes == retained && retained && stats.textures == 3 && stats.buffers == 4 &&
              stats.translations == 1 && stats.compute_pipelines == 1 && stats.render_pipelines == 1 &&
              stats.texture_hits == (warm ? 3 : 0) && stats.buffer_hits == (warm ? 4 : 0) &&
              stats.render_hits == (warm ? 5 : 2) && stats.compute_hits == (warm ? 9 : 4),
              "interleaved cache accounting");
    }

    Schedule end;
    end.write(a, red);
    end.write(b, prior);
    end.draw();
    end.write(c, prior); // first used by the second draw
    end.draw();
    end.draw();
    end.write(c, red, false); // fully overwritten before the blit
    end.write(c, cyan);
    const auto trailing = end.batch();
    if (int rc = renderer.run(images, draws, 3, out, &trailing)) return rc;
    check(out.size() == pitch * height, "wrong trailing extent");
    for (size_t pos = 0; pos < out.size(); pos += 4)
        check(std::equal(cyan.begin(), cyan.end(), out.begin() + pos), "missed trailing clear");

    const auto before = out;
    const auto stats = renderer.stats();
    auto reject = [&](const Schedule& s, std::string_view reason, auto input) {
        const auto fills = s.batch();
        try {
            renderer.run(input, draws, 3, out, &fills);
        } catch (const Error& e) {
            check(e.reason == reason && out == before, "wrong interleaved rejection or partial output");
            const auto after = renderer.stats();
            check(after.texture_hits == stats.texture_hits && after.compute_hits == stats.compute_hits,
                  "invalid schedule reached Metal preparation");
            return;
        }
        throw std::runtime_error("accepted invalid interleaved schedule");
    };
    auto alias = images;
    alias[2].fill = b;
    reject(end, "duplicate_batch_fill", alias);
    for (auto deferred : {a,b}) {
        Schedule s;
        s.write(deferred == a ? b : a, prior);
        s.write(c, cyan);
        s.draw();
        s.write(deferred, red);
        reject(s, "uninitialized_batch_image", images);
    }
    auto bad_pitch = images;
    bad_pitch[2].row_bytes += 4;
    reject(end, "invalid_batch_fill", bad_pitch);
    auto missing = images;
    missing[2].fill = unrelated;
    reject(end, "missing_batch_clear", missing);
    auto nonuniform = end;
    nonuniform.write(c, red, false);
    reject(nonuniform, "invalid_batch_clear", images);
    Schedule hidden;
    hidden.write(a, red, false);
    hidden.write(b, prior);
    hidden.write(c, cyan);
    hidden.draw();
    hidden.write(a, prior); // a valid last clear must not hide the invalid first one
    reject(hidden, "invalid_batch_clear", images);
    Schedule short_clear;
    short_clear.write(a, red);
    short_clear.write(b, prior);
    short_clear.draw();
    short_clear.write(c, cyan, true, 64);
    reject(short_clear, "invalid_batch_clear", images);
    end.draw();
    end.write(unrelated, red);
    reject(end, "invalid_batch_fill_order", images);
    return 0;
}
}

int main() try {
    if (int rc = topology_changes()) return rc;
    if (int rc = modulation_clamp()) return rc;
    if (int rc = interleaved()) return rc;
    BatchRenderer renderer;
    auto fills = clear(prior);
    auto vertices = rectangle({255,255,255,255});
    const RasterState full{0,0,width,height, 0,0,width,height, BlendMode::disabled, 6};
    std::vector<uint8_t> src((pitch+16)*height, 0xfe), middle(pitch*height, 0x77), out;
    for (Word y = 0; y < height; ++y)
        for (Word x = 0; x < width; ++x)
            std::ranges::copy(x < width/2 ? cyan : red, src.begin() + (pitch+16)*y + x*4);
    BatchImage images[]{{1,width,height,pitch+16,src}, {2,width,height,pitch,middle},
                        {3,width,height,pitch,{},clear_address}};
    BatchDraw draws[]{
        {1,2,vertex,modulation,vertices,full,PrimitiveRoute::modulation_param1,
         {width,height},{width,height},{0.125f,0,0}},
        {2,3,vertex,mask,vertices,full,PrimitiveRoute::interpolated,{width,height},{width,height}}
    };
    auto& first = draws[0];
    auto& last = draws[1];
    last.raster.blend = BlendMode::max_alpha;
    auto render = [&](unsigned programs, unsigned pipelines) {
        if (int rc = renderer.run(images, draws, 3, out, &fills)) return rc;
        check(renderer.translations() == programs && renderer.pipelines() == pipelines &&
              renderer.allocations() == 3, "unexpected batch cache miss or hit");
        check(out.size() == pitch*height, "invalid readback extent");
        return 0;
    };
    auto split = [&](Word boundary, Pixel left, Pixel right) {
        for (Word y = 0; y < height; ++y)
            for (Word x = 0; x < width; ++x) {
                const auto& color = x < boundary ? left : right;
                check(std::equal(color.begin(), color.end(), out.begin() + pitch*y + 4*x),
                      "incorrect batch result");
            }
    };
    constexpr Pixel blended{120,40,80,128};
    if (int rc = render(2,2)) return rc;
    split(32, prior, blended);
    const auto cold = renderer.completion_us();
    first.modulation[2] = std::numbers::pi_v<float>/2;
    if (int rc = render(2,2)) return rc;
    split(24, prior, blended);
    std::cout << "cold_us=" << cold << " warm_us=" << renderer.completion_us() << '\n';

    // Two independent passes write disjoint regions of the same cleared
    // target. The third samples it into a different texture. Neither the
    // second load nor the transition to shader read may lose earlier writes.
    auto patch = first;
    patch.target = 3;
    patch.modulation[2] = 0;
    patch.raster.scissor_width = 12;
    patch.raster.scissor_height = 4;
    auto copy = patch;
    copy.source = 3;
    copy.target = 2;
    copy.raster = full;
    std::array passes{patch, patch, copy};
    for (Word shift : {0u, 6u}) {
        // Move both rectangles and change the clear on the warm run.
        // Pixels vacated by either pass must show the new clear.
        const Pixel background = shift ? Pixel{11,22,33,44} : prior;
        const auto initial = clear(background);
        passes[0].raster.left = 4 + shift;
        passes[0].raster.top = 1;
        passes[1].raster.left = 46 - shift;
        passes[1].raster.top = 3;
        if (int rc = renderer.run(images, passes, 2, out, &initial)) return rc;
        check(renderer.translations() == 2 && renderer.pipelines() == 2 &&
              renderer.allocations() == 3, "scissor change rebuilt batch resources");
        check(out.size() == pitch*height, "invalid sampled target extent");
        for (Word y = 0; y < height; ++y)
            for (Word x = 0; x < width; ++x) {
                const bool left = x >= 4 + shift && x < 16 + shift && y >= 1 && y < 5;
                const bool right = x >= 46 - shift && x < 58 - shift && y >= 3 && y < 7;
                const auto expected = left ? cyan : right ? red : background;
                check(std::equal(expected.begin(), expected.end(), out.begin() + pitch*y + 4*x),
                      "lost prior pass or untouched clear during target transition");
            }
    }

    first.modulation[2] = -std::numbers::pi_v<float>/2;
    last.raster.blend = BlendMode::source_over;
    if (int rc = render(2,3)) return rc;
    split(40, prior, {120,40,80,178});
    first.route = PrimitiveRoute::modulation_param0;
    last.raster.blend = BlendMode::disabled;
    if (int rc = render(3,5)) return rc;
    split(0, prior, red);
    // Reuse the original route, replace the fill and mask only part of
    // the target. Previously rendered contents must never leak across runs.
    first.route = PrimitiveRoute::modulation_param1;
    last.raster.scissor_width = 32;
    first.modulation[2] = std::numbers::pi_v<float>/2;
    fills = clear({5,6,7,8});
    if (int rc = render(3,5)) return rc;
    for (Word x : {0u, 24u, 32u, 63u}) {
        const auto expected = x == 24 ? red : Pixel{5,6,7,8};
        check(std::equal(expected.begin(), expected.end(), out.begin() + 4*x), "stale fill");
    }

    // Change only the active range. No guest vertex offset is applied
    // to the packed records a second time, even on a cached pipeline.
    std::array<uint8_t, 480> stream{};
    for (unsigned i = 0; i < 4; ++i)
        std::ranges::copy(vertices, stream.begin() + i*vertices.size());
    const auto six = out;
    last.raster.vertex_count = 24;
    last.vertices = stream;
    if (int rc = render(3,5)) return rc;
    check(out == six, "changed streamed output");
    last.raster.first_vertex = 24;
    last.raster.vertex_count = 12;
    last.vertices = std::span(stream).last(240);
    if (int rc = render(3,5)) return rc;
    check(out == six, "changed tail output");

    const auto before = out;
    auto reject = [&](auto change) {
        auto input = std::to_array(images);
        auto work = std::to_array(draws);
        auto initial = fills;
        change(input, work, initial);
        try {
            renderer.run(input, work, 3, out, &initial);
        } catch (const Error&) {
            check(out == before && renderer.translations() == 3 && renderer.pipelines() == 5,
                  "invalid batch changed output or cache");
            return;
        }
        throw std::runtime_error("accepted invalid batch");
    };
    reject([](auto& i, auto&, auto&) { i[1].id = 1; });
    reject([](auto& i, auto&, auto&) { i[0].bytes = i[0].bytes.first(100); });
    reject([](auto& i, auto&, auto&) { i[2].fill += 16; });
    reject([](auto& i, auto&, auto&) { i[2].height = 32; });
    reject([](auto&, auto&, auto& f) { f = clear(prior, false); });
    reject([](auto&, auto& d, auto&) { d[1].source = d[1].target; });
    reject([](auto&, auto& d, auto&) { d[1].fragment = modulation; });
    reject([](auto&, auto& d, auto&) { d[0].fragment = mask; });
    reject([](auto&, auto& d, auto&) { d[1].vertex = d[1].vertex.first(112); });
    reject([](auto&, auto& d, auto&) { d[1].vertices = d[1].vertices.first(119); });
    reject([](auto&, auto& d, auto&) { d[0].modulation[0] = 0; });
    reject([](auto&, auto& d, auto&) { d[0].modulation[1] = std::numeric_limits<float>::infinity(); });
    reject([](auto&, auto& d, auto&) { d[1].texture_dimensions[0] = 0; });
    reject([](auto&, auto& d, auto&) { d[1].viewport[0] = 0; });
    // A different RGB compare requires a new translation, even with the
    // same route and bindings. Revisit the original after mutating the
    // host words in place. This time initialize every texture from rows.
    auto changed = std::to_array(mask);
    changed[12] = 0x068692f2;
    last.fragment = changed;
    last.raster = full;
    last.vertices = vertices;
    images[2] = {3,width,height,pitch,middle};
    if (int rc = renderer.run(images, draws, 3, out)) return rc;
    split(24, cyan, red);
    check(renderer.translations() == 4 && renderer.pipelines() == 6, "mask shader key");
    changed[12] = mask[12];
    if (int rc = renderer.run(images, draws, 3, out)) return rc;
    split(24, {119,119,119,119}, red);
    check(renderer.translations() == 4 && renderer.pipelines() == 6, "lost cached mask");
} catch (const Error& e) {
    std::cerr << e.reason << " at offset " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
