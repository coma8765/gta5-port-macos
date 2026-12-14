#pragma once
#include "runtime/agc_indirect.hpp"
#include "runtime/agc_rebind.hpp"

#include <array>
#include <bit>
#include <stdexcept>

// Exercise all register spaces with generated guest descriptors and packets.
inline void test_agc_indirect() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t desc = 0x20000, buffer = 0x30000, regs = 0x100020000ull;
    using Descriptor = std::array<uint64_t, 7>;
    using Packet = std::array<uint32_t, 5>;
    auto engine = cpu::unicorn();
    engine->map(desc, 16384, 6);
    engine->map(buffer, 16384, 6);
    engine->map(regs, 16384, 6);
    engine->protect_data(buffer, 16384, 6);
    engine->protect_data(regs, 16384, 6);
    auto store = [&](uint64_t at, const auto& value) {
        engine->write(at, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto verify = [&](uint64_t at, const auto& expected) {
        std::array<uint8_t, sizeof(expected)> bytes{};
        if (engine->memory().read(at, bytes) != cpu::CopyResult::ok ||
            bytes != std::bit_cast<decltype(bytes)>(expected))
            throw std::runtime_error("unexpected indirect packet or cursor");
    };

    auto exercise = [&](uint32_t opcode, auto emit, auto address, auto add, auto other) {
        Descriptor d{buffer, buffer + 24, buffer, 0, 0, 0, 1};
        store(desc, d);
        Packet p{opcode, 8, 0, 0x80000000, 0};
        auto verify_all = [&] {
            verify(buffer, p);
            verify(desc, d);
            verify(buffer + 20, uint32_t{0});
        };
        auto reject = [&](auto call, const cpu::Registers& args) {
            try {
                call(*engine, args);
            } catch (const std::runtime_error&) {
                verify_all();
                return;
            }
            throw std::runtime_error("invalid indirect call accepted");
        };
        if (emit(*engine, {.rdi = desc, .rsi = 8, .rdx = 0}) != buffer)
            throw std::runtime_error("wrong indirect packet pointer");
        d[2] += 20;
        verify_all();
        reject(other, {.rdi = buffer, .rsi = regs});
        reject(address, {.rdi = buffer, .rsi = regs + 1});
        reject(address, {.rdi = buffer, .rsi = 0});
        if (address(*engine, {.rdi = buffer, .rsi = regs}))
            throw std::runtime_error("indirect address patch failed");
        p[1] = 0x20000;
        p[2] = 1;
        verify_all();
        indirect::verify_list(*engine, buffer, opcode, regs, 0);
        constexpr uint64_t sentinel = 0x123456789abcdef0ull;
        store(regs, sentinel);
        for (auto index : {1, 2, 4}) {
            // A different aligned address or valid but unexpected prior count.
            p[index] ^= index == 1 ? 8u : 1u;
            store(buffer, p);
            reject([&](cpu::Engine& guest, const cpu::Registers&) {
                indirect::verify_list(guest, buffer, opcode, regs, 0);
            }, {});
            verify(regs, sentinel);
            p[index] ^= index == 1 ? 8u : 1u;
        }
        store(buffer, p);
        if (add(*engine, {.rdi = buffer, .rsi = 2}))
            throw std::runtime_error("initial indirect count patch failed");
        p[4] = 2;
        uint64_t count = 2, pending = 0;
        auto copy = [&](const auto& pairs) {
            indirect::verify_copy(*engine, buffer, opcode, regs, count, pending);
            pending = pairs.size();
            store(regs + count * 8, pairs);
        };
        const std::array<uint64_t, 3> original{1, 2, 3};
        copy(original);
        // The first rebind is in sequence but cannot displace a staged append.
        PixelRebind bind;
        if (opcode == indirect::cx && !bind.accepts(0, Service::cx_copy, 0))
            throw std::runtime_error("expected first pixel rebind");
        reject([&](cpu::Engine&, const cpu::Registers&) {
            copy(std::array<uint64_t, 1>{sentinel});
        }, {});
        verify(regs + 16, original);
        if (count != 2 || pending != 3 || bind.pending() || add(*engine, {.rdi = buffer, .rsi = pending}))
            throw std::runtime_error("lost pending register copy");
        count += pending;
        pending = 0;
        indirect::verify_copy(*engine, buffer, opcode, regs, count, pending);
        p[4] = 5;
        indirect::verify_list(*engine, buffer, opcode, regs, 5);
        verify_all();
        reject(add, {.rdi = buffer, .rsi = 0x3ffb});
        engine->protect_data(buffer, 16384, 4);
        reject(address, {.rdi = buffer, .rsi = regs + 4});
        reject(add, {.rdi = buffer, .rsi = 1});
        engine->protect_data(buffer, 16384, 6);
        p[3] = 0;
        store(buffer, p);
        reject(address, {.rdi = buffer, .rsi = regs + 4});
        reject(add, {.rdi = buffer, .rsi = 1});
        p[3] = 0x80000000;
        p[4] = 0x4000;
        store(buffer, p);
        reject(add, {.rdi = buffer, .rsi = 1});
        d[2] = buffer;
        store(desc, d);
        reject(emit, {.rdi = desc, .rsi = 0, .rdx = 1});
        reject(emit, {.rdi = desc, .rsi = regs, .rdx = uint64_t{1} << 32});
        if (emit(*engine, {.rdi = desc, .rsi = regs + 3, .rdx = 0x4001}) != buffer)
            throw std::runtime_error("wrong masked indirect packet pointer");
        d[2] += 20;
        p[4] = 1;
        verify_all();
    };
    exercise(0xc0039f00, agc_cx_indirect, agc_cx_address, agc_cx_add, agc_sh_address);
    exercise(0xc0036300, agc_sh_indirect, agc_sh_address, agc_sh_add, agc_cx_address);
    exercise(0xc0036400, agc_uc_indirect, agc_uc_address, agc_uc_add, agc_cx_address);
}
