#pragma once
#include "runtime/agc_payload.hpp"

#include <string_view>

inline void test_agc_payload() {
    using namespace ps5;
    constexpr uint64_t out = 0x40000, packet = 0x100020000ull, end = packet + 16384;
    auto engine = cpu::unicorn();
    engine->map(out, 4096, 6);
    engine->map(out + 4096, 4096, 4);
    engine->map(packet, 16384, 6);
    using Packet = std::array<uint32_t, 14>;
    Packet words{0xc00c7600u, 0x8c};
    words.back() = 0xabcdef;
    auto store = [&] { engine->write(packet, std::bit_cast<std::array<uint8_t, sizeof(Packet)>>(words)); };
    auto verify = [&](uint64_t expected) {
        std::array<uint8_t, 8> result{};
        std::array<uint8_t, sizeof(Packet)> after{};
        if (engine->memory().read(out, result) != cpu::CopyResult::ok ||
            std::bit_cast<uint64_t>(result) != expected ||
            engine->memory().read(packet, after) != cpu::CopyResult::ok || std::bit_cast<Packet>(after) != words)
            throw std::runtime_error("incorrect payload address or modified packet");
    };
    constexpr uint64_t sentinel = 0xfeed1234cafeabcdull;
    engine->write(out, std::bit_cast<std::array<uint8_t, 8>>(sentinel));
    auto reject = [&](const cpu::Registers& args, std::string_view reason, uint32_t reserved = 0x8c) {
        try {
            runtime::agc_payload(*engine, args, reserved);
        } catch (const std::runtime_error& e) {
            if (reason != e.what()) throw;
            verify(sentinel);
            return;
        }
        throw std::runtime_error("accepted invalid payload query");
    };
    const cpu::Registers args{.rdi = out, .rsi = packet, .rdx = 1};
    store();
    reject(args, "invalid_agc_payload_packet");
    engine->protect_data(packet, 16384, 6);
    reject({.rdi = out, .rsi = packet}, "unsupported_agc_payload_type");
    for (uint64_t p : std::array<uint64_t, 3>{packet + 2, end - 52, UINT64_MAX - 3})
        reject({.rdi = out, .rsi = p, .rdx = 1}, "invalid_agc_payload_packet");
    for (uint64_t p : {packet + 8, out + 4, out + 4096})
        reject({.rdi = p, .rsi = packet, .rdx = 1}, "invalid_agc_payload_output");
    words[0] = 0xc00b7600u;
    store();
    reject(args, "unsupported_agc_payload_packet");
    words[0] = 0xc00c7600u;
    words[1] = 0xa1;
    store();
    reject(args, "unsupported_agc_payload_packet");
    reject(args, "unsupported_agc_payload_packet", 0xa1);
    words[1] = 0x8d;
    store();
    reject(args, "unsupported_agc_payload_packet");
    words[1] = 12;
    store();
    reject(args, "unsupported_agc_payload_packet");
    words[1] = 0x8c;
    store();
    reject(args, "unsupported_agc_payload_packet", 12);
    if (runtime::agc_payload(*engine, args, 0x8c)) throw std::runtime_error("payload query failed");
    verify(packet + 8);
    words[1] = 12;
    store();
    if (runtime::agc_payload(*engine, args, 12)) throw std::runtime_error("PS payload query failed");
    verify(packet + 8);
}
