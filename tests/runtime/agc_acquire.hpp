#pragma once
#include "runtime/agc_acquire.hpp"

#include <algorithm>
#include <string_view>

inline void test_agc_acquire() {
    using namespace ps5;
    constexpr uint64_t page = 16384, desc = 0x40000, sp = desc + 0x108, buffer = 0x52000000;
    constexpr uint64_t labels = 0x123456780000ull, label = labels + 0xe8;
    auto engine = cpu::unicorn();
    engine->map(desc, page, 6);
    engine->map(buffer, page, 6);
    engine->protect_data(buffer, page, 6);
    engine->map(labels, page, 6);
    std::array<uint64_t, 7> state{buffer, buffer + 136, buffer + 4, 0, 0, 0, 1};
    std::array<uint32_t, 34> words{};
    words.fill(0xa5a5a5a5);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(desc, state);
    put(buffer, words);
    auto verify = [&] {
        std::array<uint8_t, sizeof(state)> descriptor{};
        std::array<uint8_t, sizeof(words)> packets{};
        engine->read(desc, descriptor);
        engine->read(buffer, packets);
        if (descriptor != std::bit_cast<decltype(descriptor)>(state) ||
            packets != std::bit_cast<decltype(packets)>(words))
            throw std::runtime_error("wrong acquire packet or cursor");
    };
    auto reject = [&](cpu::Registers args, uint64_t expected_label, std::string_view reason, bool surface = false) {
        try {
            runtime::agc_acquire(*engine, args, expected_label, surface);
        } catch (const std::runtime_error& error) {
            if (error.what() != reason) throw;
            verify();
            return;
        }
        throw std::runtime_error("invalid acquire accepted");
    };
    auto emit = [&](cpu::Registers args, uint64_t expected_label, std::array<uint32_t, 8> packet, bool surface = false) {
        if (runtime::agc_acquire(*engine, args, expected_label, surface) != state[2])
            throw std::runtime_error("wrong acquire packet address");
        std::copy(packet.begin(), packet.end(), words.begin() + (state[2] - buffer) / 4);
        state[2] += sizeof(packet);
        verify();
    };
    cpu::Registers range{.rsp = sp, .rdi = desc, .rsi = 1, .rcx = 0x9000, .r8 = label, .r9 = 32};
    cpu::Registers global{.rsp = sp, .rdi = desc, .rdx = 0x7fc0, .rcx = 0xc3a1,
                          .r8 = 0x100, .r9 = UINT64_MAX};
    auto surface = global;
    surface.rcx = 0x320;
    put(sp + 8, 0x191u);
    reject(range, label, "invalid_agc_acquire_poll");
    put(sp + 8, uint64_t{0xdeadbeef00000190ull});
    reject(range, label, "invalid_agc_acquire_range");
    engine->protect_data(labels, page, 6);
    reject(range, 0, "invalid_agc_acquire_global");
    reject(range, label + 8, "invalid_agc_acquire_range");
    reject(global, label, "invalid_agc_acquire_range");
    reject(surface, 0, "invalid_agc_acquire_global");
    reject(global, 0, "invalid_agc_acquire_global", true);
    for (auto field : {&cpu::Registers::rsi, &cpu::Registers::rdx, &cpu::Registers::rcx,
                       &cpu::Registers::r8, &cpu::Registers::r9}) {
        auto bad = range;
        bad.*field ^= 1;
        reject(bad, label, "invalid_agc_acquire_range");
        bad = global;
        bad.*field ^= 1;
        reject(bad, 0, "invalid_agc_acquire_global");
        bad = surface;
        bad.*field ^= 1;
        reject(bad, 0, "invalid_agc_acquire_global", true);
    }
    auto bad = global;
    bad.rsp = UINT64_MAX - 7;
    reject(bad, 0, "invalid_agc_acquire_poll");
    bad = range;
    bad.r8 += 4;
    reject(bad, bad.r8, "invalid_agc_acquire_range");
    emit(range, label, {0xc0065800, 0x80000000, 2, 0, 0x34567800, 0x12, 0x19, 0x9000});
    emit(global, 0, {0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0xc3a1});
    range.r8 -= 8; // Exactly one block when the range ends on a boundary.
    emit(range, range.r8, {0xc0065800, 0x80000000, 1, 0, 0x34567800, 0x12, 0x19, 0x9000});
    emit(surface, 0, {0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x320}, true);
    reject(global, 0, "unsupported_agc_command_capacity");
}
