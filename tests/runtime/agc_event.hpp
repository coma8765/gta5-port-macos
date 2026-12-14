#pragma once
#include "runtime/agc_event.hpp"
#include <string_view>

inline void test_agc_event() {
    using namespace ps5;
    constexpr uint64_t desc = 0x20000, buffer = 0x100030000ull, page = 16384;
    auto engine = cpu::unicorn();
    engine->map(desc, page, 6);
    engine->map(buffer, page, 6);
    std::array<uint32_t, 8> words{};
    words.fill(0xa5a5a5a5);
    // One preceding word and one reserved dword bracket the three packets.
    std::array<uint64_t, 7> state{buffer, buffer + sizeof(words), buffer + 4, 0, 0, 0, 1};
    engine->write(desc, std::bit_cast<std::array<uint8_t, sizeof(state)>>(state));
    engine->write(buffer, std::bit_cast<std::array<uint8_t, sizeof(words)>>(words));
    auto verify = [&] {
        std::array<uint8_t, sizeof(words)> packets{};
        std::array<uint8_t, sizeof(state)> descriptor{};
        engine->read(buffer, packets);
        engine->read(desc, descriptor);
        if (packets != std::bit_cast<decltype(packets)>(words) ||
            descriptor != std::bit_cast<decltype(descriptor)>(state))
            throw std::runtime_error("wrong AGC event packet or cursor");
    };
    auto reject = [&](uint64_t event, uint64_t address, std::string_view reason) {
        try {
            runtime::agc_event_write(*engine, {.rdi = desc, .rsi = event, .rdx = address});
        } catch (const std::runtime_error& error) {
            if (error.what() != reason) throw;
            verify();
            return;
        }
        throw std::runtime_error("invalid AGC event accepted");
    };
    reject(16, 0, "invalid_agc_packet_range");
    engine->protect_data(buffer, page, 6);
    reject(16, buffer, "unsupported_agc_event_write");
    reject(0x38, 0, "unsupported_agc_event_write");
    reject(45, 0, "unsupported_agc_event_write");
    reject(0x110, 0, "unsupported_agc_event_write");
    auto emit = [&](uint64_t event, uint32_t payload) {
        if (runtime::agc_event_write(*engine, {.rdi = desc, .rsi = event}) != state[2])
            throw std::runtime_error("wrong AGC event packet address");
        const auto index = (state[2] - buffer) / 4;
        words[index] = 0xc0004600;
        words[index + 1] = payload;
        state[2] += 8;
        verify();
    };
    emit(16, 0x410);
    emit(46, 0x2e);
    emit(44, 0x2c);
    reject(44, 0, "unsupported_agc_command_capacity");
}
