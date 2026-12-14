#pragma once
#include "runtime/agc_topology.hpp"

inline void test_agc_topology() {
    using namespace ps5;
    constexpr uint64_t sp = 0x100008, state = 0x110000, bias = 0x800000, dcb = bias + 0x2d74368;
    auto engine = cpu::unicorn();
    engine->map(0x100000, 16384, 6);
    engine->map(state, 16384, 6);
    engine->map(dcb & ~uint64_t{16383}, 16384, 6);
    auto store = [&](uint64_t address, auto word) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(word)>>(word));
    };
    auto valid = [&] { return runtime::valid_topology(*engine, sp, dcb, bias); };
    store(sp + 0x1a8, sp + 0x1d8);
    store(sp + 0x1b0, bias + 0x1c839);
    store(sp + 0x1c8, dcb);
    store(sp + 0x1d4, 0u);
    store(sp + 0x1d8, sp + 0x208);
    store(sp + 0x1e0, bias + 0x26165a);
    store(sp + 0x1f4, 0x26u);
    store(sp + 0x1f8, state);
    store(sp + 0x208, sp + 0x278);
    store(sp + 0x210, bias + 0x2621e1);
    store(sp + 0x258, state);
    store(state + 0xe08, 0u);
    store(dcb + 0x41c, 4u);
    store(sp + 0x288, state);
    if (!valid()) throw std::runtime_error("valid topology rejected");
    store(sp + 0x210, bias + 0x2622b2);
    if (valid()) throw std::runtime_error("second topology accepted with optional draw input");
    store(sp + 0x288, uint64_t{0});
    if (!valid()) throw std::runtime_error("second topology rejected");
    store(sp + 0x210, bias + 0x262224);
    if (valid()) throw std::runtime_error("unexpected topology caller accepted");
    store(sp + 0x210, bias + 0x2622b2);
    for (auto address : {sp + 0x1a8, sp + 0x1b0, sp + 0x1c8, sp + 0x1d4, sp + 0x1d8,
                         sp + 0x1e0, sp + 0x1f4, sp + 0x1f8, sp + 0x208, sp + 0x210,
                         sp + 0x258, state + 0xe08, dcb + 0x41c}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (valid()) throw std::runtime_error("changed topology caller or state accepted");
        engine->write(address, byte);
    }
    for (uint64_t bad : {state + 16384, UINT64_MAX - 0xe07}) {
        store(sp + 0x1f8, bad);
        store(sp + 0x258, bad);
        if (valid()) throw std::runtime_error("invalid selector address accepted");
    }
}
