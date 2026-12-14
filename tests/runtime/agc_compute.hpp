#pragma once
#include "runtime/agc_compute.hpp"

#include <algorithm>

inline void test_agc_compute() {
    using namespace ps5;
    using runtime::agc_compute_dispatch;
    using runtime::agc_compute_list;
    constexpr uint64_t desc = 0x20000, page = 16384, buffer = 0x100030000ull;
    auto engine = cpu::unicorn();
    engine->map(desc, page, 6);
    engine->map(buffer, page, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };

    // Six runs. Ignore the upper offset bits and retain both writes to 0x212.
    std::array<uint32_t, 20> pairs{
        0x20c, 11, 0xabcd020d, 12, 0x212, 13, 0x212, 14, 0x216, 15,
        0x217, 16, 0x21b, 17, 0x220, 18, 0x221, 19, 0x222, 20};
    constexpr uint64_t source = desc + page - sizeof(pairs);
    const cpu::Registers list{.rdi = desc, .rsi = source, .rdx = 10};
    const cpu::Registers dispatch{.rdi = desc, .rsi = 17, .rdx = 1, .rcx = 1, .r8 = 0x21};
    std::array<uint32_t, 29> words{};
    words.fill(0xa5a5a5a5);
    std::array<uint64_t, 7> state{buffer, buffer + sizeof(words), buffer + 4, 0, 0, 0, 1};
    put(desc, state);
    put(buffer, words);
    put(source, pairs);
    auto verify = [&] {
        auto unchanged = [&](uint64_t address, const auto& value) {
            std::array<uint8_t, sizeof(value)> bytes{};
            engine->read(address, bytes);
            return bytes == std::bit_cast<decltype(bytes)>(value);
        };
        if (!unchanged(desc, state) || !unchanged(buffer, words) || !unchanged(source, pairs))
            throw std::runtime_error("wrong AGC compute packets, cursor or source");
    };
    auto reject = [&](auto command, const cpu::Registers& args) {
        try {
            command(*engine, args);
        } catch (const std::runtime_error&) {
            verify();
            return;
        }
        throw std::runtime_error("invalid AGC compute command accepted");
    };
    reject(agc_compute_list, list);
    engine->protect_data(buffer, page, 6);
    reject(agc_compute_list, {.rdi = desc, .rsi = source + 4, .rdx = 10});
    reject(agc_compute_list, {.rdi = desc, .rsi = source, .rdx = 9});
    pairs[6] = 0x213;
    put(source, pairs);
    reject(agc_compute_list, list);
    pairs[6] = 0x212;
    put(source, pairs);
    // One dword short must not publish an earlier run.
    state[3] = state[2] + 22 * 4;
    put(desc, state);
    reject(agc_compute_list, list);
    state[3] = 0;
    put(desc, state);
    auto emit = [&](auto command, const cpu::Registers& args, const auto& expected) {
        if (command(*engine, args) != state[2]) throw std::runtime_error("wrong compute packet address");
        std::copy(expected.begin(), expected.end(), words.begin() + (state[2] - buffer) / 4);
        state[2] += sizeof(expected);
        verify();
    };
    emit(agc_compute_list, list, std::array<uint32_t, 22>{
        0xc0027600, 0x20c, 11, 12, 0xc0017600, 0x212, 13, 0xc0017600, 0x212, 14,
        0xc0027600, 0x216, 15, 16, 0xc0017600, 0x21b, 17, 0xc0037600, 0x220, 18, 19, 20});
    for (auto field : {&cpu::Registers::rsi, &cpu::Registers::rdx, &cpu::Registers::rcx, &cpu::Registers::r8}) {
        auto bad = dispatch;
        bad.*field = 1ull << 32;
        reject(agc_compute_dispatch, bad);
    }
    emit(agc_compute_dispatch, dispatch, std::array<uint32_t, 5>{0xc0031500, 17, 1, 1, 0x61});
    reject(agc_compute_dispatch, dispatch);
}
