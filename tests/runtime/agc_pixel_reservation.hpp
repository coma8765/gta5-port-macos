#pragma once
#include "runtime/agc_direct.hpp"
#include "runtime/agc_payload.hpp"

#include <string_view>

inline void test_pixel_reservation() {
    using namespace ps5;
    constexpr uint64_t dcb = 0x20000, out = dcb + 64, base = 0x100020000ull;
    constexpr uint64_t page = 16384, packet = base + page - 88;
    auto engine = cpu::unicorn();
    engine->map(dcb, page, 6);
    engine->map(base, page, 6);
    engine->protect_data(base, page, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto verify = [&](uint64_t address, const auto& value) {
        std::array<uint8_t, sizeof(value)> bytes{};
        engine->read(address, bytes);
        if (bytes != std::bit_cast<decltype(bytes)>(value))
            throw std::runtime_error("pixel reservation changed unexpected bytes");
    };
    std::array<uint64_t, 7> state{base, base + page, packet, 0, 0, 0, 0};
    std::array<uint32_t, 23> words{};
    for (unsigned i = 0; i < words.size(); ++i) words[i] = 0x89000000 + i;
    constexpr uint64_t sentinel = 0xfeedbabedeadcafe;
    put(out, sentinel);
    put(packet - 4, words);
    put(dcb, state);
    auto reject = [&](auto action, std::string_view reason) {
        try {
            action();
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
            verify(packet - 4, words);
            verify(dcb, state);
            verify(out, sentinel);
            return;
        }
        throw std::runtime_error("accepted invalid pixel reservation");
    };
    const cpu::Registers args{.rdi = dcb, .rsi = 12, .rcx = 20};
    auto reserve = [&](auto input) { return runtime::agc_pixel_reserve(*engine, input); };
    reject([&] { runtime::agc_sh_direct(*engine, args); }, "unsupported_agc_sh_direct");
    for (auto field : {&cpu::Registers::rdx, &cpu::Registers::rcx, &cpu::Registers::rsi}) {
        auto wrong = args;
        ++(wrong.*field);
        reject([&] { reserve(wrong); }, "unsupported_agc_sh_direct");
    }
    auto swapped = args;
    swapped.rsi = 0x8c;
    reject([&] { reserve(swapped); }, "unsupported_agc_sh_direct");
    state[6] = 1;
    put(dcb, state);
    reject([&] { reserve(args); }, "unsupported_agc_command_capacity");
    state[6] = 0;
    put(dcb, state);
    engine->protect_data(dcb, page, 4);
    reject([&] { reserve(args); }, "agc_cursor_unwritable");
    engine->protect_data(dcb, page, 6);
    if (reserve(args) != packet) throw std::runtime_error("pixel reservation address");
    words[1] = 0xc0147600;
    words[2] = 12;
    state[2] += 88;
    verify(packet - 4, words);
    verify(dcb, state);
    const cpu::Registers lookup{.rdi = out, .rsi = packet, .rdx = 1};
    reject([&] { runtime::agc_payload(*engine, lookup, 12); }, "unsupported_agc_payload_packet");
    auto query = [&](auto input) { return runtime::agc_payload<20>(*engine, input, 12); };
    auto wrong = lookup;
    wrong.rdi = packet + 80;
    reject([&] { query(wrong); }, "invalid_agc_payload_output");
    wrong = lookup;
    wrong.rsi += 4;
    reject([&] { query(wrong); }, "invalid_agc_payload_packet");
    words[1] = 0xc00c7600;
    put(packet - 4, words);
    reject([&] { query(lookup); }, "unsupported_agc_payload_packet");
    words[1] = 0xc0147600;
    put(packet - 4, words);
    if (query(lookup)) throw std::runtime_error("pixel payload query");
    verify(out, packet + 8);
    verify(packet - 4, words);
    verify(dcb, state);
}
