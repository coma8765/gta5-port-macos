#include "services/fused_header.hpp"

#include <iostream>
#include <string_view>

namespace fused_fixture {
using Image = std::vector<uint8_t>;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void put(Image& image, size_t pos, auto value) {
    check(pos <= image.size() && sizeof(value) <= image.size()-pos, "bad fixture write");
    std::memcpy(image.data()+pos, &value, sizeof(value));
}

template<class T>
T get(const Image& image, size_t pos) {
    check(pos <= image.size() && sizeof(T) <= image.size()-pos, "bad output offset");
    T value;
    std::memcpy(&value, image.data()+pos, sizeof(value));
    return value;
}

Image half(bool front, uint64_t base, uint64_t code, uint32_t bytes) {
    Image image(304);
    put(image, 0, 0x34333231u);
    put(image, 4, 0x18u);
    put(image, 16, code);
    put(image, 32, base+96);
    put(image, 40, base+160);
    put(image, 64, uint32_t(image.size()));
    put(image, 68, bytes);
    put(image, 76, front ? 7u : 9u);
    put(image, 84, uint16_t(front ? 27 : 8));
    put(image, 88, uint16_t(48));
    put(image, 164, front ? 0x11u : 0x22u);
    put(image, 172, 1u << 22);
    auto sh = [&](uint32_t offset, uint32_t value) {
        const size_t pos = 96 + 8*image[92]++;
        put(image, pos, offset);
        put(image, pos+4, value);
    };
    if (front) {
        image[90] = 4;
        sh(0x8a, 7);
        sh(0x8b, 8);
        sh(0xb2, 123);
        put(image, 48, base+224);
        put(image, 80, 2u);
        put(image, 224, 0x12345678u);
        put(image, 228, 0x87654321u);
    } else {
        image[90] = 6;
        sh(0x88, uint32_t(code >> 8));
        sh(0x89, 0xabcdee00u | uint32_t(code >> 40));
        sh(0x8a, 0x1000003);
        sh(0x8b, 0x8002);
        sh(0xc8, 0);
        sh(0xc9, 0xbeef0000);
        sh(0xb3, 456);
        put(image, 24, base+152);
        image[91] = 1;
        put(image, 152, 0x29bu);
        put(image, 156, 0xcafeu);
        put(image, 48, base+216);
        put(image, 80, 1u);
        put(image, 216, 0xbad0u);
        put(image, 56, base+220);
        put(image, 86, uint16_t(1));
        put(image, 220, 0x13579bdfu);
        put(image, 8, base+232);
        put(image, 232, base+288);
        put(image, 272, uint16_t(12));
        put(image, 274, uint16_t(4));
        put(image, 276, uint16_t(2));
        put(image, 288, uint16_t(3));
        put(image, 290, uint16_t(5));
        for (size_t i = 0; i < 4; ++i) {
            put(image, 240+i*8, base+292+i*2);
            put(image, 278+i*2, uint16_t(1));
            put(image, 292+i*2, uint16_t(0x8000 | i));
        }
    }
    return image;
}

constexpr uint64_t front = 0x100000, back = 0x200000, header = 0x300000;
constexpr uint64_t code = (1ull << 40) - 256; // GS and ES have different HI bytes.

Image build(const Image& a, const Image& b, uint64_t h = header, uint64_t c = code,
            uint32_t total = 532, size_t offset = 512) {
    return ps5::services::fused_geometry_header(a, front, b, back, h, c, total, offset);
}

void rejects(auto&& operation) {
    try { operation(); }
    catch (const std::runtime_error& e) {
        if (std::string_view(e.what()) == "invalid_fused_header") return;
        throw;
    }
    throw std::runtime_error("accepted malformed half");
}

void test() {
    auto a = half(true, front, 0x100000000, 768);
    auto b = half(false, back, 0x123400000000, 20);
    const auto result = build(a, b);
    auto ptr = [&](size_t at) { return get<uint64_t>(result, at); };
    auto word = [&](size_t at) { return get<uint32_t>(result, at); };
    check(result.size() == 292 && word(64) == result.size() && word(68) == 532 &&
          ptr(16) == code && result[90] == 2 && result[91] == 1 && result[92] == 7 &&
          word(76) == 9 && get<uint16_t>(result, 84) == 27, "fused prefix");
    check(ptr(32) == header+96 && word(96) == 0x88 && word(100) == 1 && word(108) == 0xabcdee01 &&
          word(128) == 0xc8 && word(132) == UINT32_MAX && word(140) == 0xbeef0000,
          "relocated GS and ES entries");
    check(word(116) == 0x1000007 && word(124) == 0x8008 && word(144) == 0xb3 && word(148) == 456,
          "merged resources and back registers");
    check(ptr(24) == header+152 && word(156) == 0xcafe && ptr(40) == header+160 &&
          word(164) == 0x22 && ptr(48) == header+208 && word(80) == 2 &&
          word(208) == 0x12345678 && word(212) == 0x87654321 &&
          ptr(56) == header+216 && word(216) == 0x13579bdf, "context, specials and semantics");
    check(ptr(8) == header+224 && ptr(224) == header+280 && word(264) == 0x4000c &&
          word(280) == 0x50003, "user data and direct array");
    for (size_t i = 0; i < 4; ++i)
        check(ptr(232+i*8) == header+284+i*2 && get<uint16_t>(result, 284+i*2) == 0x8000+i,
              "relocated sharp array");
    auto constants = a;
    put(constants, 72, 2u);
    auto offset_entry = b;
    put(offset_entry, 132, 1u);
    const auto extended = build(constants, offset_entry, header, code, 576);
    check(get<uint32_t>(extended, 132) == 0 && get<uint32_t>(extended, 140) == 0xbeef0001 &&
          get<uint32_t>(extended, 68) == 576, "relative ES offset and padded constants");
    auto minimal = b;
    put(minimal, 8, uint64_t{});
    put(minimal, 24, uint64_t{});
    minimal[91] = 0;
    const auto compact = build(a, minimal);
    check(!get<uint64_t>(compact, 8) && !get<uint64_t>(compact, 24) && compact.size() == 216,
          "empty CX and user data");

    auto bad = [&](size_t pos, auto value) {
        auto copy = b;
        put(copy, pos, value);
        rejects([&]{ build(a, copy); });
    };
    bad(90, uint8_t(7));
    bad(172, 0u);
    bad(88, uint16_t(12));
    bad(32, back-8);
    bad(56, back+300+4);
    bad(232, back+302);
    bad(240, back+288);
    bad(278, uint16_t(0xffff));
    bad(104, 0x99u);
    bad(100, 1u);
    bad(112, 0x99u);
    bad(144, 0xc8u);
    bad(132, 2u);
    auto truncated = a;
    truncated.resize(95);
    rejects([&]{ build(truncated, b); });
    put(a, 80, UINT32_MAX);
    rejects([&]{ build(a, b); });
    rejects([&]{ build(constants, b); });
    rejects([&]{ build(constants, b, code+512, code, 576); });
    rejects([&]{ build(constants, b, (1ull<<48)-128, code, 576); });
    rejects([&]{ build(constants, b, header, (1ull<<48)-512, 576); });
    rejects([&]{ build(constants, b, header, code, 572, 508); });
}
}

int main() try {
    fused_fixture::test();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
