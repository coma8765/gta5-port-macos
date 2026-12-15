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
    uint64_t committed = base + 20;
    const std::array<uint64_t, 3> starts{base, base + 20, base + 40};
    if (!runtime::after_register_packets(base, base + 60, starts))
        throw std::runtime_error("valid draw boundary rejected");
    for (size_t i = 0; i < starts.size(); ++i) {
        auto bad = starts;
        bad[i] = base + 44;
        if (runtime::after_register_packets(base, base + 60, bad))
            throw std::runtime_error("draw overlaps register packet");
    }
    auto reject = [&](const cpu::Registers& args, std::string_view why) {
        try {
            runtime::agc_draw_auto(*engine, args, committed);
        } catch (const std::runtime_error& e) {
            if (e.what() != why) throw;
            verify();
            return;
        }
        throw std::runtime_error("invalid draw accepted");
    };
    // The guest resumes after UC commit. A cursor rewind must leave the
    // still valid indirect packet and the guest's cursor untouched.
    const auto initial = state;
    const auto sentinel = words;
    words = {0xc0036400u, uint32_t(base + 4096), uint32_t(base >> 32), 0x80000000u, 11};
    put(base, words);
    state[2] = base;
    state[3] = base + page;
    put(dcb, state);
    reject(draw, "changed_draw_cursor");
    state[2] = base + 24;
    put(dcb, state);
    reject(draw, "changed_draw_cursor");
    state = initial;
    committed = state[2];
    words = sentinel;
    put(base, words);
    put(dcb, state);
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
    if (runtime::agc_draw_auto(*engine, draw, committed) != base + 4)
        throw std::runtime_error("wrong draw return pointer");
    words[1] = 0xc0012d00;
    words[2] = 6;
    words[3] = 2;
    state[2] += 12;
    committed = state[2];
    verify();
    reject(draw, "unsupported_agc_command_capacity");

    // A separate caller draws from the streamed descriptor block.
    state[2] = committed = base + 4;
    words.fill(0xabad1dea);
    put(base, words);
    put(dcb, state);
    auto streamed = draw;
    streamed.rsi = 24;
    reject(streamed, "unsupported_agc_auto_draw");
    constexpr auto source = runtime::DrawSource::streamed;
    for (uint64_t count : {0ull, 6ull, 23ull, 25ull, 0x100000018ull}) {
        auto bad = streamed;
        bad.rsi = count;
        try {
            runtime::agc_draw_auto(*engine, bad, committed, source);
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "unsupported_agc_auto_draw") throw;
            verify();
            continue;
        }
        throw std::runtime_error("unverified streamed draw accepted");
    }
    auto reject_stream = [&](const cpu::Registers& candidate, uint64_t cursor, std::string_view reason) {
        try {
            runtime::agc_draw_auto(*engine, candidate, cursor, source);
        } catch (const std::runtime_error& e) {
            if (reason != e.what()) throw;
            verify();
            return;
        }
        throw std::runtime_error("invalid streamed draw accepted");
    };
    reject_stream(streamed, committed + 4, "changed_draw_cursor");
    auto altered = streamed;
    altered.rdx = 0;
    reject_stream(altered, committed, "unsupported_agc_auto_draw");
    state[3] -= 4;
    put(dcb, state);
    reject_stream(streamed, committed, "unsupported_agc_command_capacity");
    state[3] += 4;
    put(dcb, state);
    if (runtime::agc_draw_auto(*engine, streamed, committed, source) != committed)
        throw std::runtime_error("stream draw returned wrong packet");
    words[1] = 0xc0012d00;
    words[2] = 24;
    words[3] = 2;
    state[2] += 12;
    verify();

    // The second stream draw starts after 24 records, and emits 12.
    streamed.rsi = 12;
    state[2] = committed = base + 4;
    put(dcb, state);
    reject(streamed, "unsupported_agc_auto_draw");
    reject_stream(streamed, committed, "unsupported_agc_auto_draw");
    if (runtime::agc_draw_auto(*engine, streamed, committed, runtime::DrawSource::following) != committed)
        throw std::runtime_error("wrong following draw return");
    words[2] = 12;
    state[2] += 12;
    verify();
}
