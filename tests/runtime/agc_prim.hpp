#pragma once
#include "runtime/agc_prim.hpp"

inline void test_agc_prim() {
    using namespace ps5;
    constexpr uint64_t gs = 0x100020000ull, cx = 0x30004, uc = 0x40004;
    auto engine = cpu::unicorn();
    for (auto address : {gs, cx - 4, uc - 4}) engine->map(address, 16384, 6);
    auto put = [&](uint64_t address, auto value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto get = [&]<size_t N>(uint64_t address, std::array<uint32_t, N> words) {
        std::array<uint8_t, sizeof(words)> bytes{};
        engine->read(address, bytes);
        return std::bit_cast<decltype(words)>(bytes);
    };
    const cpu::Registers args{.rdi = cx, .rsi = uc, .rcx = gs, .r8 = 4};
    put(gs, 0x34333231u);
    put(gs + 4, 0x18u);
    put(gs + 40, gs + 328);
    put(gs + 64, 376u);
    put(gs + 88, uint16_t{48});
    put(gs + 90, uint8_t{2});
    std::array<uint32_t, 12> specials{0x25b, 0x100, 0x2d5, 0x2412010, 0, 0, 0, 0,
                                     0x2ce, 7, 0x25c, 9};
    using Context = std::array<uint32_t, 6>;
    using Primitive = std::array<uint32_t, 8>;
    auto exercise = [&](uint32_t output) {
        put(gs + 328, specials);
        put(cx - 4, Context{8, 0, 0, 0, 0, 9});
        put(uc - 4, Primitive{6, 0, 0, 0, 0, 0, 0, 7});
        if (runtime::agc_prim(*engine, args) ||
            get(cx - 4, Context{}) != Context{8, 0x2d5, specials[3], 0x29b, output, 9} ||
            get(uc - 4, Primitive{}) != Primitive{6, 0x25b, 0x100, specials[10], 9, 0x242, 4, 7})
            throw std::runtime_error("incorrect AGC primitive output");
    };
    auto reject = [&](cpu::Registers input) {
        const auto before = get(cx - 4, Context{});
        const auto other = get(uc - 4, Primitive{});
        try {
            runtime::agc_prim(*engine, input);
        } catch (const std::runtime_error&) {
            if (before != get(cx - 4, Context{}) || other != get(uc - 4, Primitive{}))
                throw std::runtime_error("partial AGC primitive output");
            return;
        }
        throw std::runtime_error("invalid AGC primitive accepted");
    };
    exercise(2); // No GS bit. The output type follows the triangle list.
    specials[3] |= 0x20;
    put(gs + 328, specials);
    reject(args); // The GS bit requires the output register.
    specials[8] = 0x29b;
    specials[10] = 0x262;
    exercise(7);
    reject({.rdi = cx, .rsi = uc, .rdx = gs, .rcx = gs, .r8 = 4});
    reject({.rdi = cx, .rsi = uc, .rcx = gs, .r8 = 7});
    reject({.rdi = cx, .rsi = cx + 12, .rcx = gs, .r8 = 4});
    put(gs + 90, uint8_t{1});
    reject(args);
    put(gs + 90, uint8_t{2});
    put(gs + 88, uint16_t{47});
    reject(args);
    put(gs + 88, uint16_t{52});
    reject(args); // Declared specials extend past the header.
    put(gs + 88, uint16_t{48});
    put(cx, 0xfeedfaceu);
    engine->protect_data(uc - 4, 16384, 4);
    reject(args);
}
