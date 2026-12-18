#pragma once
#include "alpha_fixture.hpp"
#include "color_fixture.hpp"
#include "filter_fixture.hpp"
#include "procedural_fixture.hpp"
#include "streamed_viewports.hpp"

namespace mixed_sequence {
using namespace ps5::gpu;
using streamed_viewports::Words;
using streamed_viewports::acquire;
using streamed_viewports::bytes;
using streamed_viewports::fp;
using streamed_viewports::resource;
using streamed_viewports::table;

constexpr Address image(Word index) { return 0x200000000 + index * 0x100000; }
constexpr Address modulation = 0x300040000, masked = 0x300060000;
constexpr Address composite = 0x300080000, horizontal = 0x3000a0000;
constexpr Address vertical = 0x3000c0000, procedural = 0x3000e0000;
constexpr Address color_shader = 0x300100000;
constexpr Word white = 4, third = 5, output = 6, layer = 11, combined = 12, scratch = 13, grid = 14;

inline void program(SubmissionCapture& c, Address pc, std::span<const Word> shader) {
    // Relocate the generated pixel registration to a fresh page pair.
    auto header = resource(c, modulation + 65536);
    header.address = pc + 65536;
    const Word size = (shader.size_bytes()+15) & ~15u;
    auto put = [&](size_t at, auto value) {
        if (at+sizeof(value) > header.bytes.size()) throw std::runtime_error("short pixel header");
        std::memcpy(header.bytes.data()+at, &value, sizeof(value));
    };
    put(8, header.address+96);
    put(16, pc);
    put(32, header.address+152);
    put(68, size);
    put(156, Word(pc >> 8));
    put(164, Word(pc >> 40));
    c.resources.push_back(std::move(header));
    Words code(shader.begin(), shader.end());
    code.resize(size/4, 0xcdcdcdcd);
    c.resources.push_back(bytes(pc, code));
}

inline void clear(SubmissionCapture& c, Word slot, Word pixel) {
    const auto at = image(slot);
    constexpr Address kernel = 0x300000000;
    const Word tiles = slot == grid ? 10*6 : 3*2;
    const Word records = tiles * 65536 / 16;
    auto& w = c.commands.words;
    w.insert(w.end(), {
        0xc0037600, 0x207, 64, 1, 1,
        0xc0027600, 0x20c, Word(kernel >> 8), Word(kernel >> 40),
        0xc0027600, 0x212, 0x402c0041, 0x90,
        0xc0087600, 0x240, Word(at), Word(at >> 32) | 0x100000, records, 0x4bfac,
        pixel, pixel, pixel, pixel, 0xc0031500, records, 1, 1, 0x61});
}

inline void draw(SubmissionCapture& c, Word ordinal, Address entry, Word source, Word target,
                 Word count = 6, Word first = 0, bool fragment_user_count = false) {
    acquire(c);
    const Word base = 0x40000 + 0x1000 * ordinal;
    constexpr Address vertex = 0x300020000;
    const bool additive = entry == procedural || entry == color_shader;
    const Word views = entry == color_shader ? 0x18000 : count == 6 ? 0x10000 : 0x11000;
    Words sh{0xc8, Word(vertex >> 8), 0xc9, Word(vertex >> 40),
             8, Word(entry >> 8), 9, Word(entry >> 40),
             0x8c, 0x13000, 0x8d, 0x100000, 0x8e, 1, 0x8f, 0x4dfac,
             0x90, 0x14000, 0x91, 0x100000, 0x92, 1, 0x93, 0x4dfac,
             0x94, views, 0x95, 0, 0x96, 0x12000, 0x97, 0};
    auto bind = [&](Word reg, std::initializer_list<Word> values) {
        for (Word value : values) sh.insert(sh.end(), {reg++, value});
    };
    auto texture = [&](Word reg, Word slot) {
        const auto address = image(slot);
        bind(reg, {Word(address >> 8), Word(address >> 40) | 0xc3800000,
                   (179 << 14) | (319 >> 2), 0x91b00fac, 0, 0x700000, 0, 0});
    };
    texture(0xc, source);
    if (entry == composite) {
        texture(0x14, 2);
        texture(0x1c, third);
    }
    bind(entry == composite ? 0x24 : 0x14, {0x92,0xfff000,0x05000000,0});
    if (entry != masked && entry != composite)
        bind(0x18, {0x15000,0x100000,91,0x4dfac});
    if (entry == modulation || additive)
        bind(0x1c, {entry == modulation ? 0x16000u : 0x17000u,0x100000,1,0x4dfac});
    if (fragment_user_count) bind(0x0b, {20u << 1});
    table(c, 0xc0036300, base, sh);

    const auto address = image(target);
    const Word dimensions = target == grid ? (1279 << 14) | 719 : (319 << 14) | 179;
    table(c, 0xc0039f00, base+0x400, {
        0x318, Word(address >> 8), 0x390, Word(address >> 40), 0x3b0, dimensions,
        0x31b, 0, 0x31c, 0x8028, 0x31d, 0, 0x31e, 0x48, 0x3b8, 0x4dc6c000,
        0x80, 0, 0x8e, entry == composite ? 14u : 15u, 0x8f, 15,
        0x1e0, additive ? 0x61010104u : 0x21010101u,
        0x191, entry == masked ? 0u : 1u, 0x192, 1, 0x1b6, entry == masked ? 2u : 1u});
    const Word tile = target == grid ? ordinal-7 : 0;
    streamed_viewports::viewport(c, base+0x600, (tile%4)*320, (tile/4)*180);
    table(c, 0xc0036400, base+0x800, {0x242, 4, 0x24a, first});
    auto& w = c.commands.words;
    w.insert(w.end(), {0xc0012d00, count, 2});
}

// Return a self-contained prefix ending immediately at the requested draw.
// Every stream slice and shader is generated, with no captured guest data.
inline SubmissionCapture fixture(bool alternate = false, size_t draws = 18, bool sampled_release = false,
                                 bool fragment_user_count = false) {
    if (draws == 0 || draws > 19) throw std::invalid_argument("bad mixed draw count");
    auto c = observed_fixture();
    c.commands.words.resize(8); // reset and flip request
    std::erase_if(c.resources, [](const Resource& r) {
        return r.address >= 0x30000 && r.address < 0x39000;
    });
    program(c, composite, batch_shaders::alpha_composite);
    program(c, horizontal, batch_shaders::horizontal_filter);
    program(c, vertical, batch_shaders::vertical_filter);
    program(c, procedural, procedural_fixture);
    c.resources.push_back(bytes(0x15584, {fp(1)}));
    c.resources.push_back(bytes(0x17000, {fp(2), fp(4)}));
    // C drops green and supplies alpha. D drops red as well.
    auto& records = resource(c, streamed_viewports::stream).bytes;
    if (records.size() != 36*32) throw std::runtime_error("unexpected stream prefix");
    for (size_t n = 0; n < 36; ++n) {
        const Word color = n < 24 ? (alternate ? 0xb0ff00ff : 0xa0ff00ff) : 0xffffff00;
        std::memcpy(records.data()+32*n+16, &color, 4);
    }

    clear(c, 0, 0xff101010);
    for (Word slot = 1; slot <= 10; ++slot) {
        Word color = 0;
        if (slot == white) color = 0xffffffff;
        if (slot == third) color = alternate ? 0xd0000000 : 0xe0000000;
        if (slot == output) color = 0x001e140a;
        clear(c, slot, color);
    }
    clear(c, 0, alternate ? 0xffff6080 : 0xff8040ff);
    if (sampled_release) {
        const auto source = image(0);
        c.commands.words.insert(c.commands.words.end(), {0xc0064900, 0x52d, 0x20000000,
            static_cast<Word>(source), static_cast<Word>(source >> 32), 1, 0, 0});
    }
    draw(c, 1, modulation, 0, 1, 6, 0, fragment_user_count);
    if (draws == 1) return c;
    draw(c, 2, masked, 1, 2, 24);
    if (draws == 2) return c;
    draw(c, 3, masked, 2, 3, 12, 24);
    if (draws == 3) return c;

    acquire(c);
    clear(c, layer, alternate ? 0x64000000 : 0x60000000);
    clear(c, combined, alternate ? 48 : 32);
    draw(c, 4, composite, layer, combined);
    if (draws == 4) return c;
    acquire(c);
    clear(c, scratch, 0);
    draw(c, 5, horizontal, combined, scratch);
    if (draws == 5) return c;
    draw(c, 6, vertical, scratch, combined);
    if (draws == 6) return c;

    acquire(c);
    clear(c, scratch, 0xff202020);
    clear(c, grid, 0xffff0000);
    for (Word i = 0; i < 11; ++i) {
        Words slice;
        for (Word j = 0; j < 24; ++j) {
            const Word rgba = (alternate ? 0xffc00000 : 0xff400000) |
                              ((32+j) << 8) | (16+i);
            streamed_viewports::quad(slice, 40*(j%8), 60*(j/8), 40, 60, rgba);
        }
        const Word first = 1104 + 144*i;
        c.resources.push_back(bytes(streamed_viewports::stream + 32*first, slice));
        draw(c, 7+i, masked, white, grid, 144, first);
        if (draws == 7+i) return c;
    }
    acquire(c);
    clear(c, 0, alternate ? 0xc85a1905 : 0x0a463c32);
    draw(c, 18, procedural, 0, output);
    if (draws == 18) return c;

    // A dedicated quad keeps the earlier UVs and every prefix unchanged.
    // Sample one fixed coordinate (1/4,1/4) across the additive pass.
    program(c, color_shader, color_fixture);
    c.resources.push_back(bytes(0x154e0, {fp(alternate ? 0.5f : 0.125f), fp(0.25f),
                                        fp(alternate ? 0.125f : 0.5f), fp(1)}));
    c.resources.push_back(bytes(0x18000, {0x1100000,0x200000,6,0x4dfac,
                                         0x1100010,0x200000,6,0x38fac}));
    Words quad;
    streamed_viewports::quad(quad,0,0,320,180,0xffffffff);
    for (size_t i = 0; i < quad.size(); i += 8) {
        quad[i+2] = fp(80);
        quad[i+3] = fp(45);
    }
    c.resources.push_back(bytes(0x1100000,quad));
    draw(c, 19, color_shader, layer, output);
    return c;
}

// Keep fixture(...,19) ending exactly at the draw. Continuous replay
// additionally executes a full, independent compute overwrite. The grid
// at slot 14 occupies 60 tiles (3.75 MiB) across four 1 MiB address slots.
constexpr Word trailing = grid + 4;
inline SubmissionCapture color_frame(bool alternate) {
    auto c = fixture(alternate,19);
    acquire(c);
    clear(c, trailing, 0);
    return c;
}
}
