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
    // Publish two distinct shaders of each type to one slot.
    constexpr auto slot = gs + 0x2000, code = gs + 0x10000;
    engine->map(code, 16384, 6);
    services::Shader shaders;
    auto create = [&](uint64_t header, uint8_t type) {
        put(header, 0x34333231u);
        put(header + 4, 0x18u);
        put(header + 8, uint64_t{88}); // user data at +96
        put(header + 24, uint64_t{128}); // CX at +152
        put(header + 32, uint64_t{128}); // SH at +160
        put(header + 64, 376u);
        put(header + 68, 800u);
        put(header + 90, type);
        put(header + 91, uint8_t{1});
        put(header + 92, uint8_t{2});
        put(header + 160, type == 2 ? 0xc8u : 8u);
        put(header + 168, type == 2 ? 0xc9u : 9u);
        shaders.create(engine->memory(), slot, header, code, [&](uint64_t base, size_t size) {
            return (base == header && size <= 376) || (base == code && size == 800);
        });
    };
    runtime::ShaderBind bind{2};
    auto select = [&](bool first) { return bind.select(engine->memory(), shaders, slot, first); };
    auto reject_slot = [&](bool first) {
        try { select(first); } catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted wrong shader in register bind");
    };
    create(gs + 0x400, 1);
    reject_slot(true);
    create(gs + 0x800, 2);
    reject_slot(false);
    if (select(true) != gs + 0x800) throw std::runtime_error("wrong CX shader");
    create(gs + 0xc00, 2);
    reject_slot(false); // Valid GS, but different from the CX selection.
    put(slot, gs + 0x800);
    if (select(false) != gs + 0x800) throw std::runtime_error("lost CX selection");
    put(gs + 0x800 + 152, 1u);
    reject_slot(false); // Still selected, but the relocated image changed.

    bind = runtime::ShaderBind{1};
    put(slot, gs + 0xc00);
    reject_slot(true); // A valid geometry shader cannot start the pixel bind.
    put(slot, gs + 0x400);
    if (select(true) != gs + 0x400) throw std::runtime_error("wrong pixel CX shader");
    create(gs + 0x1000, 1);
    reject_slot(false); // CX to SH slot swap.
    put(slot, gs + 0x400);
    if (select(false) != gs + 0x400) throw std::runtime_error("wrong pixel SH shader");
    put(slot, gs + 0x1000);
    reject_slot(false); // SH to interpolation slot swap.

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
    auto exercise = [&](uint32_t output, uint32_t topology = 4) {
        auto request = args;
        request.r8 = topology;
        put(gs + 328, specials);
        put(cx - 4, Context{8, 0, 0, 0, 0, 9});
        put(uc - 4, Primitive{6, 0, 0, 0, 0, 0, 0, 7});
        if (runtime::agc_prim(*engine, request) ||
            get(cx - 4, Context{}) != Context{8, 0x2d5, specials[3], 0x29b, output, 9} ||
            get(uc - 4, Primitive{}) != Primitive{6, 0x25b, 0x100, specials[10], 9, 0x242, topology, 7})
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
    exercise(1, 2);
    exercise(2); // No GS bit. The output type follows the triangle list.
    specials[3] |= 0x20;
    put(gs + 328, specials);
    reject(args); // The GS bit requires the output register.
    specials[8] = 0x29b;
    specials[10] = 0x262;
    exercise(7, 2);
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
