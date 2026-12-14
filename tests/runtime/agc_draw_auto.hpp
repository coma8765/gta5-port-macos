#pragma once
#include "runtime/agc_draw_auto.hpp"

inline void test_draw_auto() {
    using namespace ps5;
    constexpr uint64_t dcb = 0x100000, base = 0x100080000ull, page = 16384;
    auto engine = cpu::unicorn();
    engine->map(dcb, page, 6);
    engine->map(base, page, 6);
    engine->protect_data(base, page, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    std::array<uint64_t, 7> state{base, base + page, base + 4, base + 20, 0, 0, 1};
    std::array<uint32_t, 5> words{};
    words.fill(0xabad1dea);
    put(dcb, state);
    put(base, words);
    const cpu::Registers draw{.rdi = dcb, .rsi = 6, .rdx = 0x40000000};
    auto verify = [&] {
        std::array<uint8_t, sizeof(state)> after{};
        std::array<uint8_t, sizeof(words)> packets{};
        engine->read(dcb, after);
        engine->read(base, packets);
        if (after != std::bit_cast<decltype(after)>(state) ||
            packets != std::bit_cast<decltype(packets)>(words))
            throw std::runtime_error("wrong auto draw payload or cursor");
    };
    auto reject = [&](const cpu::Registers& args, std::string_view why) {
        try {
            runtime::agc_draw_auto(*engine, args);
        } catch (const std::runtime_error& e) {
            if (e.what() != why) throw;
            verify();
            return;
        }
        throw std::runtime_error("invalid draw accepted");
    };
    auto wrong = draw;
    for (uint64_t count : {0ull, 5ull, 7ull, 0x100000006ull}) {
        wrong.rsi = count;
        reject(wrong, "unsupported_agc_auto_draw");
    }
    wrong = draw;
    for (uint64_t flags : {0ull, 0x40000100ull, 0x140000000ull}) {
        wrong.rdx = flags;
        reject(wrong, "unsupported_agc_auto_draw");
    }
    state[3] -= 4;
    put(dcb, state);
    reject(draw, "unsupported_agc_command_capacity");
    state[3] += 4;
    put(dcb, state);
    engine->protect_data(dcb, page, 4);
    reject(draw, "agc_cursor_unwritable");
    engine->protect_data(dcb, page, 6);
    if (runtime::agc_draw_auto(*engine, draw) != base + 4)
        throw std::runtime_error("wrong draw return pointer");
    words[1] = 0xc0012d00;
    words[2] = 6;
    words[3] = 2;
    state[2] += 12;
    verify();
    reject(draw, "unsupported_agc_command_capacity");
}
