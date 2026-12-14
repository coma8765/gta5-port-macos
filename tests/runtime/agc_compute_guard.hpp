#pragma once
#include "runtime/agc_compute_guard.hpp"

inline void test_agc_compute_guard() {
    using namespace ps5;
    constexpr uint64_t dcb = 0x10000, page = 16384, base = 0x400000, size = 4 * 1024 * 1024;
    constexpr uint64_t top = base + size, up = base + 256;
    auto engine = cpu::unicorn();
    engine->map(dcb, page, 6);
    engine->map(base, size, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    std::array<uint64_t, 4> state{base, top, up, top - 3 * 4096};
    put(dcb, state);
    auto buffer = [&](uint64_t cursor) { return runtime::valid_command_buffer(*engine, dcb, base, cursor); };
    engine->protect_data(base, size - page, 6);
    if (buffer(0)) throw std::runtime_error("partially GPU-visible DCB accepted");
    engine->protect_data(top - page, page, 6);
    if (!buffer(0) || !buffer(up) || buffer(up + 4))
        throw std::runtime_error("compute cursor mismatch");
    for (auto [index, value] : std::array<std::array<uint64_t, 2>, 6>{{
             {0, base + 4}, {1, top - 4}, {2, base - 4}, {2, up + 1},
             {3, up}, {3, top - 2 * 4096}}}) {
        auto bad = state;
        bad[index] = value;
        put(dcb, bad);
        if (buffer(0)) throw std::runtime_error("invalid live compute buffer accepted");
    }

    state[2] = state[3];
    put(dcb, state);
    if (buffer(state[2]) || !runtime::valid_command_buffer(*engine, dcb, base, state[2], true) ||
        runtime::valid_command_buffer(*engine, dcb, base, state[2] - 4, true))
        throw std::runtime_error("wrong full queue payload check");

    // Put the modifier exactly at the mapping end to catch over-wide reads.
    constexpr uint64_t header = dcb + page - 304, special = header + 284;
    auto valid = [&](uint64_t modifier) { return runtime::valid_compute_modifier(*engine, header, modifier); };
    put(header + 40, special);
    put(header + 64, 304u);
    put(header + 88, uint16_t{20});
    put(special + 16, 0x21u);
    if (!valid(0x21) || valid(0x100000021ull)) throw std::runtime_error("wrong compute modifier");
    for (uint16_t length : std::array<uint16_t, 3>{0, 19, 21}) {
        put(header + 88, length);
        if (valid(0x21)) throw std::runtime_error("invalid special extent accepted");
    }
    put(header + 88, uint16_t{20});
    put(special + 16, 0x20u);
    if (valid(0x21)) throw std::runtime_error("changed compute modifier accepted");
    put(header + 40, header + 72);
    put(header + 88, 0x21u);
    if (valid(0x21)) throw std::runtime_error("special section inside fixed header");
}
