#pragma once
#include "runtime/agc_indirect.hpp"
#include "runtime/agc_rebind.hpp"

#include <array>
#include <bit>
#include <stdexcept>

inline void test_static_split() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t dcb = 0x100000, base = 0x100020000ull, top = base + 4 * 1024 * 1024;
    constexpr auto table = top - 0x5800 + 478 * 8, first_unused = table + 27 * 8;
    constexpr auto tail = top - 0x7400, page = tail - 4096, cursor = base + 64;
    constexpr auto end = cursor + sizeof(indirect::Packet);
    constexpr auto kind = ListSplit::after_static;
    auto engine = cpu::unicorn();
    engine->map(dcb, 16384, 6);
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    auto write = [&](uint64_t at, const auto& value) {
        engine->write(at, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    write(dcb, std::array<uint64_t, 7>{base, top, cursor, tail, 0, 0, 0});
    write(base, indirect::Packet{indirect::cx, uint32_t(table), uint32_t(table >> 32), 0x80000000, 27});
    RegisterList list{base, table, 27, 0, 34};
    const cpu::Registers args{.rdi = dcb, .rsi = first_unused};
    auto reject = [&](RegisterList candidate, auto operation) {
        std::array<uint8_t, 84> before{}, after{};
        std::array<uint8_t, 32> descriptor{}, checked{};
        engine->read(base, before);
        engine->read(dcb, descriptor);
        const auto prior = candidate;
        try {
            operation(candidate);
        } catch (const std::runtime_error&) {
            engine->read(base, after);
            engine->read(dcb, checked);
            if (before != after || descriptor != checked || prior.packet != candidate.packet ||
                prior.table != candidate.table || prior.count != candidate.count ||
                prior.pending != candidate.pending || prior.capacity != candidate.capacity ||
                prior.drawn != candidate.drawn)
                throw std::runtime_error("rejected static split mutated its list");
            return;
        }
        throw std::runtime_error("invalid static split accepted");
    };
    auto restart = [&](RegisterList& target) { return target.restart(*engine, args, indirect::cx, cursor, kind); };
    for (auto wrong : {ListSplit::none, ListSplit::surface, ListSplit::interpolants})
        reject(list, [&](RegisterList& target) { target.restart(*engine, args, indirect::cx, cursor, wrong); });
    for (auto field : {&RegisterList::capacity, &RegisterList::count, &RegisterList::pending}) {
        auto bad = list;
        ++(bad.*field);
        reject(bad, restart);
    }
    auto drawn = list;
    drawn.drawn = true;
    reject(drawn, restart);
    for (auto wrong : {tail - 512, tail + 512, page}) {
        write(dcb + 24, wrong);
        reject(list, restart);
    }
    write(dcb + 24, tail);
    write(dcb + 16, cursor - 4);
    reject(list, restart);
    write(dcb + 16, cursor);
    if (restart(list) != cursor || list.table != first_unused || list.count || list.capacity != 7)
        throw std::runtime_error("wrong remainder after static split");
    indirect::verify_list(*engine, cursor, indirect::cx, first_unused, 0);
    write(dcb + 24, page);
    const cpu::Registers patch{.rdi = cursor, .rsi = page};
    for (auto wrong : {page - 512, page + 512, tail})
        reject(list, [&](RegisterList& target) { target.relocate_surface(*engine, patch, top, wrong, end, kind); });
    reject(list, [&](RegisterList& target) { target.relocate_surface(*engine, patch, top, page, end + 4, kind); });
    reject(list, [&](RegisterList& target) { target.relocate_surface(*engine, patch, top, page, end, ListSplit::interpolants); });
    write(cursor + 16, uint32_t{1});
    reject(list, [&](RegisterList& target) { target.relocate_surface(*engine, patch, top, page, end, kind); });
    write(cursor + 16, uint32_t{0});
    list.relocate_surface(*engine, patch, top, page, end, kind);
    if (list.table != page || list.capacity != 512 || list.count || list.pending || list.packet != cursor)
        throw std::runtime_error("wrong static interpolant page");
    indirect::verify_list(*engine, base, indirect::cx, table, 27);
    indirect::verify_list(*engine, cursor, indirect::cx, page, 0);
}

// Exercise all register spaces with generated guest descriptors and packets.
inline void test_agc_indirect() {
    test_static_split();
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
