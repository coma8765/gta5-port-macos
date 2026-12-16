#pragma once
#include "observed_fixture.hpp"

#include <algorithm>
#include <stdexcept>

namespace streamed_viewports {
using namespace ps5::gpu;
using Words = std::vector<Word>;
constexpr Word width = 1280, height = 720;
constexpr Address stream = 0x2000000;

inline Resource& resource(SubmissionCapture& capture, Address address) {
    auto it = std::ranges::find(capture.resources, address, &Resource::address);
    if (it == capture.resources.end()) throw std::runtime_error("missing generated resource");
    return *it;
}

inline Resource bytes(Address address, const Words& data) {
    Resource result{address, std::vector<uint8_t>(data.size() * sizeof(Word))};
    std::memcpy(result.bytes.data(), data.data(), result.bytes.size());
    return result;
}

inline void table(SubmissionCapture& c, Word packet, Word address, const Words& pairs) {
    c.resources.push_back(bytes(address, pairs));
    auto& words = c.commands.words;
    words.insert(words.end(), {packet, address, 0, 0x80000000, Word(pairs.size()/2)});
}

// Each acquire uses a fresh label in this DCB's aligned NOP payload.
inline void acquire(SubmissionCapture& c) {
    auto& words = c.commands.words;
    const auto at = c.commands.address + words.size() * sizeof(Word);
    const Address label = (at + 16 + 11) & ~Address{7};
    const Word lo = Word(label), hi = Word(label >> 32);
    words.insert(words.end(), {
        0xc0004600, 0x410, 0xc0004600, 46, 0xc0081000, 0,0,0,0,0,0,0,0,0,
        0xc0033700, 0x100200, lo, hi, 0,
        0xc0064900, 0x52d, 0x20010000, lo, hi, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000 | hi, lo,
        0xc0053c00, 0x13, lo, hi, 1, 0xffffffff, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x80000000, ((lo & 255) + 287) / 256, 0,
        Word(label >> 8), Word(label >> 40), 0x19, 0x9000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x320});
}

inline Word fp(float value) { return std::bit_cast<Word>(value); }

inline void quad(Words& data, Word left, Word top, Word w, Word h, Word rgba) {
    auto point = [&](Word x, Word y) {
        data.insert(data.end(), {fp(x), fp(y), fp(x), fp(y), rgba, 0, 0, 0});
    };
    point(left, top);
    point(left+w, top);
    point(left, top+h);
    point(left+w, top);
    point(left+w, top+h);
    point(left, top+h);
}

inline void viewport(SubmissionCapture& c, Word address, Word left, Word top) {
    table(c, 0xc0039f00, address, {
        0x10f, fp(160), 0x110, fp(left+160), 0x111, fp(-90), 0x112, fp(top+90),
        0x113, fp(1), 0x114, 0, 0x94, (top << 16) | left,
        0x95, ((top+180) << 16) | (left+320)});
}

inline SubmissionCapture fixture(bool warm = false) {
    auto c = observed_fixture();
    auto& words = c.commands.words;
    // Keep the first two draws and the final masked program bindings.
    // Sample white so each vertex RGBA remains observable after modulation.
    constexpr size_t first = 8, last = first + 3*28;
    if (words.at(first+19) != 0xff0000ff || words.at(last+19) != 0xffff0000 ||
        words.at(last+23) != 0xc0031500 || words.at(words.size()-3) != 0xc0012d00)
        throw std::runtime_error("unexpected generated draw layout");
    std::fill_n(words.begin()+first+19, 4, 0xffffffff);
    // Resize the blue final clear to ten by six 128x128 padded tiles.
    words[last+17] = words[last+24] = 10 * 6 * 65536 / 16;
    words.resize(words.size()-3);
    table(c, 0xc0039f00, 0x40000, {0x3b0, ((width-1) << 14) | (height-1)});

    // Reserve the original 12@24 slice for two markers. The remaining
    // capacity before the outer loop is deliberately absent from PS5S.
    Words markers;
    quad(markers, 0, 0, 8, 8, 0xff00ff00);
    quad(markers, 312, 172, 8, 8, 0xff0000ff);
    auto& prefix = resource(c, stream).bytes;
    if (prefix.size() != 36*32) throw std::runtime_error("unexpected stream prefix");
    std::memcpy(prefix.data()+24*32, markers.data(), markers.size()*sizeof(Word));

    for (Word tile = 0; tile < 11; ++tile) {
        const Word base = 1104 + 144*tile;
        Words records;
        // Eight columns by three rows. Every group of six records has
        // a different color so the final triangle pair is visible too.
        for (Word cell = 0; cell < 24; ++cell) {
            const Word rgba = (warm ? 0xffc00000 : 0xff400000) |
                              ((32+cell) << 8) | (16+tile);
            quad(records, 40*(cell%8), 60*(cell/8), 40, 60, rgba);
        }
        c.resources.push_back(bytes(stream + base*32, records));
        if (tile) acquire(c);
        const Word address = 0x41000 + tile*0x1000;
        viewport(c, address, 320*(tile%4), 180*(tile/4));
        table(c, 0xc0036400, address+0x100, {0x24a, base});
        words.insert(words.end(), {0xc0012d00, 144, 2});
    }

    // The loop restores the original viewport. A generated follow-up
    // draw makes that state observable without adding a twelfth slice.
    acquire(c);
    viewport(c, 0x4c000, 0, 0);
    table(c, 0xc0036400, 0x4c100, {0x24a, 24});
    words.insert(words.end(), {0xc0012d00, 12, 2});
    return c;
}

constexpr Address restored = stream + 36*32;

inline SubmissionCapture restored_fixture(bool warm = false) {
    auto c = fixture(warm);
    // 79 columns by two rows. Each half of a quad has its own triangle
    // number in RG, so even skipping the last three records is visible.
    constexpr Word other = 0x3000000;
    c.resources.push_back(bytes(0x18000, {other, 0x200000, 76800, 0x4dfac,
                                         other+16, 0x200000, 76800, 0x38fac}));
    for (Word band = 0; band < 2; ++band) {
        Words records;
        for (Word cell = 0; cell < 158; ++cell) {
            const Word color = (warm ? 0xffd00000 : 0xff500000) + 2*cell;
            quad(records, 4*(cell%79), 12+16*band+8*(cell/79), 4, 8, color);
            for (Word i = 3; i < 6; ++i)
                records[(6*cell+i)*8+4] = color+1;
        }
        c.resources.push_back(bytes(band ? other+36*32 : restored, records));
        acquire(c);
        if (band) table(c, 0xc0036300, 0x4d200, {0x94, 0x18000});
        else table(c, 0xc0036400, 0x4d100, {0x24a, 36});
        c.commands.words.insert(c.commands.words.end(), {0xc0012d00, 948, 2});
    }
    return c;
}
}
